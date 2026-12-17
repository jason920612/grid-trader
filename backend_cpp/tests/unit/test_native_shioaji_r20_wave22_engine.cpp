// Wave R22 Track 2A. Isolated ledgers, scripted reports and loopback HTTP.
#include "native_order_book.hpp"
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/comp_budget.hpp"
#include "engine/comp_exec.hpp"
#include "engine/intents.hpp"
#include "engine/manual_orders.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/spot_orders.hpp"
#include "engine/spot_receipt.hpp"
#include "engine/tentative_price.hpp"
#include "engine/tw_schedule.hpp"
#include "engine/us_fee_timeline.hpp"

#include <atomic>
#include <tuple>

namespace {
using engine::Json;
using m4a::ratio;
using m4a::tpe;
using storage::OrderKind;
using storage::OrderRecord;
using storage::TifType;

struct Us : Book {
    explicit Us(BrokerType account = BrokerType::ShioajiLive) : Book(account) {
        settings.monthly_fee_cap_usd = money("1000");
        settings.fee_rate_pct = ratio("0.08");
        settings.overflow_fee_rate_pct = ratio("1");
        settings.overflow_min_fee_usd = money("10");
    }
    void poll() { (void)engine::sync_broker_orders(*ctx, false, true); }
    void report(const OrderRecord& o, TradeStatus status, int filled, std::vector<BrokerDeal> deals) {
        auto u = echo(o, status, filled, "100");
        u.deals = std::move(deals);
        if (status == TradeStatus::Cancelled) u.message = "final cancellation";
        mock->statuses[o.broker_order_id] = u;
    }
    void fill(const OrderRecord& o, int qty, const char* price = "100", bool tentative = false) {
        const auto status = o.quantity == Shares::of(qty) ? TradeStatus::Filled : TradeStatus::PartiallyFilled;
        (void)engine::process_single_order_update(*ctx, echo(o, status, qty, price, tentative));
        REQUIRE(current(o).filled_quantity == Shares::of(qty));
    }
};

BrokerDeal deal(int qty, std::int64_t ms, std::string seq, const char* price = "100") {
    return {Shares::of(qty), px(price), ratio(price), std::move(seq), ms, 0, Ratio::from_units(qty)};
}

TEST_SUITE("native_shioaji_r20_wave22_engine") {
TEST_CASE("R20-01 one sync and three syncs book identical A1 B A2 prices, marginal fees, basis and cash") {
    using Row = std::tuple<std::string, std::string, Shares, Shares, Px, Money, Money>;
    const auto settle = [](bool single, bool tied) {
        Us e;
        const auto a = e.add("a", 10);
        const auto b = e.add("b", 6);
        const auto epoch = e.clock.now_utc_ms();
        const auto a1 = deal(5, epoch + 1001, "2");
        const auto b1 = deal(6, epoch + (tied ? 1001 : 1002), "10");
        const auto a2 = deal(5, epoch + (tied ? 1001 : 1003), "11");
        if (!single) {
            e.report(a, TradeStatus::PartiallyFilled, 5, {a1});
            e.poll();
            e.mock->statuses.clear();
        }
        e.report(b, TradeStatus::Filled, 6, {b1});
        if (!single) {
            e.poll();
            e.mock->statuses.clear();
            e.reopen();
        }
        e.report(a, TradeStatus::Filled, 10, {a2, a1});
        e.poll();
        REQUIRE(e.current(a).status == OrderStatus::Filled);
        REQUIRE(e.current(b).status == OrderStatus::Filled);
        CHECK(e.current(a).booked_fee_usd == money("10"));
        CHECK(e.current(b).booked_fee_usd == money("10"));
        CHECK(e.cash() == money("48380"));
        const auto position = e.ledger->get_manual_position("NVDA").value();
        CHECK(position.total_cost_basis == money("1620"));
        CHECK(position.pure_cost == money("1600"));
        const auto ar = e.ledger->list_order_fills(a.id);
        const auto br = e.ledger->list_order_fills(b.id);
        REQUIRE(ar.size() == 2);
        REQUIRE(br.size() == 1);
        CHECK(ar[0].fee_usd == money("0.40"));
        CHECK(ar[1].fee_usd == money("9.60"));
        CHECK(ar[0].created_at == format_iso_utc(*a1.ts_utc_ms));
        CHECK(br[0].created_at == format_iso_utc(*b1.ts_utc_ms));
        CHECK(ar[1].created_at == format_iso_utc(*a2.ts_utc_ms));
        const auto history = e.ledger->monthly_fee_slices(e.ctx->year_month());
        REQUIRE(history.size() == 3);
        CHECK(history[0].fill_id == ar[0].id);
        CHECK(history[1].fill_id == br[0].id);
        CHECK(history[2].fill_id == ar[1].id);
        std::vector<Row> rows;
        for (const auto& f : {ar[0], br[0], ar[1]})
            rows.emplace_back(f.order_id, f.created_at, f.delta_qty, f.cum_filled_qty, f.fill_price, f.notional_usd, f.fee_usd);
        return rows;
    };
    for (const bool tied : {false, true}) {
        CAPTURE(tied);
        const auto separate = settle(false, tied);
        CHECK(settle(true, tied) == separate);
    }
}

TEST_CASE("R20-01 final cancel and message are applied once, after exact unequal-price prefixes") {
    Us e;
    const auto a = e.add("a", 12);
    const auto now = e.clock.now_utc_ms();
    auto u = e.echo(a, TradeStatus::Cancelled, 10, "100");
    u.message = "final cancellation";
    u.deals = {deal(5, now, "B", "101"), deal(5, now, "A", "99")};
    e.mock->statuses[a.broker_order_id] = u;
    e.poll();
    const auto rows = e.ledger->list_order_fills(a.id);
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].notional_usd == money("495"));
    CHECK(rows[1].notional_usd == money("505"));
    CHECK(rows[1].fill_price == px("101"));
    const auto saved = e.current(a);
    CHECK(saved.status == OrderStatus::Cancelled);
    CHECK(saved.fill_price == px("100"));
    CHECK(saved.note.find("final cancellation") != std::string::npos);
    CHECK(saved.note.find("final cancellation") == saved.note.rfind("final cancellation"));
}

TEST_CASE("R20-01 undated partial or empty deals settle immediately without NeedsReview deadlock and stay idempotent") {
    Us e;
    const auto a = e.add("a", 10);
    const auto b = e.add("b", 6);
    const auto now = e.clock.now_utc_ms();
    auto missing = deal(5, 0, "2");
    missing.ts_utc_ms.reset();
    e.report(a, TradeStatus::Filled, 10, {deal(5, now + 1, "1"), missing});
    e.report(b, TradeStatus::Filled, 6, {});
    e.poll();
    for (const auto& o : {a, b}) {
        CHECK(e.current(o).status == OrderStatus::Filled);
        CHECK_FALSE(e.ledger->list_order_fills(o.id).empty());
        CHECK_FALSE(e.ledger->get_kv("evidence_pending:" + o.id));
    }
    // Without exact deal breakdown on Poll #1, `a` conservatively books at limit $110 (+$11 fee) and `b` at $100 (+$10 fee),
    // staying Filled without NeedsReview deadlock, then auto-corrects to $100 ($48,380) once complete dated deals arrive.
    CHECK(e.cash() == money("48279"));
    e.mock->statuses.erase(b.broker_order_id);
    e.reopen();
    e.poll();
    CHECK(e.current(a).status == OrderStatus::Filled);
    CHECK(e.cash() == money("48279"));
    e.report(a, TradeStatus::Filled, 10, {deal(5, now + 1, "1"), deal(5, now + 3, "3")});
    e.report(b, TradeStatus::Filled, 6, {deal(6, now + 2, "2")});
    e.poll();
    CHECK(e.current(a).status == OrderStatus::Filled);
    CHECK(e.current(b).status == OrderStatus::Filled);
    CHECK(e.ledger->list_order_fills(a.id).size() == 2);
    CHECK_FALSE(e.ledger->get_kv("evidence_pending:" + a.id));
    CHECK(e.cash() == money("48380"));
}

TEST_CASE("R20-01 manual confirmation needs the broker's terminal quantity and releases only that order") {
    Us e;
    const auto a = e.add("a", 10);
    const auto b = e.add("b", 6);
    e.report(a, TradeStatus::Cancelled, 10, {});
    e.mock->statuses[a.broker_order_id].price_is_tentative = true;
    e.mock->statuses[a.broker_order_id].unverified_cancel = true;
    e.report(b, TradeStatus::Cancelled, 0, {});
    e.mock->statuses[b.broker_order_id].cancel_evidence_conflict = true;
    e.poll();
    REQUIRE(e.current(a).status == OrderStatus::NeedsReview);
    e.mock->statuses[a.broker_order_id].unverified_cancel = false;
    auto req = e.review(a);
    req.fill_price = px("100");
    req.filled_quantity = Shares::of(9);
    req.fee = money("0.80");
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, req), engine::EngineError);
    CHECK(e.cash() == money("48999.20"));
    req.filled_quantity = a.quantity;
    req.fill_price = px("111");
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, req), engine::EngineError);
    req.fill_price = px("100");
    req.idempotency_key = "r22-confirm-without-timestamps";
    REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
    CHECK(e.current(a).manually_filled);
    CHECK_FALSE(e.ledger->get_kv("evidence_pending:" + a.id));
    CHECK(e.current(b).status == OrderStatus::NeedsReview);
    CHECK(e.cash() == money("48999.20"));
}

TEST_CASE("R20-01 a single advancing order, paper, or flat rates may use legacy averages") {
    for (int mode = 0; mode < 3; ++mode) {
        CAPTURE(mode);
        Us e(mode == 1 ? BrokerType::Paper : BrokerType::ShioajiLive);
        if (mode == 2) {
            e.settings.overflow_fee_rate_pct = e.settings.fee_rate_pct;
            e.settings.overflow_min_fee_usd = {};
        }
        const auto a = e.add("a", 10);
        const auto b = e.add("b", 6);
        e.report(a, TradeStatus::Filled, 10, {});
        if (mode != 0) e.report(b, TradeStatus::Filled, 6, {});
        e.poll();
        CHECK(e.current(a).status == OrderStatus::Filled);
        if (mode != 0) CHECK(e.current(b).status == OrderStatus::Filled);
    }
}

TEST_CASE("R20-01 time-deficient deal uses order timestamp immediately and stays idempotent on late timestamp arrival") {
    Us e;
    const auto a = e.add("early", 6);
    const auto b = e.add("later", 6);
    const auto now = e.clock.now_utc_ms();
    e.report(a, TradeStatus::Filled, 6, {deal(6, 0, "1")});
    e.report(b, TradeStatus::Filled, 6, {deal(6, now + 2, "2")});
    e.poll();
    REQUIRE(e.current(a).status == OrderStatus::Filled);
    REQUIRE(e.current(b).status == OrderStatus::Filled);
    // With uncorroborated ts=0 deal on `a`, `a` books tentatively at limit $110 (0.08% = $0.53) and `b` pays $10,
    // then automatically reprices down to $100 ($0.48) once complete timestamps arrive.
    CHECK(e.current(a).booked_fee_usd == money("0.53"));
    CHECK(e.current(b).booked_fee_usd == money("10"));
    CHECK(e.cash() == money("48729.47"));
    e.report(a, TradeStatus::Filled, 6, {deal(6, now + 1, "1")});
    e.poll();
    e.reopen();
    CHECK(e.current(a).booked_fee_usd == money("0.48"));
    CHECK(e.current(b).booked_fee_usd == money("10"));
    CHECK(e.ledger->list_order_fills(b.id).front().fee_usd == money("10"));
    CHECK(e.ledger->get_manual_position("NVDA")->total_cost_basis == money("1210.48"));
    CHECK(e.cash() == money("48789.52"));
}

TEST_CASE("R20-01 a downstream write failure rolls back the late execution, position and cash together") {
    Us e;
    const auto a = e.add("early", 6);
    const auto b = e.add("later", 6);
    const auto now = e.clock.now_utc_ms();
    e.report(b, TradeStatus::Filled, 6, {deal(6, now + 2, "2")});
    e.poll();
    REQUIRE(e.current(b).booked_fee_usd == money("0.48"));
    e.ledger->db().exec("CREATE TEMP TRIGGER reject_late BEFORE UPDATE ON order_fills WHEN OLD.order_id='later' "
                        "BEGIN SELECT RAISE(ABORT,'test rollback'); END");
    e.report(a, TradeStatus::Filled, 6, {deal(6, now + 1, "1")});
    bool failed = false;
    (void)engine::sync_broker_orders(*e.ctx, false, false, &failed);
    CHECK(failed);
    e.reopen();
    CHECK(e.ledger->list_order_fills(a.id).empty());
    CHECK(e.current(a).filled_quantity == Shares{});
    CHECK(e.current(b).booked_fee_usd == money("0.48"));
    CHECK(e.ledger->get_manual_position("NVDA")->total_cost_basis == money("600.48"));
    CHECK(e.cash() == money("49399.52"));
    e.poll();
    CHECK(e.current(b).booked_fee_usd == money("10"));
    CHECK(e.cash() == money("48789.52"));
}

TEST_CASE("R20-01 cumulative deal straddling booked prefix advances remaining delta cleanly") {
    Us e;
    const auto a = e.add("partial", 10);
    e.fill(a, 2);
    const auto b = e.add("other", 5);
    const auto now = e.clock.now_utc_ms();
    e.report(a, TradeStatus::Filled, 10, {deal(10, now + 1, "1")});
    e.report(b, TradeStatus::Filled, 5, {deal(5, now + 2, "2")});
    e.poll();
    CHECK(e.current(a).status == OrderStatus::Filled);
    CHECK(e.current(a).filled_quantity == Shares::of(10));
    CHECK(e.ledger->list_order_fills(a.id).size() == 2);
    CHECK(e.current(b).status == OrderStatus::Filled);
}

TEST_CASE("R20-02 unchanged $10 commission redistributes across a sale and replays held basis, PnL and skim") {
    Us e;
    auto first = e.add("first", 10);
    e.fill(first, 10);
    storage::BotConfig bot;
    bot.id = "wave22-bot";
    bot.name = "Wave 22";
    bot.symbol = "NVDA";
    bot.broker_mode = e.ctx->account();
    bot.status = BotStatus::Monitoring;
    bot.budget_usd = money("5000");
    bot.skim_ratio_pct = ratio("50");
    bot.auto_reset_cycle = false;
    e.ledger->save_bot(bot, e.ctx->now_iso());
    const auto buy = e.add("buy", 10, "110", OrderStatus::Submitted, Action::Buy, bot.id);
    e.fill(buy, 5);
    const auto sale = e.add("sell", 2, "110", OrderStatus::Submitted, Action::Sell, bot.id);
    e.fill(sale, 2, "120");
    e.fill(buy, 10);
    const auto old = e.ledger->list_order_fills(buy.id);
    REQUIRE(old.size() == 2);
    CHECK(old[0].fee_usd == money("10"));
    CHECK(old[1].fee_usd == Money{});
    CHECK(e.current(sale).booked_realized_profit_usd == money("26"));
    CHECK(e.ctx->pools().skimmed_cash_pool_usd == money("13"));
    first = e.current(first);
    REQUIRE(engine::apply_tentative_price_correction(*e.ctx, first, px("50")));
    e.reopen();
    const auto rows = e.ledger->list_order_fills(buy.id);
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].fee_usd == money("0.40"));
    CHECK(rows[1].fee_usd == money("9.60"));
    CHECK(e.current(buy).booked_fee_usd == money("10"));
    CHECK(e.ledger->get_bot(bot.id)->total_cost_basis == money("809.84"));
    CHECK(e.current(sale).booked_realized_profit_usd == money("29.84"));
    CHECK(e.current(sale).booked_skimmed_profit_usd == money("14.92"));
    CHECK(e.ctx->pools().skimmed_cash_pool_usd == money("14.92"));
}

TEST_CASE("R20-06 same-symbol reverse undoes the downstream commission before comparing the manual snapshot") {
    for (const bool change_position : {false, true}) {
        CAPTURE(change_position);
        Us e;
        e.settings.overflow_min_fee_usd = {};
        const auto a = e.add("manual", 10);
        const auto b = e.add("downstream", 5);
        e.fill(a, 10, "100", true);
        e.fill(b, 5);
        const auto before = e.cash();
        REQUIRE(e.ledger->get_manual_position("NVDA")->total_cost_basis == money("1505.80"));
        e.clock.advance_ms(1000);
        auto req = e.review(a);
        req.fill_price = px("99");
        req.filled_quantity = a.quantity;
        req.idempotency_key = "r22-manual-same-symbol";
        REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
        REQUIRE(e.current(b).booked_fee_usd == money("4.91"));
        auto pos = e.ledger->get_manual_position("NVDA").value();
        REQUIRE(pos.total_cost_basis == money("1495.70"));
        e.settings.overflow_fee_rate_pct = ratio("2");
        const auto rev = engine::review_revision(e.current(a));
        if (change_position) {
            pos.total_cost_basis += money("1");
            e.ledger->save_manual_position(pos, e.ctx->now_iso());
            CHECK_THROWS_AS(engine::reverse_manual_fill(*e.ctx, a.id, "", rev), engine::EngineError);
            CHECK(e.current(b).booked_fee_usd == money("4.91"));
            CHECK(e.cash() == before + money("10.10"));
            CHECK(e.ledger->get_manual_position("NVDA")->total_cost_basis == money("1496.70"));
        } else {
            REQUIRE(engine::reverse_manual_fill(*e.ctx, a.id, "", rev).at("ok") == true);
            e.reopen();
            CHECK(e.current(b).booked_fee_usd == money("5"));
            CHECK(e.ledger->list_order_fills(b.id).front().fee_usd == money("5"));
            CHECK(e.ledger->get_manual_position("NVDA")->total_cost_basis == money("1505.80"));
            CHECK(e.cash() == before);
        }
    }
}

TEST_CASE("R20-08 a partial BUY pays its overflow minimum once with and without historical fill rows") {
    for (const bool legacy : {false, true}) {
        CAPTURE(legacy);
        Us e;
        e.settings.monthly_fee_cap_usd = {};
        auto o = e.add("partial", 10, "100");
        if (legacy) {
            o.status = OrderStatus::PartiallyFilled;
            o.legacy_without_fills = true;
            o.filled_quantity = Shares::of(5);
            o.fill_price = px("100");
            o.cum_filled_value_usd = o.notional_usd = money("500");
            o.fee_usd = o.booked_fee_usd = money("10");
            e.ledger->save_order(o);
        } else e.fill(o, 5);
        o = e.current(o);
        REQUIRE(o.booked_fee_usd == money("10"));
        CHECK(engine::estimated_remaining_settlement(*e.ctx, o) == money("500"));
        const auto res = engine::buy_reservations(*e.ctx, e.settings);
        CHECK(res.all == money("500"));
        CHECK(res.broker_open == money("500"));
        CHECK(res.open_buy_gross == money("500"));
    }
}

TEST_CASE("R20-08 prior open buys consume promo only for the pending slice") {
    Us e;
    (void)e.add("reserved", 5, "100");
    e.clock.advance_ms(1000);
    const auto o = e.add("partial", 6, "100");
    e.fill(o, 5);
    const auto partial = e.current(o);
    REQUIRE(partial.booked_fee_usd == money("0.40"));
    CHECK(engine::estimated_remaining_settlement(*e.ctx, partial) == money("100.08"));
    CHECK(engine::next_fill_fee(*e.ctx, partial, Shares::of(1), px("100"), money("100"), e.settings,
                                money("500")) == money("9.60"));
    const auto res = engine::buy_reservations(*e.ctx, e.settings);
    CHECK(res.open_buy_gross == money("600"));
    CHECK(res.all == money("619.60"));
}

TEST_CASE("R20-08 a legacy partial retains its original promo allocation after subsequent orders use the cap") {
    Us e;
    e.settings.overflow_min_fee_usd = {};
    auto o = e.add("legacy-promo", 10, "100");
    o.status = OrderStatus::PartiallyFilled;
    o.legacy_without_fills = true;
    o.filled_quantity = Shares::of(5);
    o.fill_price = px("100");
    o.cum_filled_value_usd = o.notional_usd = money("500");
    o.fee_usd = o.booked_fee_usd = money("0.40");
    e.ledger->save_order(o);
    e.clock.advance_ms(1000);
    e.fill(e.add("next", 5), 5);
    e.reopen();
    CHECK(engine::estimated_remaining_settlement(*e.ctx, e.current(o)) == money("505"));
    CHECK(engine::buy_reservations(*e.ctx, e.settings).all == money("505"));
    CHECK(e.ledger->list_order_fills(o.id).empty());
}

void inventory(engine::EngineContext& ctx, int qty, int locked) {
    storage::ManualPosition pos;
    pos.symbol = "2317";
    pos.shares = Shares::of(qty);
    pos.avg_cost = px("100");
    pos.total_cost_basis = pos.pure_cost.emplace(engine::notional_2dp(pos.avg_cost, pos.shares));
    ctx.db().save_manual_position(pos, ctx.now_iso());
    if (locked > 0) engine::record_manual_t0_transfer_lock(ctx, pos.symbol, Shares::of(locked));
}

struct Tw : Book {
    explicit Tw(BrokerType account = BrokerType::ShioajiTwLive) : Book(account) {
        clock.set_utc_ms(tpe("2026-12-15", 10, 30));
        set_cash(money("50115"));
        settings.tw_fee_discount = ratio("0.2");
        settings.buy_cash_buffer_pct = {};
        settings.strict_live_balance_check = false;
        settings.auto_sync_broker_cash = false;
        mock->live_balance_check = true;
        mock->limits = {px("90"), px("110")};
        mock->refs["2317"] = px("100");
        m4b::set_quote(*this, "2317", "100");
    }
    void bank(const char* amount) {
        BrokerAccountBalance bal;
        bal.currency = "TWD";
        bal.total_cash = bal.available_cash = money(amount);
        bal.settlement_verified = true;
        mock->balance = bal;
    }
    OrderRecord buy(int filled) {
        auto row = m4a::draft("2317", Action::Buy, 500, "100", OrderKind::Lmt, TifType::Rod);
        row.id = "tw-buy";
        row.broker_order_id = "brk-tw-buy";
        row.broker_type = ctx->account();
        row.created_at = ctx->now_iso();
        row.updated_at = row.created_at;
        row.submitted_et_date = row.effective_et_date = ctx->session().et_date_str;
        row.status = OrderStatus::Submitted;
        ledger->save_order(row);
        const auto st = filled == 500 ? TradeStatus::Filled : TradeStatus::PartiallyFilled;
        (void)engine::process_single_order_update(*ctx, echo(row, st, filled, "100"));
        REQUIRE(current(row).filled_quantity == Shares::of(filled));
        return current(row);
    }
    engine::ManualOrderRequest sell(int qty) const {
        engine::ManualOrderRequest req;
        req.symbol = "2317";
        req.action = Action::Sell;
        req.order_type = OrderKind::Mkt;
        req.tif = TifType::Rod;
        req.quantity = Shares::of(qty);
        req.idempotency_key = "r22-spot-sell-0001";
        return req;
    }
};

TEST_CASE("R20-04 offline across T+2 keeps the exact $57 gap until verified alignment, including long outages") {
    for (const auto* day : {"2026-12-18", "2027-01-20"}) {
        CAPTURE(day);
        Tw e;
        (void)e.buy(500);
        REQUIRE(e.cash() == money("101"));
        e.clock.set_utc_ms(tpe("2026-12-17", 11, 0));
        CHECK(engine::tw_local_fee_gap(*e.ctx, e.settings) == money("57"));
        e.clock.set_utc_ms(tpe(day, 11, 0));
        e.reopen();
        const auto offline = engine::evaluate_buy_cash_gate(*e.ctx, money("45"));
        REQUIRE(offline.balance_source == "local_only");
        CHECK(offline.effective_free == money("44"));
        CHECK_FALSE(offline.allowed);
        CHECK(engine::compute_safe_withdrawable(*e.ctx).at("unabsorbed_fee_usd") == 57);
        BrokerAccountBalance unrelated;
        unrelated.settlement_rows.push_back({"", money("-100"), 2, "TWD"});
        CHECK(engine::tw_unabsorbed_fee_rebate_headroom(*e.ctx, e.settings, &unrelated) == money("57"));
        e.bank("44");
        const auto rep = engine::build_cash_report(*e.ctx, e.settings, 0, 0);
        CHECK(rep.status == "synced");
        CHECK(rep.json.value("fee_rebate_adjusted", false));
        e.reopen();
        CHECK(e.cash() == money("44"));
        CHECK(engine::tw_local_fee_gap(*e.ctx, e.settings) == Money{});
        CHECK(Json::parse(e.ledger->get_kv("tw_fee_rebate_absorbed").value()).at("2026-12-15") == 57);
        e.bank("30");
        CHECK(engine::build_cash_report(*e.ctx, e.settings, 0, 0).status == "mismatch");
        CHECK(e.cash() == money("44"));
    }
}

TEST_CASE("R21-05 tolerance cannot retire an unpaid TW rebate even during an outage") {
    Tw e;
    e.settings.cash_reconcile_tolerance_usd = money("60");
    (void)e.buy(500);
    e.clock.set_utc_ms(tpe("2026-12-18", 11, 0));
    e.bank("44");
    (void)engine::build_cash_report(*e.ctx, e.settings, 1, 0);
    e.reopen();
    CHECK(e.cash() == money("101"));
    CHECK(engine::tw_local_fee_gap(*e.ctx, e.settings) == money("57"));
    (void)engine::build_cash_report(*e.ctx, e.settings, 0, 0);
    e.reopen();
    CHECK(e.cash() == money("44"));
    CHECK(engine::tw_local_fee_gap(*e.ctx, e.settings) == Money{});
    (void)engine::build_cash_report(*e.ctx, e.settings, 0, 0);
    CHECK(e.cash() == money("44"));
}

TEST_CASE("R20-04 a healthy post-settlement match retires the gap without moving cash or masking a withdrawal") {
    Tw e;
    (void)e.buy(500);
    e.clock.set_utc_ms(tpe("2026-12-18", 11, 0));
    e.bank("101");
    REQUIRE(engine::build_cash_report(*e.ctx, e.settings, 0, 0).status == "matched");
    e.reopen();
    CHECK(engine::tw_local_fee_gap(*e.ctx, e.settings) == Money{});
    CHECK(Json::parse(e.ledger->get_kv("tw_fee_rebate_absorbed").value()).at("2026-12-15") == 57);
    e.bank("44");
    CHECK(engine::build_cash_report(*e.ctx, e.settings, 0, 0).status == "mismatch");
    CHECK(e.cash() == money("101"));
}

TEST_CASE("R20-04 retain partial absorption on a mismatch and never spend the same gap twice") {
    Tw e;
    (void)e.buy(500);
    e.ledger->set_kv("tw_fee_rebate_absorbed", R"({"2026-12-01":11,"2026-12-15":20})", e.ctx->now_iso());
    e.set_cash(money("81"));
    e.clock.set_utc_ms(tpe("2026-12-18", 11, 0));
    e.bank("43");
    CHECK(engine::build_cash_report(*e.ctx, e.settings, 0, 0).status == "mismatch");
    CHECK(e.cash() == money("81"));
    e.reopen();
    CHECK(engine::tw_local_fee_gap(*e.ctx, e.settings) == money("37"));
    e.bank("44");
    CHECK(engine::build_cash_report(*e.ctx, e.settings, 0, 0).status == "synced");
    const auto absorbed = Json::parse(e.ledger->get_kv("tw_fee_rebate_absorbed").value());
    CHECK(absorbed.at("2026-12-01") == 11);
    CHECK(absorbed.at("2026-12-15") == 57);
    CHECK(engine::tw_local_fee_gap(*e.ctx, e.settings) == Money{});
}

TEST_CASE("R20-11 an uncapped non-ETF retry or remainder still sends the requested quantity") {
    for (const auto* id : {"comp-wave22-retry", "comp-wave22-rem"}) {
        Tw e(BrokerType::PaperTw);
        storage::QueuedCompensationOrder c;
        c.id = id;
        c.symbol = "2317";
        c.quantity = Shares::of(50);
        c.tif = TifType::Rod;
        c.max_buy_limit_price = c.original_trigger_price = px("100");
        c.created_at = e.ctx->now_iso();
        c.target_et_date = e.ctx->session().et_date_str;
        e.ledger->save_compensation_order(c, c.created_at);
        REQUIRE(engine::budget_child(c));
        REQUIRE_FALSE(engine::has_comp_budget_cap(*e.ctx, c));
        (void)engine::process_compensation_queue(*e.ctx, *e.gw, true);
        REQUIRE(e.mock->placed.size() == 1);
        CHECK(e.mock->placed.front().quantity == c.quantity);
    }
}

TEST_CASE("R20-12 a live partial TW buy overlaps $28 of bank payable, with or without confirmation") {
    for (const bool uncertain : {false, true}) {
        CAPTURE(uncertain);
        Tw e;
        auto buy = e.buy(250);
        if (uncertain) {
            buy.status = OrderStatus::Unknown;
            e.ledger->save_order(buy);
        }
        e.bank("50115");
        REQUIRE(e.cash() == money("25108"));
        const auto res = engine::buy_reservations(*e.ctx, e.settings);
        CHECK(res.all == money("25064"));
        CHECK(res.tw_overlap.all == money("28"));
        CHECK(res.tw_overlap.unconfirmed == (uncertain ? money("28") : Money{}));
        engine::ReservationExclusions ex;
        ex.order_id = buy.broker_order_id;
        CHECK(engine::tw_open_buy_filled_fee_overlap(*e.ctx, e.settings, ex) == Money{});
        CHECK(engine::tw_open_buy_filled_fee_overlap(*e.ctx, e.settings) == money("28"));
        const auto gate = engine::evaluate_buy_cash_gate(*e.ctx, money("44"));
        CHECK(gate.local_free == money("44"));
        CHECK(gate.effective_free == money("44"));
        CHECK(gate.allowed);
        CHECK_FALSE(engine::evaluate_buy_cash_gate(*e.ctx, money("45")).allowed);
        if (!uncertain) CHECK(engine::compute_safe_withdrawable(*e.ctx, true).at("safe_withdrawable_usd") == 44);
    }
}

TEST_CASE("R20-13 crossing 13:25 at the last hook rolls back the immediate leg and preserves T+1") {
    for (const int count : {2000, 1500}) {
        Tw e(BrokerType::PaperTw);
        inventory(*e.ctx, count, 1000);
        e.clock.set_utc_ms(tpe("2026-12-15", 13, 24));
        std::string pending;
        e.ctx->before_place_hook = [&](const auto& o) {
            pending = o.id;
            CHECK(o.mkt_reprice_anchor_price.has_value() == (count == 1500));
            e.clock.set_utc_ms(tpe("2026-12-15", 13, 25));
        };
        const auto req = e.sell(count);
        const auto receipt = engine::place_spot_order(*e.ctx, *e.gw, req);
        REQUIRE_FALSE(pending.empty());
        CHECK(e.mock->place_calls == 0);
        CHECK_FALSE(e.ledger->get_order_by_id(pending));
        CHECK(receipt.at("definitely_unsent") == true);
        CHECK(receipt.at("execution_summary").at("blocked_shares") == count - 1000);
        REQUIRE(e.ledger->list_compensation_orders().size() == 1);
        CHECK(e.ledger->list_compensation_orders().front().quantity == Shares::of(1000));
        CHECK(engine::place_spot_order(*e.ctx, *e.gw, req).at("idempotent_replay") == true);
        CHECK(e.mock->place_calls == 0);
    }
}

TEST_CASE("R20-13 final check also covers standalone IOC and FOK, leaving ROD limit orders eligible") {
    for (const auto tif : {TifType::Ioc, TifType::Fok, TifType::Rod}) {
        Tw e(BrokerType::PaperTw);
        inventory(*e.ctx, 1000, 0);
        auto req = e.sell(1000);
        req.tif = tif;
        req.order_type = OrderKind::Lmt;
        req.limit_price = px("100");
        e.ctx->before_place_hook = [&](const auto&) { e.clock.set_utc_ms(tpe("2026-12-15", 13, 26)); };
        const auto receipt = engine::place_spot_order(*e.ctx, *e.gw, req);
        CHECK(e.mock->place_calls == (tif == TifType::Rod ? 1 : 0));
        CHECK(receipt.value("definitely_unsent", false) == (tif != TifType::Rod));
        CHECK(e.ledger->list_orders(10).empty() == (tif != TifType::Rod));
    }
}

TEST_CASE("R20-15 an 08:45 rolled or newly queued MKT targets today's 09:00, a limit targets 08:30") {
    Tw e(BrokerType::PaperTw);
    e.clock.set_utc_ms(tpe("2026-12-15", 8, 45));
    inventory(*e.ctx, 2000, 0);
    storage::QueuedCompensationOrder c;
    c.id = "r22-prior-day";
    c.symbol = "2317";
    c.quantity = Shares::of(10);
    c.order_type = OrderKind::Mkt;
    c.tif = TifType::Rod;
    c.cap_mode = storage::CapMode::BestOpen;
    c.target_et_date = "2026-12-14";
    c.scheduled_open_tw = "明日 08:30";
    c.created_at = format_iso_utc(tpe("2026-12-14", 8));
    e.ledger->save_compensation_order(c, c.created_at);
    auto limit = c;
    limit.id = "r22-limit";
    limit.order_type = OrderKind::Lmt;
    limit.max_buy_limit_price = px("100");
    e.ledger->save_compensation_order(limit, limit.created_at);
    (void)engine::roll_queued_intents(*e.ctx, e.ctx->session());
    CHECK(e.ledger->get_compensation_order(limit.id)->scheduled_open_tw == "今日 08:30");
    const auto rolled = e.ledger->get_compensation_order(c.id).value();
    CHECK(rolled.target_et_date == "2026-12-15");
    CHECK(rolled.scheduled_open_tw == "今日 09:00");
    const auto receipt = engine::place_spot_order(*e.ctx, *e.gw, e.sell(1000));
    CHECK(receipt.at("compensation").at("scheduled_open_tw") == "今日 09:00");
    CHECK(e.mock->place_calls == 0);
    const auto today = to_taipei(e.clock.now_utc_ms()).local.date;
    CHECK(engine::tw_scheduled_open_for_date(today, "2026-12-16", "08:30") == "明日 08:30");
    CHECK(engine::tw_scheduled_open_for_date(today, "2027-01-04", "09:00") == "01/04 09:00");
}

struct HttpSpot {
    m4capi::Rig rig;
    std::shared_ptr<m4a::MockBroker> mock = std::make_shared<m4a::MockBroker>(BrokerType::PaperTw);
    std::shared_ptr<std::atomic<bool>> closed = std::make_shared<std::atomic<bool>>(false);

    explicit HttpSpot(int locked) {
        mock->quotes["2317"] = px("100");
        mock->limits = {px("90"), px("110")};
        (void)rig.srv->manager().actor(BrokerType::PaperTw).post_sync([&](engine::EngineContext& ctx, engine::OrderGateway&) {
            ctx.replace_broker(mock);
            ctx.set_recovery_complete(true);
            ctx.runtime().session_overlay = [flag = closed](market::MarketSessionInfo& s) {
                s.is_rth = s.can_execute_rth_now = !flag->load();
                s.is_closing_auction = s.is_preopen_auction = false;
            };
            inventory(ctx, 2000, locked);
            return 0;
        });
    }
    m4capi::Reply post(const Json& req) { return rig.post("/api/spot/order", req, "paper_tw"); }
    storage::LedgerDb& db() { return rig.srv->context().store.ledger(BrokerType::PaperTw); }
};

TEST_CASE("R20-14 drift after the first session read returns HTTP 409 split_plan_changed before either child") {
    HttpSpot h(1000);
    h.mock->quote_hook = [flag = h.closed](const std::string&) -> std::optional<feeds::Quote> {
        flag->store(true);
        return std::nullopt;
    };
    const auto res = h.post(Json{{"symbol", "2317"}, {"action", "SELL"}, {"quantity", 2000},
        {"limit_price", 100}, {"tif", "ROD"}, {"idempotency_key", "r22-http-session-drift"}});
    REQUIRE(res.status == 409);
    CHECK(res.json.at("code") == "split_plan_changed");
    CHECK(h.db().list_compensation_orders().empty());
    CHECK(h.db().list_orders(10).empty());
    CHECK(h.mock->place_calls == 0);
}

TEST_CASE("R20-17 split counts require JSON integers, including aliases, and null does not hide conflicts") {
    HttpSpot h(1000);
    Json req{{"symbol", "2317"}, {"action", "SELL"}, {"quantity", 2000}, {"limit_price", 100}, {"tif", "ROD"},
             {"expected_immediate_shares", 1000}, {"expected_deferred_shares", 1000},
             {"expected_deferred_trade_date", "2026-12-16"}, {"idempotency_key", "r22-http-validation"}};
    for (const auto* key : {"expected_immediate_shares", "expected_deferred_shares", "expected_immediate_quantity",
                            "expected_t1_deferred_quantity"}) {
        for (const auto& bad : Json::array({"1000", true, false, 1000.0, 1000.5, -1})) {
            CAPTURE(key);
            auto invalid = req;
            invalid[key] = bad;
            const auto reply = h.post(invalid);
            REQUIRE(reply.status == 422);
            CHECK(reply.json.at("detail").is_array());
        }
    }
    for (const auto& [name, alias] : std::vector<std::pair<std::string, std::string>>{
             {"expected_immediate_shares", "expected_immediate_quantity"},
             {"expected_deferred_shares", "expected_t1_deferred_quantity"},
             {"expected_deferred_trade_date", "expected_target_et_date"}}) {
        auto invalid = req;
        invalid[alias] = req.at(name);
        invalid[name] = nullptr;
        CHECK(h.post(invalid).status == 400);
        invalid[name] = req.at(name);
        invalid[alias] = nullptr;
        CHECK(h.post(invalid).status == 400);
    }
    CHECK(h.mock->place_calls == 0);
    CHECK(h.db().list_compensation_orders().empty());
}

TEST_CASE("R20-18 HTTP single unpriced market sell and replay never quote a zero-price fee breakdown") {
    HttpSpot h(0);
    Json req{{"symbol", "2317"}, {"action", "SELL"}, {"quantity", 1000}, {"order_type", "MKT"},
             {"tif", "ROD"}, {"idempotency_key", "r22-http-market-sell"}};
    for (int i = 0; i < 2; ++i) {
        const auto reply = h.post(req);
        REQUIRE(reply.status == 200);
        const auto& summary = reply.json.at("execution_summary");
        CHECK(summary.at("estimate_unavailable") == true);
        CHECK(summary.at("estimated_remaining_settlement_usd") == 0);
        CHECK(summary.at("remaining_quantity") == 1000);
        CHECK_FALSE(reply.json.contains("fees"));
    }
    CHECK(h.mock->place_calls == 1);
}

TEST_CASE("R20-18 one uncertain unpriced leg invalidates the whole estimate without counting it as working") {
    Us e;
    const auto priced = m4a::draft("NVDA", Action::Sell, 2, "100");
    auto working = priced;
    working.status = OrderStatus::Submitted;
    for (const auto status : {OrderStatus::Unknown, OrderStatus::PendingSubmit, OrderStatus::NeedsReview}) {
        auto pending = m4a::draft("NVDA", Action::Sell, 3, nullptr, OrderKind::Mkt);
        pending.status = status;
        const auto single = engine::execution_receipt(e.ctx.get(), {pending}, pending.quantity, Json::array(), false);
        const auto& summary = single.at("execution_summary");
        CHECK(summary.at("estimate_unavailable") == true);
        CHECK(summary.at("unknown_shares") == 3);
        const auto mixed = engine::execution_receipt(e.ctx.get(), {working, pending}, Shares::of(5), Json::array(), false);
        CHECK(mixed.at("execution_summary").at("estimate_unavailable") == true);
        CHECK(mixed.at("execution_summary").at("estimated_remaining_settlement_usd") == 0);
        CHECK(mixed.at("execution_summary").at("remaining_quantity") == 2);
    }
}
}  // TEST_SUITE
}  // namespace
