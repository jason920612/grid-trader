// Wave R16 engine, storage and HTTP regressions. All orders and broker observations are synthetic.
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"
#include <sqlite3.h>
#include "engine/etf/etf_crud.hpp"
#include "engine/etf/etf_trade.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/order_updates.hpp"
#include "engine/pools.hpp"
#include "engine/position_protections.hpp"
#include "engine/position_protections_internal.hpp"
#include "engine/reconcile.hpp"
#include "engine/review_resolution.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/settlement_fallback.hpp"
#include "engine/spot_orders.hpp"
#include "storage/idempotency.hpp"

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
    explicit Book(BrokerType type = BrokerType::ShioajiLive) : Env(type, ny("2026-12-15", 10, 0), false) {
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

}  // namespace

TEST_SUITE("native_shioaji_r14_wave16_engine") {

TEST_CASE("F00 a planned notional cannot finance a cash refund") {
    Book e;
    auto o = e.add("corrupt");
    REQUIRE(engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::PartiallyFilled, 2, "100", true)));
    o = e.current(o);
    o.notional_usd = money("1100");
    e.ledger->save_order(o);
    const auto cash = e.cash();
    (void)engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::PartiallyFilled, 2, "99"));
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    CHECK(e.cash() == cash);
    CHECK(e.ledger->list_order_fills(o.id).at(0).notional_usd == money("200"));
}

TEST_CASE("F05 missing or corrupt version and inconsistent prior gross fail before any write") {
    Book e;
    auto o = e.add("reverse");
    REQUIRE(engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::PartiallyFilled, 2, "100")));
    auto req = e.review(o);
    req.fill_price = px("100");
    req.fee = money("1");
    REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
    o = e.current(o);
    const auto base = engine::Json::parse(o.manual_fill_snapshot_json.value());
    const auto before = e.cash();
    for (int mode = 0; mode < 3; ++mode) {
        auto snap = base;
        if (mode == 0) snap.erase("version");
        if (mode == 1) snap["version"] = "3";
        if (mode == 2) snap["pre_order_fills"][0]["notional_usd"] = 201;
        o.manual_fill_snapshot_json = snap.dump();
        e.ledger->save_order(o);
        const auto writes = sqlite3_total_changes64(e.ledger->db().handle());
        CHECK_THROWS_AS(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(*e.ctx->db().get_order_by_id(o.id))), engine::EngineError);
        CHECK(sqlite3_total_changes64(e.ledger->db().handle()) == writes);
        CHECK(e.current(o).manually_filled);
        CHECK(e.cash() == before);
        CHECK(e.ledger->list_order_fills(o.id).size() == 2);
    }
}

TEST_CASE("F01 complete deals cannot move a confirmed chunk or hide a limit breach inside a valid average") {
    for (const bool limit : {true, false}) {
        Book e;
        const auto o = e.add("prefix", 10, "110");
        REQUIRE(engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::PartiallyFilled, 4, "100")));
        REQUIRE(engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Filled, 10, "100", true)));
        REQUIRE(e.ledger->get_kv("confirmed_fill_prefix:" + o.id).value() == "4");
        const auto cash = e.cash();
        const auto previous = e.ledger->list_order_fills(o.id);
        auto official = e.echo(o, TradeStatus::Filled, 10, "100");
        official.deals_qty = o.quantity;
        official.exact_cum_gross = official.exact_cum_value = money("1000");
        const auto add = [&](int qty, const char* price) {
            BrokerDeal d;
            d.qty = Shares::of(qty);
            d.exact_price = m4a::ratio(price);
            d.price = px(price);
            official.deals.push_back(d);
        };
        if (limit) { add(4, "100"); add(3, "111"); add(3, "89"); }
        else { add(4, "97"); add(6, "102"); }
        (void)engine::process_single_order_update(*e.ctx, official);
        CHECK(e.current(o).status == OrderStatus::NeedsReview);
        CHECK(e.current(o).tentative_fill_price);
        CHECK(e.cash() == cash);
        const auto after = e.ledger->list_order_fills(o.id);
        REQUIRE(after.size() == previous.size());
        for (std::size_t i = 0; i < previous.size(); ++i) {
            CHECK(after[i].notional_usd == previous[i].notional_usd);
            CHECK(after[i].fill_price == previous[i].fill_price);
            CHECK(after[i].fee_usd == previous[i].fee_usd);
        }
    }
}

TEST_CASE("F01 a sell below the limit is unsafe even if the average equals the limit") {
    Book e;
    storage::ManualPosition held;
    held.symbol = "NVDA";
    held.shares = Shares::of(10);
    held.avg_cost = px("95");
    held.total_cost_basis = money("950");
    e.ledger->save_manual_position(held, e.ctx->now_iso());
    const auto o = e.add("sell", 10, "100", OrderStatus::Submitted, Action::Sell);
    REQUIRE(engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Filled, 10, "100", true)));
    const auto cash = e.cash();
    auto update = e.echo(o, TradeStatus::Filled, 10, "100");
    update.deals_qty = o.quantity;
    update.exact_cum_gross = update.exact_cum_value = money("1000");
    for (const auto* price : {"99", "101"}) {
        BrokerDeal d;
        d.qty = Shares::of(5);
        d.exact_price = m4a::ratio(price);
        d.price = px(price);
        update.deals.push_back(d);
    }
    (void)engine::process_single_order_update(*e.ctx, update);
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    CHECK(e.current(o).tentative_fill_price);
    CHECK(e.cash() == cash);
    CHECK(e.ledger->list_order_fills(o.id).at(0).notional_usd == money("1000"));
}

TEST_CASE("F04 trusted zero-fill cancellation is a hard upper bound, including omitted quantity") {
    Book e;
    const auto o = e.add("zero", 10, "110", OrderStatus::NeedsReview);
    e.mock->statuses[o.broker_order_id] = e.echo(o, TradeStatus::Cancelled);
    auto req = e.review(o);
    req.fill_price = px("100");
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, req), engine::EngineError);
    req.filled_quantity = Shares::of(1);
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, req), engine::EngineError);
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    CHECK(e.ledger->list_order_fills(o.id).empty());
    CHECK(e.cash() == money("50000"));
}

TEST_CASE("F04 same quantity official confirmation settles before rejecting a stale manual edit") {
    Book e;
    const auto o = e.add("price");
    REQUIRE(engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Filled, 10, "100", true)));
    const auto before = e.cash();
    auto req = e.review(o);
    req.fill_price = px("95");
    auto official = e.echo(o, TradeStatus::Filled, 10, "99");
    SUBCASE("verified gross with no rounded average") {
        official.avg_fill_price.reset();
        official.deals_qty = o.quantity;
        official.exact_cum_gross = money("990");
    }
    SUBCASE("official average alone") { REQUIRE(official.avg_fill_price.has_value()); }
    e.mock->statuses[o.broker_order_id] = official;
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, req), engine::EngineError);
    CHECK(e.current(o).fill_price == px("99"));
    CHECK_FALSE(e.current(o).tentative_fill_price);
    CHECK_FALSE(e.current(o).manually_filled);
    CHECK(e.cash() == before + money("10"));
}

TEST_CASE("F04 an unresolved broker deal conflict cannot turn into an offline manual close") {
    Book e;
    const auto o = e.add("deal", 10, "110", OrderStatus::NeedsReview);
    auto report = e.echo(o, TradeStatus::Cancelled);
    report.deal_conflict = true;
    e.mock->statuses[o.broker_order_id] = report;
    const auto req = e.review(o, engine::ReviewAction::MarkCancelled);
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, req), engine::EngineError);
    REQUIRE(e.ledger->get_kv("identity_conflict:" + o.id).has_value());
    e.mock->statuses.clear();
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, req), engine::EngineError);
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    CHECK(e.ledger->list_reserved_orders().size() == 1);
}

TEST_CASE("F13 fully filled tentative orders can confirm price or just fees without reopening quantity") {
    Book e;
    const auto o = e.add("confirm-full", 100);
    const auto provisional = e.echo(o, TradeStatus::Filled, 100, "100", true);
    REQUIRE(engine::process_single_order_update(*e.ctx, provisional));
    const auto before = e.current(o);
    REQUIRE(before.status == OrderStatus::Filled);
    REQUIRE(before.tentative_fill_price);
    const auto cash = e.cash();
    engine::ReviewRequest req;
    req.order_id = o.id;
    req.action = engine::ReviewAction::MarkFilled;
    req.fee = money("1.25");
    req.fill_price = px("99.1234");
    SUBCASE("a new official price wins over a stale form during broker verification") {
        e.mock->statuses[o.broker_order_id] = e.echo(o, TradeStatus::Filled, 100, "99.5678");
        CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, req), engine::EngineError);
        CHECK(e.current(o).fill_price == px("99.5678"));
        CHECK_FALSE(e.current(o).tentative_fill_price);
        CHECK_FALSE(e.current(o).manually_filled);
        CHECK(e.cash() == cash + money("43.22"));
        CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, req), engine::EngineError);
    }
    SUBCASE("neither partial quantity nor cancellation may reopen a full fill") {
        req.filled_quantity = Shares::of(99);
        CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, req), engine::EngineError);
        req.action = engine::ReviewAction::MarkCancelled;
        req.filled_quantity.reset();
        CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, req), engine::EngineError);
        CHECK(e.cash() == cash);
    }
    const auto confirm_and_reverse = [&] {
        e.mock->statuses[o.broker_order_id] = provisional;
        REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
        const auto fixed = e.current(o);
        CHECK(fixed.status == OrderStatus::Filled);
        CHECK(fixed.tentative_fill_price == req.fee_only);
        CHECK(fixed.fill_price == req.fill_price.value_or(px("100")));
        CHECK(fixed.booked_fee_usd == req.fee);
        CHECK(fixed.notional_usd == (req.fee_only ? money("10000") : money("9912.34")));
        CHECK(e.cash() == cash + before.notional_usd + before.booked_fee_usd - fixed.notional_usd - fixed.booked_fee_usd);
        const auto snap = engine::Json::parse(fixed.manual_fill_snapshot_json.value());
        CHECK(snap.at("pre_order").at("status") == "filled");
        CHECK(snap.at("pre_tentative_fill_price") == true);
        REQUIRE(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(*e.ctx->db().get_order_by_id(o.id))).at("ok") == true);
        const auto restored = e.current(o);
        CHECK(restored.status == OrderStatus::Filled);
        CHECK(restored.tentative_fill_price);
        CHECK(restored.fill_price == before.fill_price);
        CHECK(restored.booked_fee_usd == before.booked_fee_usd);
        CHECK(e.cash() == cash);
    };
    SUBCASE("confirm a four-decimal price with implicit full quantity") { confirm_and_reverse(); }
    SUBCASE("fee only retains the provisional amount") {
        req.filled_quantity = o.quantity;
        req.fill_price.reset();
        req.fee_only = true;
        confirm_and_reverse();
    }
}

TEST_CASE("F13 unresolved history is included once beyond the newest 200 in storage and HTTP") {
    m4capi::Rig rig;
    auto& db = rig.srv->context().store.ledger(BrokerType::Paper);
    int id = 0;
    db.atomic([&] {
        auto row = m4a::draft("NVDA", Action::Buy, 1, "100");
        row.created_at = "2026-12-01T13:00:00Z";
        for (const auto st : {OrderStatus::NeedsReview, OrderStatus::Unknown, OrderStatus::PendingSubmit,
                              OrderStatus::CancelPending, OrderStatus::Filled}) {
            row.id = "old" + std::to_string(++id);
            row.status = st;
            row.tentative_fill_price = st == OrderStatus::Filled;
            db.save_order(row);
        }
        row.tentative_fill_price = false;
        row.status = OrderStatus::Cancelled;
        row.created_at = "2026-12-15T13:00:00Z";
        for (int i = 0; i < 205; ++i) {
            row.id = "done" + std::to_string(i);
            db.save_order(row);
        }
    });
    CHECK(db.list_orders_safe().valid.size() == 205);
    CHECK(db.list_orders().size() == 205);
    const auto response = rig.call("GET", "/api/orders");
    REQUIRE(response.status == 200);
    const auto& all = response.json;
    REQUIRE(all.size() == 205);
    for (int i = 1; i <= id; ++i)
        CHECK(std::count_if(all.begin(), all.end(), [&](const auto& row) { return row.at("id") == "old" + std::to_string(i); }) == 1);
}

TEST_CASE("F14 replay requires the same economic instruction and committed revision") {
    Book e;
    auto o = e.add("replay");
    auto req = e.review(o);
    req.fill_price = px("100");
    req.filled_quantity = o.quantity;
    req.fee = money("1");
    req.idempotency_key = "review-replay-wave16";
    REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
    CHECK(engine::resolve_review_order(*e.ctx, req).at("idempotent_replay") == true);
    const auto cash = e.cash();
    auto bad = req;
    bad.fee_only = true;
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, bad), engine::ConflictError);
    bad = req;
    bad.fee = money("2");
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, bad), engine::ConflictError);
    o = e.current(o);
    o.updated_at = "2026-12-16T16:30:00Z";
    e.ledger->save_order(o);
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, req), engine::ConflictError);
    CHECK(e.cash() == cash);
}

TEST_CASE("F16 a missing inventory cannot be certified by matching cash") {
    Book e;
    e.mock->positions.reset();
    e.mock->live_balance_check = true;
    BrokerAccountBalance balance;
    balance.currency = "USD";
    balance.total_cash = balance.available_cash = e.cash();
    balance.settlement_verified = true;
    e.mock->balance = balance;
    const auto result = engine::reconcile_positions(*e.ctx);
    CHECK(result.at("positions_verified") == false);
    CHECK(result.at("status") == "unverified");
    CHECK(result.at("message").get<std::string>().find("庫存待券商確認") != std::string::npos);
}

TEST_CASE("F08 US unsupported immediacy cannot be silently converted to a resting order") {
    using T = storage::TifType;
    for (const auto tif : {T::Ioc, T::Fok}) {
        CHECK_THROWS_AS(engine::normalize_tif_for_market(core::Market::US, tif), engine::EngineError);
        CHECK(engine::normalize_tif_for_market(core::Market::TW, tif) == tif);
        Book e;
        auto o = m4a::draft("NVDA", Action::Buy, 1, "100", storage::OrderKind::Lmt, tif);
        const auto result = m4a::submit(e, o);
        CHECK(result.kind == engine::SubmitKind::Blocked);
        CHECK(result.message.find("美股不支援") != std::string::npos);
        CHECK(result.message.find("ROD") == std::string::npos);
        CHECK(e.mock->place_calls == 0);
    }
    CHECK(engine::normalize_tif_for_market(core::Market::US, T::Day) == T::Day);
    CHECK(engine::normalize_tif_for_market(core::Market::US, T::Atc) == T::Atc);
}

namespace etf16 = gt::engine::etf;

struct BasketBook : Book {
    std::string basket;
    etf16::TradeRequest buy;
    BasketBook() : Book(BrokerType::ShioajiSim) {
        m4b::set_quote(*this, "NVDA", "100");
        m4b::set_quote(*this, "AMD", "100");
        etf16::CreateEtfRequest create;
        create.ticker = "WAVE";
        create.name = "測試籃子";
        create.constituents = {{"NVDA", m4a::ratio("50"), "", ""}, {"AMD", m4a::ratio("50"), "", ""}};
        basket = etf16::create_custom_etf(*ctx, create).at("id").get<std::string>();
        buy.budget = money("5000");
        buy.idempotency_key = "basket-test-wave16";
    }
    engine::Json trade() { return etf16::trade_custom_etf(*ctx, *gw, basket, buy); }
};

TEST_CASE("F00 synchronous ETF partial receipt preserves the booked slice, then official repricing refunds only two dollars") {
    BasketBook e;
    e.settings.fee_rate_pct = m4a::ratio("0.1");
    e.mock->on_place = [&](const BrokerOrderRequest& r) {
        if (e.mock->place_calls != 1) return;
        auto result = m4a::result(OrderOutcome::Submitted, "partial-etf");
        auto& t = result.initial_trade.emplace();
        t.broker_order_id = result.broker_order_id;
        t.symbol = r.symbol.value();
        t.action = r.action;
        t.has_action = true;
        t.order_qty = r.quantity;
        t.order_datetime_ms = e.clock.now_utc_ms();
        t.filled_qty = Shares::of(2);
        t.status = TradeStatus::PartiallyFilled;
        t.avg_fill_price = px("100");
        t.price_is_tentative = true;
        e.mock->results.push_back(result);
    };
    const auto receipt = e.trade();
    CHECK(receipt.at("legs")[0].at("status") == "partially_filled");
    CHECK(receipt.at("submitted_count") == 1);
    auto o = e.ledger->get_order_by_broker_id("partial-etf").value();
    REQUIRE(o.status == OrderStatus::PartiallyFilled);
    const auto fills = e.ledger->list_order_fills(o.id);
    REQUIRE(fills.size() == 1);
    CHECK(o.notional_usd == money("200"));
    CHECK(o.notional_usd == fills.front().notional_usd);
    CHECK(o.fee_usd.is_positive());
    CHECK(o.booked_fee_usd == o.fee_usd);
    CHECK(o.fee_usd == fills.front().fee_usd);
    const auto before = e.cash();
    auto official = e.echo(o, TradeStatus::PartiallyFilled, 2, "99");
    REQUIRE(engine::process_single_order_update(*e.ctx, official).has_value());
    CHECK(e.current(o).notional_usd == money("198"));
    CHECK(e.cash() == before + money("2"));
    CHECK_FALSE(engine::process_single_order_update(*e.ctx, official).has_value());
}

TEST_CASE("F00 synchronous cancel and reject return terminal gateway outcomes") {
    for (const auto state : {TradeStatus::Cancelled, TradeStatus::Rejected}) {
        Book e;
        auto result = m4a::result(OrderOutcome::Submitted, "terminal");
        auto draft = m4a::draft("NVDA", Action::Buy, 1, "100");
        draft.broker_order_id = result.broker_order_id;
        result.initial_trade = e.echo(draft, state);
        draft.broker_order_id.clear();
        e.mock->results.push_back(result);
        const auto out = m4a::submit(e, draft);
        CHECK(out.kind == (state == TradeStatus::Cancelled ? engine::SubmitKind::Cancelled : engine::SubmitKind::Rejected));
        CHECK(core::is_terminal(out.order.status));
        CHECK_FALSE(out.order.filled_quantity.is_positive());
    }
}

TEST_CASE("F02 checked cancel books the trusted partial once and persists the strongest observation across restart") {
    for (const auto terminal : {TradeStatus::Cancelled, TradeStatus::Rejected}) {
        Book e;
        const auto o = e.add("cancel");
        BrokerCancelOutcome outcome;
        outcome.dispatch = CancelDispatchState::Dispatched;
        outcome.evidence_conflict = true;
        outcome.observed_trade = e.echo(o, TradeStatus::Unknown, 3);
        outcome.observed_trade->unverified_cancel = outcome.observed_trade->cancel_evidence_conflict = true;
        outcome.observed_avg_price = px("100");
        outcome.observed_deal_qty = Shares::of(3);
        e.mock->cancel_observation = outcome;
        (void)engine::cancel_order_by_id(*e.ctx, o.id);
        REQUIRE(e.current(o).filled_quantity == Shares::of(3));
        CHECK(e.current(o).notional_usd == money("300"));
        CHECK(e.ledger->get_kv("cancel_observed_qty:" + o.id).value() == "3");
        CHECK(e.ledger->get_kv("unverified_cancel:" + o.id).has_value());
        CHECK(e.current(o).status == OrderStatus::NeedsReview);
        const auto before = e.cash();
        e.rebuild();
        (void)engine::process_single_order_update(*e.ctx, e.echo(o, terminal, 1, "100"));
        CHECK(e.current(o).status == OrderStatus::NeedsReview);
        CHECK(e.cash() == before);
        CHECK(e.ledger->list_order_fills(o.id).size() == 1);
        CHECK(e.ledger->list_reserved_orders().size() == 1);
    }
}

TEST_CASE("F02 a higher observation without identity blocks a lower terminal even before any local fills") {
    Book e;
    const auto o = e.add("aggregate");
    auto& result = e.mock->cancel_observation.emplace();
    result.dispatch = CancelDispatchState::Dispatched;
    result.observed_deal_qty = Shares::of(4);
    result.observed_avg_price = px("98");
    (void)engine::request_cancel_order(*e.ctx, o.id, "測試");
    REQUIRE(e.current(o).status == OrderStatus::NeedsReview);
    CHECK(e.ledger->get_kv("cancel_observed_qty:" + o.id).value() == "4");
    (void)engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Cancelled));
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    CHECK(e.cash() == money("50000"));
}

TEST_CASE("F05 bot pre-share inflation is rejected without issuing any SQL writes") {
    Book e;
    auto bot = m4b::holding_bot(e, "NVDA", 10, "100", "110");
    auto o = e.add("bot", 2, "110", OrderStatus::NeedsReview, Action::Buy, bot.id);
    auto req = e.review(o);
    req.fill_price = px("99");
    req.fee = money("1");
    REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
    o = e.current(o);
    auto snap = engine::Json::parse(o.manual_fill_snapshot_json.value());
    snap["pre_bot_json"]["total_shares"] = 11;
    o.manual_fill_snapshot_json = snap.dump();
    e.ledger->save_order(o);
    const auto changes = sqlite3_total_changes64(e.ledger->db().handle());
    CHECK_THROWS_AS(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(*e.ctx->db().get_order_by_id(o.id))), engine::EngineError);
    CHECK(sqlite3_total_changes64(e.ledger->db().handle()) == changes);
}

TEST_CASE("F05 an ETF reversal checks the actual constituent share delta before writes") {
    BasketBook e;
    auto o = e.add("basket-owner", 2, "110", OrderStatus::NeedsReview, Action::Buy, e.basket);
    o.leg_type = storage::LegType::CustomEtf;
    e.ledger->save_order(o);
    auto req = e.review(o);
    req.fill_price = px("99");
    req.fee = money("1");
    REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
    const auto original = e.current(o);
    auto snap = engine::Json::parse(original.manual_fill_snapshot_json.value());
    for (auto& row : snap.at("pre_etf_json").at("constituents")) {
        if (row.at("symbol") == o.symbol) row["shares"] = 1;
    }
    o = original;
    o.manual_fill_snapshot_json = snap.dump();
    e.ledger->save_order(o);
    const auto changes = sqlite3_total_changes64(e.ledger->db().handle());
    CHECK_THROWS_AS(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(*e.ctx->db().get_order_by_id(o.id))), engine::EngineError);
    CHECK(sqlite3_total_changes64(e.ledger->db().handle()) == changes);
    e.ledger->save_order(original);
    CHECK(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(*e.ctx->db().get_order_by_id(o.id))).at("ok") == true);
}

TEST_CASE("F07 delayed transient protection rejections back off and rearm, permanent rejections reach the bound") {
    Book e;
    storage::ManualPosition p;
    p.symbol = "NVDA";
    p.shares = Shares::of(100);
    p.avg_cost = px("100");
    p.total_cost_basis = money("10000");
    e.ledger->save_manual_position(p, e.ctx->now_iso());
    m4b::set_quote(e, "NVDA", "100");
    engine::Json rule{{"kind", "take_profit"}, {"label", "TP"}, {"trigger_price", 110},
                      {"qty_mode", "percent"}, {"qty_pct", 100}, {"exec_type", "protective_lmt"}};
    (void)engine::save_position_protection_plan(*e.ctx, p.symbol, engine::Json{{"rules", engine::Json::array({rule})}});
    m4b::set_quote(e, "NVDA", "111");
    const auto current = [&] { return engine::get_position_protection(*e.ctx, p.symbol).value().rules.at(0); };
    int permanent = 0;
    for (const auto* reason : {"maintenance", "rate limited", "market closed", "price band", "network timeout",
                               "invalid contract", "invalid contract", "invalid contract"}) {
        CAPTURE(reason);
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, p.symbol);
        const auto active = current();
        REQUIRE(active.status == engine::ProtectionStatus::Triggered);
        const auto o = e.ledger->get_order_by_id(active.linked_order_ids.at(0)).value();
        auto reject = e.echo(o, TradeStatus::Rejected);
        reject.message = reason;
        (void)engine::process_single_order_update(*e.ctx, reject);
        if (std::string_view(reason) == "invalid contract") ++permanent;
        const auto after = current();
        CHECK(after.consecutive_rejects == permanent);
        if (permanent == 3) CHECK(after.status == engine::ProtectionStatus::Failed);
        else {
            CHECK(after.status == engine::ProtectionStatus::Active);
            REQUIRE(after.next_retry_at.has_value());
            const auto calls = e.mock->place_calls;
            (void)engine::evaluate_position_protections(*e.ctx, *e.gw, p.symbol);
            CHECK(e.mock->place_calls == calls);
        }
        e.clock.advance_ms(180'000);
    }
}

TEST_CASE("F07 a failed compensation retains the detailed transient rejection of its child") {
    Book e;
    storage::ManualPosition pos;
    pos.symbol = "NVDA";
    pos.shares = Shares::of(10);
    pos.avg_cost = px("100");
    pos.total_cost_basis = money("1000");
    e.ledger->save_manual_position(pos, e.ctx->now_iso());
    storage::QueuedCompensationOrder comp;
    comp.id = "rejected-comp";
    comp.symbol = pos.symbol;
    comp.quantity = pos.shares;
    comp.status = core::CompStatus::Failed;
    comp.resolution_note = "預約委託送單失敗";
    comp.created_at = e.ctx->now_iso();
    e.ledger->save_compensation_order(comp, comp.created_at);
    auto child = e.add("child", 10, "100", OrderStatus::Rejected, Action::Sell);
    child.comp_id = comp.id;
    child.note = "連線失敗";
    e.ledger->save_order(child);
    engine::PositionProtectionRule rule;
    rule.status = engine::ProtectionStatus::Triggered;
    rule.linked_comp_id = comp.id;
    rule.consecutive_rejects = 2;
    REQUIRE(engine::pprot_detail::reconcile_triggered_rule(*e.ctx, pos.symbol, rule, comp.created_at));
    CHECK(rule.status == engine::ProtectionStatus::Active);
    CHECK(rule.consecutive_rejects == 2);
    CHECK(rule.next_retry_at.has_value());
}

TEST_CASE("F12 gross and fee remain independent across three purchases and a round-trip transfer") {
    for (bool manual : {true, false}) {
        Book e;
        storage::BotConfig bot;
        bot.id = "basis";
        bot.symbol = bot.name = "NVDA";
        bot.budget_usd = money("1000");
        bot.strategy_type = storage::StrategyType::WideGrid;
        e.ledger->save_bot(bot, e.ctx->now_iso());
        int i = 0;
        for (const auto* price : {"1.02", "1.01", "1.01"}) {
            auto o = e.add("buy" + std::to_string(++i), 100, "1.02", OrderStatus::Submitted, Action::Buy, manual ? "" : bot.id);
            auto fill = e.echo(o, TradeStatus::Filled, 100, price);
            fill.deals_qty = o.quantity;
            fill.exact_cum_gross = fill.exact_cum_value = core::notional(px(price), o.quantity);
            REQUIRE(engine::process_single_order_update(*e.ctx, fill, money("0.01")).has_value());
        }
        if (manual) (void)engine::transfer_manual_shares_to_bot(*e.ctx, bot.id, Shares::of(300));
        const auto before = e.cash();
        (void)engine::transfer_bot_shares_to_manual(*e.ctx, bot.id);
        const auto pos = e.ledger->get_manual_position(bot.symbol).value();
        CHECK(pos.pure_cost == money("304"));
        CHECK(pos.total_cost_basis == money("304.03"));
        CHECK(pos.avg_cost == px("1.01"));
        CHECK(e.cash() - before == Money{});
        const auto ckpt = engine::Json::parse(e.ledger->get_kv("manual_transfer_ckpt:NVDA").value());
        CHECK(ckpt.at("fee_raw") == money("0.03").raw());
    }
}

TEST_CASE("F14 HTTP canonicalizes JSON and conflicts on different payload or later order revision") {
    m4capi::Rig rig;
    auto& db = rig.srv->context().store.ledger(BrokerType::Paper);
    auto row = m4a::draft("NVDA", Action::Buy, 2, "100");
    row.status = OrderStatus::NeedsReview;
    row.id = "review-key";
    row.created_at = "2026-12-15T15:00:00Z";
    db.save_order(row);
    const auto send = [&](const std::string& body) {
        return rig.call("POST", "/api/orders/review-key/resolve-review", body, "paper", {{"X-Idempotency-Key", "review-http-16"}});
    };
    const std::string body = R"({"action":"mark_cancelled"})";
    REQUIRE(send(body).status == 200);
    CHECK(send(R"({ "action" : "mark_cancelled" })").header("x-idempotent-replay") == "1");
    CHECK(send(R"({"action":"mark_filled","filled_quantity":2,"fill_price":100})").status == 409);
    row = db.get_order_by_id(row.id).value();
    row.updated_at = "2026-12-16T15:00:00Z";
    db.save_order(row);
    CHECK(send(body).status == 409);
    CHECK(rig.call("GET", "/api/reconciliation").json.at("positions_verified") == false);
}

TEST_CASE("F15 processing compensation cancellation gives a plain safety and recovery message") {
    Book e;
    storage::QueuedCompensationOrder c;
    c.id = "processing-test";
    c.symbol = "NVDA";
    c.quantity = Shares::of(1);
    c.status = core::CompStatus::Processing;
    c.created_at = e.ctx->now_iso();
    e.ledger->save_compensation_order(c, c.created_at);
    try {
        (void)engine::cancel_compensation_order(*e.ctx, c.id);
        FAIL("must not release an in-flight compensation");
    } catch (const engine::EngineError& ex) {
        const std::string msg = ex.what();
        CHECK(msg.find("processing") == std::string::npos);
        CHECK(msg.find("圈存") != std::string::npos);
        CHECK(msg.find("自動對帳") != std::string::npos);
    }
}

TEST_CASE("F17 resume only the original unattempted sibling after reconciliation, across engine restart") {
    for (const auto mode : {0, 1, 2, 3, 4}) {
        CAPTURE(mode);
        BasketBook e;
        e.mock->results.push_back(m4a::result(OrderOutcome::Unknown, "ambiguous"));
        REQUIRE(e.trade().at("skipped_count") == 1);
        CHECK(e.trade().at("unknown") == true);
        REQUIRE(e.mock->place_calls == 1);
        auto o = e.ledger->get_order_by_broker_id("ambiguous").value();
        if (mode == 1) {
            o.user_cancel_requested = true;
            e.ledger->save_order(o);
        }
        auto fill = e.echo(o, TradeStatus::Filled, static_cast<int>(o.quantity.count()), "100");
        REQUIRE(engine::process_single_order_update(*e.ctx, fill).has_value());
        e.rebuild();
        if (mode == 2) e.settings.buy_cash_buffer_pct = m4a::ratio("10");
        if (mode == 3) e.clock.advance_ms(86'400'000);
        if (mode == 4) (void)e.ctx->kill().engage();
        CHECK(etf16::resume_pending_baskets(*e.ctx, *e.gw) == (mode == 0 ? 1 : 0));
        CHECK(e.mock->place_calls == (mode == 0 ? 2 : 1));
        if (mode == 0) {
            const auto record = storage::get_idempotency_result(*e.ledger, "basket-test-wave16").value();
            CHECK(record.at("result").at("skipped_count") == 0);
            CHECK(record.at("result").at("filled_count") == 1);
            CHECK(e.mock->placed.at(0).symbol.value() != e.mock->placed.at(1).symbol.value());
            const auto replay = e.trade();
            CHECK(replay.at("skipped_count") == 0);
            CHECK(replay.at("filled_count") == 1);
            CHECK(e.mock->place_calls == 2);
        }
    }
}

TEST_CASE("F17 reconnecting a basket still requires sufficient cash and does not duplicate a resting leg") {
    BasketBook e;
    e.mock->on_place = [&](const BrokerOrderRequest&) { if (e.mock->place_calls == 1) e.mock->healthy = false; };
    const auto receipt = e.trade();
    REQUIRE(receipt.at("aborted_reason") == "broker_unhealthy");
    REQUIRE(receipt.at("skipped_count") == 1);
    e.mock->healthy = true;
    e.set_cash(money("1"));
    CHECK(etf16::resume_pending_baskets(*e.ctx, *e.gw) == 0);
    CHECK(e.mock->place_calls == 1);
    e.set_cash(money("50000"));
    CHECK(e.trade().at("submitted_count") == 2);
    CHECK(e.trade().at("skipped_count") == 0);
    CHECK(e.mock->place_calls == 2);
    CHECK(e.mock->placed.at(0).symbol.value() != e.mock->placed.at(1).symbol.value());
}

TEST_CASE("F19 T13E settlement fallback rejects zero original quantity in isolation with a verified day and side") {
    Book e;
    const auto o = e.add("zero-order-qty");
    e.mock->all_trades = {e.echo(o, TradeStatus::Submitted)};
    auto& trade = e.mock->all_trades.front();
    REQUIRE((trade.has_action && trade.order_datetime_ms.has_value()));
    trade.order_qty = Shares{};
    e.mock->positions = std::vector<BrokerPosition>{};
    BrokerAccountBalance bal;
    bal.currency = "USD";
    bal.total_cash = bal.available_cash = e.cash();
    bal.buy_settlements_prefunded = true;
    bal.settlement_verified = false;
    const auto verdict = engine::evaluate_settlement_fallback(*e.ctx, bal);
    CHECK_FALSE(verdict.allowed);
    CHECK(verdict.reason.find("無法唯一確認") != std::string::npos);
    engine::SettlementFallbackOptions opt;
    opt.force_fresh_trades = true;
    trade.status = TradeStatus::Cancelled;
    const auto terminal = engine::evaluate_settlement_fallback(*e.ctx, bal, opt);
    CHECK_FALSE(terminal.allowed);
    CHECK(terminal.reason.find("缺少原委託股數") != std::string::npos);
    trade.status = TradeStatus::Submitted;
    trade.order_qty = o.quantity;
    CHECK(engine::evaluate_settlement_fallback(*e.ctx, bal, opt).allowed);
}

TEST_CASE("F19 review snapshots explicitly acknowledge the original fractional quantity and reversal restores it") {
    Book e(BrokerType::Paper);
    auto o = e.add("fraction", 2);
    o.last_fractional_qty = m4a::ratio("1.10000001");
    o.acknowledged_fractional_qty = m4a::ratio("0.10000001");
    e.ledger->save_order(o);
    auto req = e.review(o, engine::ReviewAction::MarkFilled);
    req.fill_price = px("100");
    req.fee = money("1");
    REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
    CHECK(e.current(o).acknowledged_fractional_qty == o.last_fractional_qty);
    CHECK(e.current(o).last_fractional_qty == o.last_fractional_qty);
    REQUIRE(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(*e.ctx->db().get_order_by_id(o.id))).at("ok") == true);
    CHECK(e.current(o).acknowledged_fractional_qty == o.acknowledged_fractional_qty);
}

}  // TEST_SUITE
