// Wave R15 (Round 13) ownership, prices, reversals, emergency cancellation and dashboard consistency.
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"
#include "api/dashboard_live.hpp"
#include "api/routes_accounts.hpp"
#include "engine/intents.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/pools.hpp"
#include "engine/review_resolution.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/settlement_fallback.hpp"
#include "storage/idempotency.hpp"
#include <sqlite3.h>
#include <atomic>
#include <string>
#include <string_view>

using namespace gt;
using namespace gt::broker;
using core::Action;
using core::BrokerType;
using core::Money;
using core::OrderStatus;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;

namespace {

struct Book : m4a::Env {
    Book() : Env(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false) {
        set_cash(money("50000"));
        settings.fee_rate_pct = {};
        settings.overflow_fee_rate_pct = {};
        settings.overflow_min_fee_usd = {};
        settings.taf_fee_per_share_usd = {};
        settings.taf_max_fee_usd = {};
        settings.sec_fee_rate_per_million = {};
        mock->quotes["NVDA"] = px("100");
    }
    storage::OrderRecord add(const std::string& id, int qty = 10, const char* limit = "110",
                             OrderStatus status = OrderStatus::Submitted, Action side = Action::Buy,
                             const std::string& bot = {}) {
        auto o = m4a::draft("NVDA", side, qty, limit);
        o.broker_type = ctx->account();
        o.id = id;
        o.leg_index = 0;
        o.broker_order_id = "BRK-" + id;
        o.status = status;
        o.submitted_et_date = ctx->session().et_date_str;
        o.effective_et_date = o.submitted_et_date;
        o.created_at = ctx->now_iso();
        o.updated_at = o.created_at;
        if (!bot.empty()) {
            o.bot_id = bot;
            o.cycle_count = 1;
            o.leg_type = storage::LegType::ManualBot;
        }
        ledger->save_order(o);
        return o;
    }
    BrokerTradeStatus echo(const storage::OrderRecord& o, TradeStatus status, int filled = 0,
                           const char* avg = nullptr, bool tentative = false) const {
        BrokerTradeStatus t;
        t.broker_order_id = o.broker_order_id;
        t.symbol = o.symbol;
        t.action = o.action;
        t.has_action = true;
        t.order_datetime_ms = clock.now_utc_ms();
        t.order_qty = o.quantity;
        t.status = status;
        t.filled_qty = Shares::of(filled);
        if (avg) t.avg_fill_price = px(avg);
        if (avg && !tentative) t.exact_avg_fill_price = m4a::ratio(avg);
        t.price_is_tentative = tentative;
        return t;
    }
    storage::OrderRecord current(const storage::OrderRecord& o) const { return ledger->get_order_by_id(o.id).value(); }
    Money cash() const { return ctx->pools().broker_cash_usd; }
    engine::ReviewRequest review(const storage::OrderRecord& o, engine::ReviewAction action = engine::ReviewAction::MarkFilled) {
        auto row = current(o);
        if (row.status != OrderStatus::NeedsReview) {
            row.status = OrderStatus::NeedsReview;
            ledger->save_order(row);
        }
        engine::ReviewRequest r;
        r.action = action;
        r.order_id = row.id;
        return r;
    }
};

void rejects_snapshot(Book& e, const storage::OrderRecord& good, const engine::Json& bad) {
    const auto before = e.cash();
    const auto fills = e.ledger->list_order_fills(good.id);
    const auto pnl = e.ledger->total_manual_realized_pnl();
    auto broken = good;
    broken.manual_fill_snapshot_json = bad.dump();
    e.ledger->save_order(broken);
    try {
        (void)engine::reverse_manual_fill(*e.ctx, good.id, "測試", engine::review_revision(*e.ctx->db().get_order_by_id(good.id)));
        FAIL("A corrupt snapshot must fail atomically");
    } catch (const engine::EngineError& err) {
        const std::string message = err.what();
        CHECK(message.find("補登快照") != std::string::npos);
        CHECK(message.find("請") != std::string::npos);
        CHECK(message.find("pre_realized") == std::string::npos);
        CHECK(message.find("v3") == std::string::npos);
    }
    CHECK(e.current(good).status == OrderStatus::Filled);
    CHECK(e.ledger->list_order_fills(good.id).size() == fills.size());
    CHECK(e.cash() == before);
    CHECK(e.ledger->total_manual_realized_pnl() == pnl);
    e.ledger->save_order(good);
}

}  // namespace

TEST_SUITE("native_shioaji_r13_wave15_engine") {

TEST_CASE("W15-E1 H01: confirmed 50 at 100 plus cumulative 110 implies an impossible suffix at 120") {
    Book e;
    const auto o = e.add("prefix", 100);
    auto prefix = e.echo(o, TradeStatus::PartiallyFilled, 50, "100");
    prefix.deals_qty = Shares::of(50);
    prefix.exact_cum_gross = prefix.exact_cum_value = money("5000");
    REQUIRE(engine::process_single_order_update(*e.ctx, prefix).has_value());
    REQUIRE(e.current(o).notional_usd == money("5000"));
    const auto cash = e.cash();
    const auto ev = engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Filled, 100, "110"));
    REQUIRE(ev.has_value());
    CHECK(ev->type == "order_needs_review");
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    CHECK(e.current(o).filled_quantity == Shares::of(50));
    CHECK(e.current(o).notional_usd == money("5000"));
    CHECK(e.ledger->list_order_fills(o.id).size() == 1);
    CHECK(e.cash() == cash);
    auto manual = e.review(o);
    manual.fill_price = px("110");
    manual.filled_quantity = o.quantity;
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, manual), engine::EngineError);
    CHECK(e.cash() == cash);
}

TEST_CASE("W15-E1 H03: undated or actionless partial and cancel reports on Submitted cannot book or release") {
    for (const auto status : {TradeStatus::PartiallyFilled, TradeStatus::Cancelled, TradeStatus::Submitted}) {
        for (bool no_date : {true, false}) {
            Book e;
            const auto o = e.add("unproven");
            auto unproven = e.echo(o, status, status == TradeStatus::Cancelled ? 0 : 4, "100");
            if (no_date) unproven.order_datetime_ms.reset();
            else unproven.has_action = false;
            const auto cash = e.cash();
            const auto ev = engine::process_single_order_update(*e.ctx, unproven);
            REQUIRE(ev.has_value());
            CHECK(ev->type == "order_needs_review");
            REQUIRE(e.current(o).status == OrderStatus::NeedsReview);
            CHECK(e.ledger->get_kv("identity_conflict:" + o.id).has_value());
            CHECK(e.ledger->list_order_fills(o.id).empty());
            CHECK_FALSE(e.ledger->get_manual_position(o.symbol).has_value());
            CHECK(e.cash() == cash);
        }
    }
}

TEST_CASE("W15-E1 H03: only affirmative working ACKs and eligible periodic reports stamp rollover") {
    for (const std::string mode : {"bare", "pending_submit", "inactive_pending", "undated", "wrong_side", "working", "default"}) {
        CAPTURE(mode);
        Book e;
        auto draft = m4a::draft("NVDA", Action::Buy, 10, "100");
        draft.leg_index = 0;
        draft.broker_order_id = "ACK-15";
        auto scripted = m4a::result(OrderOutcome::Submitted, draft.broker_order_id);
        if (mode != "bare") {
            auto t = e.echo(draft, TradeStatus::Submitted);
            if (mode == "pending_submit" || mode == "inactive_pending") t.status_detail = mode;
            if (mode == "undated") t.order_datetime_ms.reset();
            if (mode == "wrong_side") t.action = Action::Sell;
            scripted.initial_trade = t;
        }
        draft.broker_order_id.clear();
        if (mode != "default") e.mock->results.push_back(scripted);
        const auto submitted = m4a::submit(e, draft);
        REQUIRE(submitted.kind == engine::SubmitKind::Submitted);
        const auto& o = submitted.order;
        REQUIRE(engine::intent_seen_tracked(*e.ctx, o));
        const std::string key = std::string(engine::kIntentSeenWorkingPrefix) + o.id;
        const bool working = mode == "working" || mode == "default";
        CHECK(e.ledger->get_kv(key).has_value() == working);
        if (mode == "pending_submit" || mode == "inactive_pending") {
            e.mock->statuses[o.broker_order_id] = *scripted.initial_trade;
            (void)engine::sync_broker_orders(*e.ctx, true);
            CHECK_FALSE(e.ledger->get_kv(key).has_value());
            e.mock->statuses[o.broker_order_id].status_detail.clear();
            (void)engine::sync_broker_orders(*e.ctx, true);
            CHECK(e.ledger->get_kv(key).has_value());
        }
    }
}

TEST_CASE("W15-E1 H05 H11 L02: reconcile four shares before refusing cancellation or an understated fill") {
    for (const auto action : {engine::ReviewAction::MarkCancelled, engine::ReviewAction::MarkFilled}) {
        Book e;
        const auto o = e.add("partial", 10, "100", OrderStatus::NeedsReview);
        auto req = e.review(o, action);
        if (action == engine::ReviewAction::MarkFilled) {
            req.fill_price = px("100");
            req.filled_quantity = Shares::of(3);
        }
        auto live = e.echo(o, TradeStatus::PartiallyFilled, 4, "100");
        live.deals_qty = Shares::of(4);
        live.exact_cum_gross = live.exact_cum_value = money("400");
        e.mock->statuses[o.broker_order_id] = live;
        try {
            (void)engine::resolve_review_order(*e.ctx, req);
            FAIL("Working remainder must not be closed");
        } catch (const engine::EngineError& err) {
            const std::string msg = err.what();
            for (const char* text : {"4 股", "仍圈存", "重新查詢並撤單", "系統會繼續對帳"})
                CHECK(msg.find(text) != std::string::npos);
            for (const char* raw : {"PartiallyFilled", "NeedsReview", "retry_cancel", "BRK-partial"})
                CHECK(msg.find(raw) == std::string::npos);
        }
        CHECK(e.current(o).filled_quantity == Shares::of(4));
        CHECK_FALSE(core::is_terminal(e.current(o).status));
        CHECK(e.ledger->get_manual_position("NVDA").value().shares == Shares::of(4));
        CHECK(e.ledger->list_order_fills(o.id).size() == 1);
        CHECK(e.cash() == money("49599.99"));
        CHECK(e.mock->cancel_calls == 0);
        const auto result = engine::cancel_order_by_id(*e.ctx, o.id);
        CHECK(e.mock->cancel_calls == 1);
        CHECK(result.at("cancel_dispatch_state") == "dispatched");
    }
}

TEST_CASE("W15-E1 H11 L02: retry from NeedsReview keeps the reservation until the broker confirms cancellation") {
    Book e;
    const auto o = e.add("retry", 10, "100", OrderStatus::NeedsReview);
    e.ledger->set_kv("identity_conflict:" + o.id, "{}", e.ctx->now_iso());
    REQUIRE(e.current(o).status == OrderStatus::NeedsReview);
    const auto unresolved = engine::cancel_order_by_id(*e.ctx, o.id);
    CHECK(e.mock->cancel_calls == 0);
    CHECK(unresolved.at("cancel_dispatch_state") == "unsent");
    REQUIRE(e.current(o).next_cancel_retry_at.has_value());
    CHECK(unresolved.at("message").get<std::string>().find("自動重試") != std::string::npos);
    REQUIRE(e.current(o).status == OrderStatus::NeedsReview);
    e.mock->statuses[o.broker_order_id] = e.echo(o, TradeStatus::Submitted);
    const auto retry = engine::cancel_order_by_id(*e.ctx, o.id);
    CHECK(e.mock->cancel_calls == 1);
    CHECK(e.mock->last_cancel_id == o.broker_order_id);
    REQUIRE(e.mock->last_cancel_hint.has_value());
    CHECK(e.mock->last_cancel_hint->symbol == o.symbol);
    CHECK(e.mock->last_cancel_hint->quantity == o.quantity.count());
    CHECK(retry.at("cancel_dispatch_state") == "dispatched");
    CHECK_FALSE(core::is_terminal(e.current(o).status));
    CHECK(retry.at("message").get<std::string>().find("仍保留圈存") != std::string::npos);
}

TEST_CASE("W15-E1 H05 L02: hint mismatch is never offline and an unresolved conflict remains locked") {
    Book e;
    const auto o = e.add("conflict", 10, "110", OrderStatus::NeedsReview);
    auto wrong = e.echo(o, TradeStatus::Cancelled);
    wrong.symbol = "MSFT";
    e.mock->statuses[o.broker_order_id] = wrong;
    IBroker::CancelTargetHint hint;
    hint.symbol = o.symbol;
    REQUIRE(e.mock->lookup_order_status_with_hint(o.broker_order_id, hint).reason == OrderLookupReason::HintMismatch);
    auto cancel = e.review(o, engine::ReviewAction::MarkCancelled);
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, cancel), engine::EngineError);
    CHECK(e.ledger->get_kv("identity_conflict:" + o.id).has_value());
    e.mock->statuses.clear();
    e.mock->healthy = false;
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, cancel), engine::EngineError);
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    const auto offline = e.add("offline");
    const auto override_result = engine::resolve_review_order(*e.ctx, e.review(offline, engine::ReviewAction::MarkCancelled));
    CHECK(override_result.at("broker_verified_unfilled") == false);
    CHECK(override_result.at("warning").get<std::string>().find("離線人工覆寫") != std::string::npos);
    e.mock->healthy = true;
    const auto verified = e.add("verified");
    e.mock->statuses[verified.broker_order_id] = e.echo(verified, TradeStatus::Cancelled);
    const auto checked = engine::resolve_review_order(*e.ctx, e.review(verified, engine::ReviewAction::MarkCancelled));
    CHECK(checked.at("broker_verified_unfilled") == true);
    CHECK_FALSE(checked.contains("warning"));
}

TEST_CASE("W15-E2 H07: fee-bearing transfer preserves pure average separately from cost basis on replay") {
    Book e;
    storage::BotConfig bot;
    bot.id = "transfer";
    bot.name = "Transfer";
    bot.symbol = "NVDA";
    bot.strategy_type = storage::StrategyType::WideGrid;
    bot.status = core::BotStatus::Holding;
    bot.budget_usd = money("1000");
    bot.total_shares = Shares::of(1);
    bot.avg_cost = px("100");
    bot.total_cost_basis = money("106");
    e.ledger->save_bot(bot, e.ctx->now_iso());
    (void)engine::transfer_bot_shares_to_manual(*e.ctx, bot.id);
    const auto ckpt = engine::Json::parse(e.ledger->get_kv("manual_transfer_ckpt:NVDA").value());
    CHECK(ckpt.at("shares") == 1);
    CHECK(ckpt.at("basis_raw") == money("106").raw());
    CHECK(ckpt.at("gross_raw") == money("100").raw());
    CHECK(ckpt.at("fee_raw") == money("6").raw());

    const auto buy = e.add("buy", 1);
    auto t = e.echo(buy, TradeStatus::Filled, 1, "100", true);
    t.avg_price_is_fallback = true;
    REQUIRE(engine::process_single_order_update(*e.ctx, t, Money{}).has_value());
    const auto sell = e.add("sell", 1, "110", OrderStatus::Submitted, Action::Sell);
    auto sold = e.echo(sell, TradeStatus::Filled, 1, "110");
    sold.deals_qty = Shares::of(1);
    sold.exact_cum_gross = sold.exact_cum_value = money("110");
    REQUIRE(engine::process_single_order_update(*e.ctx, sold, Money{}).has_value());
    // The fallback is not a confirmed 100. Reserve at the buy limit until the price arrives.
    CHECK(e.current(buy).tentative_fill_price);
    CHECK(e.current(buy).notional_usd == money("110"));
    CHECK(e.ledger->total_manual_realized_pnl() == money("2"));
    auto corrected = e.echo(buy, TradeStatus::Filled, 1, "98");
    corrected.deals_qty = Shares::of(1);
    corrected.exact_cum_gross = corrected.exact_cum_value = money("98");
    REQUIRE(engine::process_single_order_update(*e.ctx, corrected, Money{}).has_value());
    const auto pos = e.ledger->get_manual_position("NVDA").value();
    CHECK(pos.shares == Shares::of(1));
    CHECK(pos.avg_cost == px("99"));
    CHECK(pos.total_cost_basis == money("102"));
    CHECK(e.ledger->total_manual_realized_pnl() == money("8"));
}

TEST_CASE("W15-E2 H08 H09: fee only keeps individual amounts and permits the official $10 refund") {
    Book e;
    const auto o = e.add("fee");
    REQUIRE(engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::PartiallyFilled, 4, "97")).has_value());
    REQUIRE(engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Filled, 10, "100", true)).has_value());
    REQUIRE(e.current(o).tentative_fill_price);
    const auto rows = e.ledger->list_order_fills(o.id);
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].notional_usd == money("388"));
    CHECK(rows[1].notional_usd == money("612"));
    auto req = e.review(o);
    req.filled_quantity = o.quantity;
    req.fee = money("2.50");
    REQUIRE_FALSE(req.fill_price.has_value());
    REQUIRE(engine::resolve_review_order(*e.ctx, req).value("ok", false));
    const auto fixed = e.current(o);
    REQUIRE(fixed.tentative_fill_price);
    CHECK(fixed.booked_fee_usd == money("2.50"));
    CHECK(fixed.cum_filled_value_usd == money("1000"));
    CHECK(engine::Json::parse(fixed.manual_fill_snapshot_json.value()).at("fee_only_manual") == true);
    const auto after = e.ledger->list_order_fills(o.id);
    REQUIRE(after.size() == rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        CHECK(after[i].id == rows[i].id);
        CHECK(after[i].delta_qty == rows[i].delta_qty);
        CHECK(after[i].notional_usd == rows[i].notional_usd);
        CHECK(after[i].fill_price == rows[i].fill_price);
    }
    CHECK(after[0].fee_usd + after[1].fee_usd == money("2.50"));
    const Money cash = e.cash();
    CHECK(cash == money("48997.50"));
    auto official = e.echo(o, TradeStatus::Filled, 10, "99");
    official.deals_qty = o.quantity;
    official.exact_cum_gross = official.exact_cum_value = money("990");
    REQUIRE(engine::process_single_order_update(*e.ctx, official).has_value());
    const auto settled = e.current(o);
    CHECK_FALSE(settled.tentative_fill_price);
    CHECK(settled.fill_price == px("99"));
    CHECK(settled.booked_fee_usd == money("2.50"));
    CHECK(settled.notional_usd == money("990"));
    CHECK(e.cash() == cash + money("10"));
}

TEST_CASE("W15-E2 H09: confirming a full quantity retains the fourth decimal") {
    Book e;
    const auto o = e.add("confirm", 100);
    REQUIRE(engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Filled, 100, "100.0049", true)).has_value());
    auto req = e.review(o);
    req.fill_price = e.current(o).fill_price;
    REQUIRE(req.fill_price == px("100.0049"));
    req.filled_quantity = o.quantity;
    req.fee = money("1");
    REQUIRE(engine::resolve_review_order(*e.ctx, req).value("ok", false));
    CHECK_FALSE(e.current(o).tentative_fill_price);
    CHECK(e.current(o).fill_price == px("100.0049"));
    CHECK(e.current(o).notional_usd == money("10000.49"));
    CHECK(e.cash() == money("39998.51"));
}

TEST_CASE("W15-E2 H10 M03 M09: reverse exactly booked cents and invalidate both layers of review idempotency") {
    Book e;
    const auto o = e.add("rounding", 2);
    REQUIRE(engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::PartiallyFilled, 1, "100.0049")).has_value());
    auto req = e.review(o);
    req.fill_price = px("100.0030");
    req.filled_quantity = o.quantity;
    req.fee = money("0.01");
    req.idempotency_key = "review-precision-15";
    const auto cash = e.cash();
    const auto before = e.current(o);
    REQUIRE(before.notional_usd == money("100"));
    REQUIRE(before.cum_filled_value_usd == money("100.0049"));
    REQUIRE(engine::resolve_review_order(*e.ctx, req).value("ok", false));
    const auto good = e.current(o);
    REQUIRE(good.status == OrderStatus::Filled);
    CHECK(good.cum_filled_value_usd == money("200.0060"));
    CHECK(good.notional_usd == money("200.01"));
    CHECK(e.cash() == cash - money("100.01"));
    const auto snap = engine::Json::parse(good.manual_fill_snapshot_json.value());
    CHECK(snap.at("version") == 3);
    CHECK(snap.at("pre_order").at("booked_notional_usd") == 100);
    CHECK(snap.at("post_order").at("booked_notional_usd") == 200.01);
    CHECK(snap.at("delta_gross_usd") == 100.01);
    auto bad = snap;
    bad["delta_manual_realized_pnl_usd"] = 0.01;
    rejects_snapshot(e, good, bad);
    bad = snap;
    bad["delta_gross_usd"] = 100;
    rejects_snapshot(e, good, bad);
    const auto& key = req.idempotency_key;
    const auto link = "review_idem_key:" + o.id;
    REQUIRE(e.ledger->get_kv(link) == key);
    REQUIRE(storage::get_idempotency_result(*e.ledger, key).has_value());
    storage::save_idempotency_result(*e.ledger, "#http#" + key, {{"ok", true}}, e.ctx->now_iso());
    REQUIRE(storage::get_idempotency_result(*e.ledger, "#http#" + key).has_value());
    REQUIRE(engine::reverse_manual_fill(*e.ctx, o.id, "核對四位小數", engine::review_revision(*e.ctx->db().get_order_by_id(o.id))).value("ok", false));
    CHECK(storage::get_idempotency_result(*e.ledger, key)->at("status") == "reversed");
    CHECK(storage::get_idempotency_result(*e.ledger, "#http#" + key)->at("status") == "reversed");
    CHECK_FALSE(e.ledger->get_kv(link).has_value());
    CHECK(e.current(o).filled_quantity == Shares::of(1));
    CHECK(e.current(o).fill_price == px("100.0049"));
    CHECK(e.current(o).cum_filled_value_usd == before.cum_filled_value_usd);
    CHECK(e.current(o).notional_usd == before.notional_usd);
    CHECK(e.ledger->list_order_fills(o.id).size() == 1);
    CHECK(e.cash() == cash);
    // Re-use the previous key deliberately. A cached success would leave the order reversed.
    const auto held = e.ledger->get_manual_position(o.symbol)->shares;
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, req), engine::ConflictError);
    CHECK(e.cash() == cash);
    CHECK(e.ledger->get_manual_position(o.symbol)->shares == held);
    req.idempotency_key = "review-precision-fresh";
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, req), engine::ConflictError);
    req.expected_revision = engine::review_revision(e.current(o));
    const auto retry = engine::resolve_review_order(*e.ctx, req);
    CHECK_FALSE(retry.value("idempotent_replay", false));
    CHECK(e.current(o).status == OrderStatus::Filled);
    CHECK(e.current(o).filled_quantity == o.quantity);
    CHECK_FALSE(e.current(o).manual_fill_reversed);
    CHECK(e.cash() == cash - money("100.01"));
}

TEST_CASE("W15-E2 M03: a dependent sale must carry its pre-correction realized profit") {
    Book e;
    storage::BotConfig bot;
    bot.id = "replay";
    bot.name = "Replay";
    bot.symbol = "NVDA";
    bot.broker_mode = BrokerType::ShioajiLive;
    bot.status = core::BotStatus::Monitoring;
    bot.budget_usd = money("1000");
    bot.skim_ratio_pct = m4a::ratio("50");
    bot.auto_reset_cycle = false;
    e.ledger->save_bot(bot, e.ctx->now_iso());
    const auto buy = e.add("bot-buy", 2, "110", OrderStatus::Submitted, Action::Buy, bot.id);
    REQUIRE(engine::process_single_order_update(*e.ctx, e.echo(buy, TradeStatus::Filled, 2, "100", true)).has_value());
    const auto sell = e.add("bot-sell", 1, "110", OrderStatus::Submitted, Action::Sell, bot.id);
    auto sold = e.echo(sell, TradeStatus::Filled, 1, "110");
    sold.deals_qty = Shares::of(1);
    sold.exact_cum_gross = sold.exact_cum_value = money("110");
    REQUIRE(engine::process_single_order_update(*e.ctx, sold).has_value());
    const auto before = e.current(sell).booked_realized_profit_usd;
    const auto cash = e.cash();
    e.clock.advance_ms(2000);  // The dependent sale predates the operator correction.
    auto req = e.review(buy);
    req.fill_price = px("98");
    req.filled_quantity = buy.quantity;
    req.fee = money("0.01");
    REQUIRE(engine::resolve_review_order(*e.ctx, req).value("ok", false));
    const auto good = e.current(buy);
    auto bad = engine::Json::parse(good.manual_fill_snapshot_json.value());
    auto& sells = bad.at("affected_sell_orders");
    REQUIRE(sells.size() == 1);
    CHECK(sells.at(0).at("id") == sell.id);
    REQUIRE(sells.at(0).erase("pre_realized") == 1);
    rejects_snapshot(e, good, bad);
    CHECK(e.current(sell).booked_realized_profit_usd == before + money("2"));
    REQUIRE(engine::reverse_manual_fill(*e.ctx, buy.id, "還原關聯賣單", engine::review_revision(*e.ctx->db().get_order_by_id(buy.id))).value("ok", false));
    CHECK(e.current(sell).booked_realized_profit_usd == before);
    CHECK(e.cash() == cash);
}


TEST_CASE("W15-E3 M01: fallback blocks a broker zero terminal contradicting a still-working local order") {
    for (const auto terminal : {TradeStatus::Cancelled, TradeStatus::Rejected}) {
        Book e;
        const auto o = e.add("settle");
        e.mock->all_trades = {e.echo(o, terminal)};
        e.mock->positions = std::vector<BrokerPosition>{};
        BrokerAccountBalance bal;
        bal.currency = "USD";
        bal.available_cash = e.cash();
        bal.total_cash = bal.available_cash;
        bal.buy_settlements_prefunded = true;
        bal.settlement_verified = false;
        const auto verdict = engine::evaluate_settlement_fallback(*e.ctx, bal);
        CAPTURE(verdict.reason);
        CHECK_FALSE(verdict.allowed);
        CHECK(verdict.reason.find("本機仍在掛單") != std::string::npos);
        CHECK(e.current(o).status == OrderStatus::Submitted);
        CHECK(e.cash() == money("50000"));
    }
}

TEST_CASE("W15-E3 M04 L02: kill switch preserves an explicitly unsent pre-write abort") {
    Book e;
    const auto o = e.add("abort");
    e.mock->statuses[o.broker_order_id] = e.echo(o, TradeStatus::Submitted);
    e.mock->cancel_result = {false, "pre-write abort"};
    e.mock->cancel_dispatch_override = CancelDispatchState::Unsent;
    const auto sweep = engine::engage_kill_switch(*e.ctx, "測試中止").at("sweep");
    REQUIRE(e.mock->cancel_calls == 1);
    for (const auto* key : {"cancel_dispatch_details", "failed_details"}) {
        REQUIRE(sweep.at(key).size() == 1);
        const auto& detail = sweep.at(key).at(0);
        CHECK(detail.at("cancel_dispatch_state") == "unsent");
        CHECK(detail.at("cancel_dispatched") == false);
        CHECK(detail.at("cancel_outcome_unknown") == false);
    }
    const auto error = sweep.at("failed_details").at(0).at("error").get<std::string>();
    CHECK(error.find("未送出") != std::string::npos);
    CHECK(error.find("請立即核對") != std::string::npos);
    CHECK(error.find("pre-write") == std::string::npos);
    CHECK_FALSE(core::is_terminal(e.current(o).status));
}

TEST_CASE("W15-E3 M07: a dashboard cache hit at N must flag the top summary after N+1 during the peer overlay") {
    m4capi::Rig rig;
    auto& ctx = rig.srv->context();
    constexpr auto self = BrokerType::ShioajiLive;
    constexpr auto peer = BrokerType::ShioajiTwLive;
    const auto mutate = [](engine::EngineContext& c, engine::OrderGateway&) {
        auto p = c.pools();
        p.broker_cash_usd += money("123");
        c.save_pools(p, true);
        c.touch();
        return 0;
    };
    ctx.actor(self).post_sync(mutate);
    ctx.actor(peer).post_sync(mutate);
    const auto fresh = rig.call("GET", "/api/dashboard", {}, "shioaji_live");
    REQUIRE(fresh.status == 200);
    REQUIRE_FALSE(fresh.json.at("summary").value("valuation_stale", false));
    const auto n = ctx.actor(self).snapshot();
    REQUIRE(n);
    REQUIRE(n->ledger_stamp.valid);
    REQUIRE(ctx.dashboards);
    ctx.dashboards->invalidate_all();
    auto cached = fresh.json;
    cached["cached_version"] = n->version;
    const auto now = ctx.clock.now_mono_ms();
    ctx.dashboards->put(self, n->version, now, cached, std::nullopt, n->ledger_stamp);
    REQUIRE(ctx.dashboards->get_meta(self, n->version, now, n->ledger_stamp).has_value());

    // Offline FX lookup probes each live account once. The second peer call is the other
    // account's live overlay, after the self row has already been read. No sleeps or timing race.
    const auto original = ctx.market_data;
    std::atomic<int> peers{0};
    ctx.market_data = [&](BrokerType acct) -> feeds::MarketDataProvider* {
        if (acct == peer && ++peers == 2) ctx.actor(self).post_sync(mutate);
        return nullptr;
    };
    const auto response = rig.call("GET", "/api/dashboard", {}, "shioaji_live");
    ctx.market_data = original;
    REQUIRE(response.status == 200);
    REQUIRE(response.json.at("cached_version") == n->version);
    REQUIRE(peers == 2);
    REQUIRE(ctx.actor(self).snapshot()->version == n->version + 1);
    CHECK(response.json.at("global_live_summary").value("valuation_stale", false));
    CHECK(response.json.at("summary").value("valuation_stale", false));
}

TEST_CASE("W15-E3 M08: failed read-only reservations use snapshot cash and issue no write or transaction") {
    struct Audit {
        int denied{0};
        int writes{0};
        int transactions{0};
    } audit;
    Book e;
    storage::PortfolioSnapshot snap;
    snap.pools.broker_cash_usd = money("12345.67");
    e.ledger->delete_kv("pools");
    REQUIRE_FALSE(e.ledger->get_kv("pools").has_value());
    auto* db = e.ledger->db().handle();
    const auto inspect = [](void* data, int op, const char* table, const char*, const char*, const char*) {
        auto& observed = *static_cast<Audit*>(data);
        if (op == SQLITE_READ && table && std::string_view(table) == "orders") {
            ++observed.denied;
            return SQLITE_DENY;
        }
        if (op == SQLITE_TRANSACTION) ++observed.transactions;
        if (op == SQLITE_INSERT || op == SQLITE_UPDATE || op == SQLITE_DELETE) ++observed.writes;
        return SQLITE_OK;
    };
    REQUIRE(sqlite3_set_authorizer(db, inspect, &audit) == SQLITE_OK);
    const auto live = api::collect_dashboard_live(*e.ctx, nullptr, &snap, &e.settings, e.ctx->mono_ms() + 1000);
    REQUIRE(sqlite3_set_authorizer(db, nullptr, nullptr) == SQLITE_OK);
    REQUIRE(audit.denied > 0);
    CHECK(audit.writes == 0);
    CHECK(audit.transactions == 0);
    CHECK_FALSE(e.ledger->get_kv("pools").has_value());
    CHECK(live.reservation_degraded);
    CHECK(live.cash_block_active);
    CHECK(live.staged_buy_reserved == snap.pools.broker_cash_usd);
    CHECK(live.unconfirmed_buy_reserved == snap.pools.broker_cash_usd);
    CHECK(live.effective_free == Money{});
    CHECK(live.cash_block_reason.find("請稍後重新整理") != std::string::npos);
}

}  // TEST_SUITE
