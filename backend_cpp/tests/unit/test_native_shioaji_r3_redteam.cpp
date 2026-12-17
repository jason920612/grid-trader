// Adversarial Red-Team & Round-3 regression suite for C1-C7, Antigravity P1-03, and H1-H12.
#include "m4b_support.hpp"
#include "native_mock_v181.hpp"

#include "broker/native/native_protocol.hpp"
#include "broker/native/native_sse.hpp"
#include "broker/native/native_transport.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/close_out.hpp"
#include "engine/disposition.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_gateway.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/review_resolution.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace gt;
using namespace gt::broker;
using namespace gt::broker::native;
using namespace gt::native_test;
using core::Action;
using core::BrokerType;
using core::Money;
using core::OrderStatus;
using core::Px;
using core::Ratio;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::ratio;
using m4a::tpe;

namespace {

storage::OrderRecord mk_ord(m4a::Env& e, const std::string& id, const std::string& bid, const std::string& sym,
                            Action a, std::int64_t qty, const char* lmt, OrderStatus st = OrderStatus::Submitted) {
    storage::OrderRecord o;
    o.id = id;
    o.broker_order_id = bid;
    o.broker_type = e.ctx->account();
    o.symbol = sym;
    o.action = a;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = core::market_of(o.broker_type) == core::Market::TW ? storage::TifType::Rod : storage::TifType::Day;
    o.leg_type = storage::LegType::Spot;
    o.quantity = Shares::of(qty);
    o.limit_price = px(lmt);
    o.status = st;
    o.submitted_et_date = e.ctx->session().et_date_str;
    o.created_at = e.ctx->now_iso();
    o.updated_at = e.ctx->now_iso();
    e.ledger->save_order(o);
    return o;
}

void seed_cash(m4a::Env& e, const char* amt) {
    auto p = e.ctx->pools();
    p.broker_cash_usd = money(amt);
    (void)e.ctx->save_pools(p, true);
}

}  // namespace

TEST_SUITE("native.shioaji.r3.redteam") {

TEST_CASE("RT1: C1 regressing tentative, C2 US/TW exact multi-price deals, C3 fee override, H12 8-dp fractional") {
    // C2 US: 11,949 * $0.1250 + 51 * $0.1251 = $1,500.0051 -> single HalfEven = $1,500.01 (never $1,500.00!)
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
        seed_cash(e, "10000.00");
        auto o = mk_ord(e, "ord-c2-us", "B-C2-US", "PENNY", Action::Buy, 12000, "0.1300");
        BrokerTradeStatus u;
        u.broker_order_id = o.broker_order_id;
        u.symbol = "PENNY";
        u.action = Action::Buy;
        u.has_action = true;
        u.order_datetime_ms = e.clock.now_utc_ms();
        u.status = TradeStatus::Filled;
        u.order_qty = Shares::of(12000);
        u.filled_qty = Shares::of(12000);
        u.deals_qty = Shares::of(12000);
        u.avg_fill_price = px("0.1250");
        u.exact_avg_fill_price = ratio("0.12500042");  // 8-dp avg * 12000 would be 1500.0050 -> $1500.00!
        u.exact_cum_gross = money("1500.01");          // exact I128 sum rounded once
        u.exact_cum_value = money("1500.0051");
        auto ev = engine::process_single_order_update(*e.ctx, u);
        REQUIRE(ev.has_value());
        const auto saved = e.ledger->get_order_by_id(o.id);
        REQUIRE(saved.has_value());
        CHECK(saved->notional_usd == money("1500.01"));
        const auto fills = e.ledger->list_order_fills(o.id);
        REQUIRE(fills.size() == 1);
        CHECK(fills[0].notional_usd == money("1500.01"));
    }

    // C2 TW: 26 lots * 10.00 + 1 lot * 10.05 = NT$270,050.00 (never 10.0019 * 27000 = NT$270,051.30!)
    {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 0), false);
        seed_cash(e, "500000.00");
        auto o = mk_ord(e, "ord-c2-tw", "B-C2-TW", "2884", Action::Buy, 27000, "10.05");
        BrokerTradeStatus u;
        u.broker_order_id = o.broker_order_id;
        u.symbol = "2884";
        u.action = Action::Buy;
        u.has_action = true;
        u.order_datetime_ms = e.clock.now_utc_ms();
        u.status = TradeStatus::Filled;
        u.order_qty = Shares::of(27000);
        u.filled_qty = Shares::of(27000);
        u.deals_qty = Shares::of(27000);
        u.avg_fill_price = px("10.0019");
        u.exact_cum_gross = money("270050.00");
        u.exact_cum_value = money("270050.00");
        auto ev = engine::process_single_order_update(*e.ctx, u);
        REQUIRE(ev.has_value());
        const auto saved = e.ledger->get_order_by_id(o.id);
        REQUIRE(saved.has_value());
        CHECK(saved->notional_usd == money("270050.00"));
        const auto pools = e.ctx->pools();
        CHECK(pools.broker_cash_usd == money("500000.00") - saved->notional_usd - saved->booked_fee_usd);
    }

    // C1: Regressing execution report (filled_qty=1 @ $10 after booking 10 @ $11 tentative) MUST NOT re-price 10 shares!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 5), false);
        seed_cash(e, "5000.00");
        auto o = mk_ord(e, "ord-c1", "B-C1", "AAPL", Action::Buy, 20, "11.00");
        BrokerTradeStatus t1;
        t1.broker_order_id = o.broker_order_id;
        t1.symbol = "AAPL";
        t1.action = Action::Buy;
        t1.has_action = true;
        t1.order_datetime_ms = e.clock.now_utc_ms();
        t1.status = TradeStatus::PartiallyFilled;
        t1.order_qty = Shares::of(20);
        t1.filled_qty = Shares::of(10);
        t1.avg_fill_price = px("11.00");
        t1.price_is_tentative = true;
        REQUIRE(engine::process_single_order_update(*e.ctx, t1).has_value());

        BrokerTradeStatus regress;
        regress.broker_order_id = o.broker_order_id;
        regress.symbol = "AAPL";
        regress.action = Action::Buy;
        regress.has_action = true;
        regress.order_datetime_ms = e.clock.now_utc_ms();
        regress.status = TradeStatus::PartiallyFilled;
        regress.order_qty = Shares::of(20);
        regress.filled_qty = Shares::of(1);
        regress.deals_qty = Shares::of(1);
        regress.avg_fill_price = px("10.00");
        regress.price_is_tentative = false;
        (void)engine::process_single_order_update(*e.ctx, regress);
        const auto after = e.ledger->get_order_by_id(o.id);
        REQUIRE(after.has_value());
        CHECK(after->tentative_fill_price);
        CHECK(after->notional_usd == money("110.00"));

        // Regressed terminal Cancelled claiming filled_qty=0 after 10 booked -> quarantined to NeedsReview!
        BrokerTradeStatus bad_term = regress;
        bad_term.status = TradeStatus::Cancelled;
        bad_term.filled_qty = Shares::of(0);
        (void)engine::process_single_order_update(*e.ctx, bad_term);
        const auto q = e.ledger->get_order_by_id(o.id);
        REQUIRE(q.has_value());
        CHECK(q->status == OrderStatus::NeedsReview);
    }

    // C3: Manual cumulative fee override < booked_fee_usd is REJECTED (zero fee/cash divergence!)
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 10), false);
        seed_cash(e, "10000.00");
        auto o = mk_ord(e, "ord-c3", "B-C3", "MSFT", Action::Buy, 10, "100.00");
        BrokerTradeStatus p1;
        p1.broker_order_id = o.broker_order_id;
        p1.symbol = "MSFT";
        p1.action = Action::Buy;
        p1.has_action = true;
        p1.order_datetime_ms = e.clock.now_utc_ms();
        p1.status = TradeStatus::PartiallyFilled;
        p1.order_qty = Shares::of(10);
        p1.filled_qty = Shares::of(5);
        p1.deals_qty = Shares::of(5);
        p1.avg_fill_price = px("100.00");
        p1.exact_cum_gross = money("500.00");
        REQUIRE(engine::process_single_order_update(*e.ctx, p1, money("10.00")).has_value());
        auto mid = e.ledger->get_order_by_id(o.id);
        REQUIRE(mid.has_value());
        CHECK(mid->booked_fee_usd == money("10.00"));
        CHECK(mid->fee_usd == money("10.00"));

        // Move to NeedsReview and attempt MarkFilled with lower cumulative fee $5.00 -> must throw EngineError!
        mid->status = OrderStatus::NeedsReview;
        e.ledger->save_order(*mid);
        engine::ReviewRequest req;
        req.order_id = o.id;
        req.action = engine::ReviewAction::MarkFilled;
        req.fill_price = px("100.00");
        req.filled_quantity = Shares::of(10);
        req.fee = money("5.00");
        CHECK_THROWS_AS((void)engine::resolve_review_order(*e.ctx, req), engine::EngineError);
        const auto intact = e.ledger->get_order_by_id(o.id);
        REQUIRE(intact.has_value());
        CHECK(intact->filled_quantity == Shares::of(5));
        CHECK(intact->fee_usd == intact->booked_fee_usd);
    }

    // H12: Full 8-dp fractional comparison distinguishes 0.10000001 vs 0.10000002 (zero 6-dp rounding suppression!)
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 15), false);
        seed_cash(e, "5000.00");
        auto o = mk_ord(e, "ord-h12", "B-H12", "NVDA", Action::Buy, 1, "100.00");
        o.acknowledged_fractional_qty = ratio("0.10000001");
        e.ledger->save_order(o);
        BrokerTradeStatus frac;
        frac.broker_order_id = o.broker_order_id;
        frac.symbol = "NVDA";
        frac.action = Action::Buy;
        frac.has_action = true;
        frac.order_datetime_ms = e.clock.now_utc_ms();
        frac.status = TradeStatus::PartiallyFilled;
        frac.order_qty = Shares::of(1);
        frac.has_fractional_fill = true;
        frac.exact_filled_qty = ratio("0.10000002");
        frac.avg_fill_price = px("100.00");
        auto ev = engine::process_single_order_update(*e.ctx, frac);
        REQUIRE(ev.has_value());
        CHECK(ev->type == "order_needs_review");
        const auto after = e.ledger->get_order_by_id(o.id);
        REQUIRE(after.has_value());
        CHECK(after->status == OrderStatus::NeedsReview);
        CHECK(after->last_fractional_qty == ratio("0.10000002"));
    }
}

TEST_CASE("RT2: C4 cancel coverage, C5 durable unverified_cancel quarantine, C6 identity, H7 immediate fill, H8 cooldown") {
    const AccountSelector s_acct{"S", "9A95", "1234567", "", true};
    const AccountSelector h_acct{"H", "9A95", "H987654", "", true};

    // C4: status.order_quantity == 0 MUST NOT confirm TW ROD or US cancel; TW IOC still passes!
    {
        FeedJson tw_rod = {{"contract", {{"code", "2330"}}},
                           {"order", {{"id", "TW1"}, {"action", "Buy"}, {"quantity", 2}, {"time_in_force", "ROD"},
                                      {"account", s_acct.to_json()}}},
                           {"status", {{"status", "Cancelled"}, {"order_quantity", 0}, {"deal_quantity", 0},
                                       {"cancel_quantity", 0}}}};
        CHECK(verify_tw_cancel_evidence(ratio("2"), ratio("0"), ratio("0"), tw_rod, s_acct, "TW1", true) ==
              CancelVerifyOutcome::Unconfirmed);

        FeedJson tw_ioc = tw_rod;
        tw_ioc["order"]["time_in_force"] = "IOC";
        CHECK(verify_tw_cancel_evidence(ratio("2"), ratio("0"), ratio("0"), tw_ioc, s_acct, "TW1", true) ==
              CancelVerifyOutcome::ConfirmedCancelled);

        FeedJson us_zero = {{"contract", {{"code", "AAPL"}}},
                            {"order", {{"id", "US1"}, {"action", "Buy"}, {"quantity", 10}, {"time_in_force", "DAY"},
                                       {"account", h_acct.to_json()}}},
                            {"status", {{"status", "Cancelled"}, {"order_quantity", 0}, {"deal_quantity", 0},
                                        {"cancel_quantity", 0}}}};
        CHECK(verify_us_cancel_evidence(ratio("10"), ratio("0"), ratio("0"), us_zero, h_acct, "US1", true, false) ==
              CancelVerifyOutcome::Unconfirmed);
    }

    // C5 + C6: counter regression on Submitted quarantines to Unknown + unverified_cancel; remember_trade_locked detects contradiction
    {
        NativeSessionState st;
        FeedJson t_ok = {{"contract", {{"code", "AAPL"}}},
                         {"order", {{"id", "U1"}, {"action", "Buy"}, {"quantity", 10}, {"seqno", "S1"}, {"ordno", "O1"},
                                    {"account", h_acct.to_json()}}},
                         {"status", {{"status", "PartFilled"}, {"deal_quantity", 4}, {"cancel_quantity", 3}}}};
        CHECK(remember_trade_locked(st, 1, t_ok, h_acct, "2026-12-15", "U1"));

        const TrackedTrade& tracked = st.trades_by_alias.at(make_trade_key(h_acct, "U1"));
        FeedJson regressed = t_ok;
        regressed["status"]["status"] = "Submitted";
        regressed["status"]["cancel_quantity"] = 0;  // regressed from 3 -> 0!
        FeedJson norm = normalize_trade_wire(regressed, "U1");
        enforce_cancel_evidence_on_wire(norm, regressed, true, h_acct, &tracked, true);
        CHECK(wire_str(field(norm, "status")) == "Unknown");
        CHECK(field(norm, "unverified_cancel").get<bool>());

        // Contradictory order_qty rejected by remember_trade_locked!
        FeedJson bad_qty = t_ok;
        bad_qty["order"]["quantity"] = 50;
        CHECK_FALSE(remember_trade_locked(st, 1, bad_qty, h_acct, "2026-12-15", "U1"));
    }

    // C5 + C4/C6 engine side: durable unverified_cancel KV survives later Submitted AND incremental !full fill, clears on full fill
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 12, 0), false);
        seed_cash(e, "10000.00");
        auto o = mk_ord(e, "ord-c5", "B-C5", "AAPL", Action::Buy, 10, "100.00");
        o.user_cancel_requested = true;
        e.ledger->save_order(o);
        BrokerTradeStatus uc;
        uc.broker_order_id = o.broker_order_id;
        uc.symbol = "AAPL";
        uc.action = Action::Buy;
        uc.has_action = true;
        uc.order_datetime_ms = e.clock.now_utc_ms();
        uc.status = TradeStatus::Unknown;
        uc.order_qty = Shares::of(10);
        uc.unverified_cancel = true;
        REQUIRE(engine::process_single_order_update(*e.ctx, uc).has_value());
        CHECK(e.ledger->get_order_by_id(o.id)->status == OrderStatus::NeedsReview);
        CHECK(e.ledger->get_kv("unverified_cancel:" + o.id).has_value());

        // Later clean Submitted poll MUST NOT reactivate NeedsReview!
        BrokerTradeStatus sub = uc;
        sub.unverified_cancel = false;
        sub.status = TradeStatus::Submitted;
        (void)engine::process_single_order_update(*e.ctx, sub);
        CHECK(e.ledger->get_order_by_id(o.id)->status == OrderStatus::NeedsReview);

        // Incremental partial fill books verified shares atomically while KEEPING NeedsReview!
        BrokerTradeStatus pf = sub;
        pf.status = TradeStatus::PartiallyFilled;
        pf.filled_qty = Shares::of(3);
        pf.deals_qty = Shares::of(3);
        pf.avg_fill_price = px("100.00");
        REQUIRE(engine::process_single_order_update(*e.ctx, pf).has_value());
        auto after_pf = e.ledger->get_order_by_id(o.id);
        REQUIRE(after_pf.has_value());
        CHECK(after_pf->filled_quantity == Shares::of(3));
        CHECK(after_pf->status == OrderStatus::NeedsReview);

        // Wrong order_qty / symbol update is rejected to NeedsReview!
        auto o2 = mk_ord(e, "ord-c6", "B-C6", "TSLA", Action::Buy, 5, "200.00");
        BrokerTradeStatus bad_id;
        bad_id.broker_order_id = o2.broker_order_id;
        bad_id.symbol = "TSLA";
        bad_id.action = Action::Buy;
        bad_id.has_action = true;
        bad_id.order_datetime_ms = e.clock.now_utc_ms();
        bad_id.status = TradeStatus::Cancelled;
        bad_id.order_qty = Shares::of(99);
        REQUIRE(engine::process_single_order_update(*e.ctx, bad_id).has_value());
        CHECK(e.ledger->get_order_by_id(o2.id)->status == OrderStatus::NeedsReview);

        // Verified full fill clears durable unverified_cancel KV on ord-c5!
        BrokerTradeStatus full = pf;
        full.status = TradeStatus::Filled;
        full.filled_qty = Shares::of(10);
        full.deals_qty = Shares::of(10);
        REQUIRE(engine::process_single_order_update(*e.ctx, full).has_value());
        CHECK(e.ledger->get_order_by_id(o.id)->status == OrderStatus::Filled);
        CHECK_FALSE(e.ledger->get_kv("unverified_cancel:" + o.id).has_value());
    }

    // H7: Immediate fill returned in place_order settles atomically in OrderGateway::submit()!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 30), false);
        seed_cash(e, "10000.00");
        e.mock->quotes["AAPL"] = px("100.00");
        BrokerTradeStatus init;
        init.broker_order_id = "IMM-1";
        init.symbol = "AAPL";
        init.action = Action::Buy;
        init.has_action = true;
        init.order_datetime_ms = e.clock.now_utc_ms();
        init.status = TradeStatus::Filled;
        init.order_qty = Shares::of(5);
        init.filled_qty = Shares::of(5);
        init.deals_qty = Shares::of(5);
        init.avg_fill_price = px("100.00");
        init.exact_cum_gross = money("500.00");
        BrokerOrderResult place_r;
        place_r.broker_order_id = "IMM-1";
        place_r.status = OrderOutcome::Submitted;
        place_r.notional = money("500.00");
        place_r.initial_trade = init;
        e.mock->results.push_back(place_r);
        engine::SubmitIntent intent;
        intent.draft.symbol = "AAPL";
        intent.draft.action = Action::Buy;
        intent.draft.quantity = Shares::of(5);
        intent.draft.limit_price = px("100.00");
        intent.draft.order_type = storage::OrderKind::Lmt;
        intent.draft.tif = storage::TifType::Day;
        intent.draft.leg_type = storage::LegType::Spot;
        const auto res = e.gw->submit(intent);
        CHECK(res.kind == engine::SubmitKind::Filled);
        CHECK(res.order.status == OrderStatus::Filled);
        CHECK(res.order.filled_quantity == Shares::of(5));
        CHECK(e.ledger->list_order_fills(res.order.id).size() == 1);
    }

    // H8: request_cancel_order persists >= 30s cooldown & reactivation preserves future cooldown
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 40), false);
        seed_cash(e, "10000.00");
        auto o = mk_ord(e, "ord-h8", "B-H8", "AAPL", Action::Buy, 5, "100.00");
        const auto cr = engine::request_cancel_order(*e.ctx, o.id, "test cooldown");
        CHECK(cr.pending);
        auto after = e.ledger->get_order_by_id(o.id);
        REQUIRE(after.has_value());
        CHECK(engine::cancel_cooldown_active(*e.ctx, *after));
        const std::string saved_retry = after->next_cancel_retry_at.value_or("");
        REQUIRE(!saved_retry.empty());
        // Transition to NeedsReview then reactivate via Submitted -> must KEEP future next_cancel_retry_at!
        after->status = OrderStatus::NeedsReview;
        e.ledger->save_order(*after);
        BrokerTradeStatus sub;
        sub.broker_order_id = o.broker_order_id;
        sub.symbol = "AAPL";
        sub.action = Action::Buy;
        sub.has_action = true;
        sub.order_datetime_ms = e.clock.now_utc_ms();
        sub.status = TradeStatus::Submitted;
        sub.order_qty = Shares::of(5);
        (void)engine::process_single_order_update(*e.ctx, sub);
        const auto reac = e.ledger->get_order_by_id(o.id);
        REQUIRE(reac.has_value());
        CHECK(reac->status == OrderStatus::CancelPending);
        CHECK(reac->next_cancel_retry_at.value_or("") == saved_retry);
    }
}

TEST_CASE("RT3: C7/P1-03 reserved_share & empty summary no-redispatch + H11 single vs daily cap & non-object stock_info") {
    // H11: separate single-order cap (10 lots) vs daily cap (30 lots)
    {
        DispositionInfo d;
        d.level = 1;
        d.max_lots_single_order = 10;
        d.max_lots_total_orders = 30;
        CHECK_FALSE(d.needs_prepay_with_daily(Shares::of(5000), Shares::of(12000)));  // 5 <= 10 AND 12 <= 30!
        CHECK(d.needs_prepay_with_daily(Shares::of(11000), Shares::of(11000)));       // 11 > 10
        CHECK(d.needs_prepay_with_daily(Shares::of(5000), Shares::of(31000)));        // 31 > 30
    }

    // C7: early empty summary after timeout MUST NOT clear pending or double-dispatch reserve_stock()!
    {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 0), false);
        seed_cash(e, "500000.00");
        DispositionInfo disp;
        disp.level = 1;
        disp.prepay_ratio = ratio("1.0");
        e.mock->dispositions["2330"] = disp;
        e.mock->reserve_result = {false, "處置股預收券 reserve_stock 結果不明（逾時）"};

        // Attempt 1: ambiguous timeout -> persists pending {baseline:0, delta:2000}
        auto r1 = engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(2000));
        CHECK_FALSE(r1.ok);
        CHECK(e.mock->reserves.size() == 1);

        // Attempt 2: broker summary returns lagging empty {} (0 shares) with no failure detail -> MUST STAY BLOCKED, NO REDISPATCH!
        e.mock->reserved_stocks = std::map<std::string, Shares>{};
        auto r2 = engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(2000));
        CHECK_FALSE(r2.ok);
        CHECK(e.mock->reserves.size() == 1);

        // Attempt 3: broker summary confirms 2,000 reserved shares -> auto-clears pending & succeeds with ZERO duplicate call!
        e.mock->reserved_stocks = std::map<std::string, Shares>{{"2330", Shares::of(2000)}};
        auto r3 = engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(2000));
        CHECK(r3.ok);
        CHECK(e.mock->reserves.size() == 1);

        // Attempt 4: another ambiguous timeout, then stock.reserve_detail confirms status=false -> clears pending & retries!
        e.mock->reserve_result = {false, "處置股預收券 reserve_stock 結果不明（逾時）"};
        auto r4 = engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(3000));
        CHECK_FALSE(r4.ok);
        CHECK(e.mock->reserves.size() == 2);
        e.mock->reserved_stocks = std::map<std::string, Shares>{{"2330", Shares::of(2000)}};
        e.mock->reserve_details = std::vector<ReserveStockDetailItem>{
            ReserveStockDetailItem{"2330", Shares::of(1000), false, "failed", e.ctx->now_ms()}};
        e.mock->reserve_result = {true, "ok"};
        auto r5 = engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(3000));
        CHECK(r5.ok);
        CHECK(e.mock->reserves.size() == 3);
    }

    // C7/P1-03 + H11 over real NativeShioajiTransport + ShioajiTWBroker (reserved_share + non-object stock_info -> status_unknown)
    {
        MockShioajiV181Server srv;
        core::SystemClock clk;
        srv.set_handler([&](const RecordedRequest& r) -> MockResponse {
            if (r.method == "GET" && r.path == "/api/v1/info") {
                return {200, FeedJson{{"version", "1.8.1"}, {"simulation", true}, {"instance_id", srv.instance_id()}}.dump()};
            }
            if (r.method == "GET" && r.path == "/api/v1/health") {
                return {200, FeedJson{{"status", "healthy"}, {"version", "1.8.1"}, {"instance_id", srv.instance_id()},
                                      {"token_stale", false}}.dump()};
            }
            if (r.method == "GET" && r.path == "/api/v1/auth/accounts") return {200, default_accounts_json().dump()};
            if (r.method == "POST" && r.path == "/api/v1/order/trade_cache_health") return {200, R"({"state":"Healthy","reasons":[]})"};
            if (r.method == "POST" && r.path == "/api/v1/stream/subscribe/halt_stk_us") return {200, R"({"success":true})"};
            if (r.method == "GET" && r.path == "/api/v1/stream/us_halts") {
                return {200, R"({"subscribed":true,"last_seq":0,"gaps":0,"ignored":0,"halts":[]})"};
            }
            if (r.method == "POST" && r.path == "/api/v1/order/stock_reserve_summary") {
                return {200, R"({"error":null,"response":{"stocks":[{"contract":{"code":"2330"},"reserved_share":3000,"reserved_amount":0}]}})"};
            }
            if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts/2330/info", 0) == 0) {
                return {200, "[]"};  // malformed non-object -> MUST map to -32000 -> status_unknown=true (H11)!
            }
            return {404, R"({"code":404,"message":"not found"})"};
        });
        NativeTransportOptions opt;
        opt.tier = SidecarTier::Sim;
        opt.base_url_override = srv.base_url();
        opt.watchdog = false;
        auto tr = std::make_shared<NativeShioajiTransport>(opt, clk);
        REQUIRE(tr->start().has_value());
        m3test::MockHttp free_http;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, free_http, clk, cal, nullptr, &board);
        SessionPool pool;
        ShioajiDeps deps{tr, md, board, clk, cal, pool};
        ShioajiCredentials creds{"K1", "S1", "", "", "", true};
        ShioajiTWBroker tw(deps, creds, market::TwFeeParams{});
        REQUIRE(tw.connect().connected);

        const auto res = tw.list_reserved_stocks();
        REQUIRE(res.has_value());
        CHECK(res->at("2330") == Shares::of(3000));

        // H11: malformed non-object stock_info MUST return -32000 (NOT -32020 ContractNotFoundError!)
        const auto bad_ci =
            tr->call("contract.info", FeedJson{{"session_id", tw.session_id()}, {"login_id", tw.login_id()},
                                               {"region", "TW"}, {"code", "2330"}});
        REQUIRE_FALSE(bad_ci.has_value());
        CHECK(bad_ci.error().code == -32000);
        tw.disconnect();
        tr->stop();
    }
}

TEST_CASE("RT4: H4 pre-dispatch US halt & gap SSE confirm, H5/H6 relogin gen & lease CAS, H9 report ack, H10/P2 guards") {
    MockShioajiV181Server srv;
    core::SystemClock clk;
    std::mutex mu;
    int place_http_calls = 0;
    int halt_gaps = 1;
    srv.set_handler([&](const RecordedRequest& r) -> MockResponse {
        const std::lock_guard<std::mutex> lk(mu);
        if (r.method == "GET" && r.path == "/api/v1/info") {
            return {200, FeedJson{{"version", "1.8.1"}, {"simulation", true}, {"instance_id", srv.instance_id()}}.dump()};
        }
        if (r.method == "GET" && r.path == "/api/v1/health") {
            return {200, FeedJson{{"status", "healthy"}, {"version", "1.8.1"}, {"instance_id", srv.instance_id()},
                                  {"token_stale", false}}.dump()};
        }
        if (r.method == "GET" && r.path == "/api/v1/auth/accounts") return {200, default_accounts_json().dump()};
        if (r.method == "POST" && r.path == "/api/v1/order/trade_cache_health") return {200, R"({"state":"Healthy","reasons":[]})"};
        if (r.method == "POST" && r.path == "/api/v1/stream/subscribe/halt_stk_us") return {200, R"({"success":true})"};
        if (r.method == "GET" && r.path == "/api/v1/stream/us_halts") {
            return {200, FeedJson{{"subscribed", true}, {"last_seq", 5}, {"gaps", halt_gaps}, {"ignored", 0},
                                  {"halts", FeedJson::array({FeedJson{{"scope", "symbol"}, {"exchange", "NASDAQ"},
                                                                      {"code", "AAPL"}, {"tradable_status", 2},
                                                                      {"seq", 5}}})}}
                             .dump()};
        }
        if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts?", 0) == 0) {
            return {200, R"({"contracts":[{"security_type":"STK","region":"US","exchange":"NASDAQ","code":"AAPL","currency":"USD"}]})"};
        }
        if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts/AAPL", 0) == 0) {
            return {200, R"({"security_type":"STK","region":"US","exchange":"NASDAQ","code":"AAPL","currency":"USD"})"};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/place_order") {
            ++place_http_calls;
            return {500, R"({"code":500,"message":"should never dispatch while halted!"})"};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/trades") {
            return {200, "[]"};
        }
        return {404, R"({"code":404,"message":"not found"})"};
    });
    NativeTransportOptions opt;
    opt.tier = SidecarTier::Sim;
    opt.base_url_override = srv.base_url();
    opt.watchdog = false;
    auto tr = std::make_shared<NativeShioajiTransport>(opt, clk);
    REQUIRE(tr->start().has_value());

    // Open session #1 (gaps=1 -> halt_coverage_ok == false, AAPL halted in transport halt_book!)
    auto o1 = tr->call("session.open", FeedJson{{"api_key", "K1"}, {"secret_key", "S1"}, {"simulation", true}});
    REQUIRE(o1.has_value());
    const std::string sid = wire_str(field(*o1, "session_id"));
    const std::int64_t lid1 = wire_int(field(*o1, "login_id")).value_or(0);
    const std::int64_t lease1 = wire_int(field(*o1, "lease_epoch")).value_or(0);
    CHECK(wire_int(field(*o1, "transport_gen")).value_or(0) == tr->generation());
    CHECK_FALSE(tr->halt_coverage_ok());

    // H4: Order-lane pre-dispatch US halt book blocks AAPL order BEFORE HTTP transfer!
    auto blocked = tr->call("order.place",
                            FeedJson{{"session_id", sid}, {"login_id", lid1}, {"account", "us"}, {"code", "AAPL"},
                                     {"action", "Buy"}, {"price_type", "LMT"}, {"time_in_force", "DAY"},
                                     {"price", "190.00"}, {"quantity", 1}});
    REQUIRE_FALSE(blocked.has_value());
    CHECK(blocked.error().code == -32022);
    CHECK(place_http_calls == 0);

    // H6: session.open reuse bumps lease_epoch so stale session.close(expect_lease_epoch=lease1) is skipped!
    auto o2 = tr->call("session.open", FeedJson{{"api_key", "K1"}, {"secret_key", "S1"}, {"simulation", true}});
    REQUIRE(o2.has_value());
    const std::int64_t lease2 = wire_int(field(*o2, "lease_epoch")).value_or(0);
    CHECK(lease2 > lease1);
    auto stale_close = tr->call("session.close", FeedJson{{"session_id", sid}, {"expect_login_id", lid1},
                                                          {"expect_lease_epoch", lease1}});
    REQUIRE(stale_close.has_value());
    CHECK(field(*stale_close, "skipped").get<bool>());

    // H5: ShioajiUSBroker forced relogin succeeds WITHOUT self-rejecting its own generation bump!
    m3test::MockHttp free_http;
    market::TwseCalendarRegistry cal;
    market::QuoteBoard board;
    feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::US, 60'000, false, false}, free_http, clk, cal, nullptr, &board);
    SessionPool pool;
    ShioajiDeps deps{tr, md, board, clk, cal, pool};
    ShioajiCredentials creds{"K1", "S1", "", "", "", true};
    ShioajiUSBroker us(deps, creds);
    REQUIRE(us.connect().connected);
    const std::int64_t old_lid = us.login_id();
    us.request_relogin();
    const auto relog = us.connect();
    CHECK(relog.connected);
    CHECK(us.login_id() > old_lid);

    // H5: Stale login_id RPC rejected pre-dispatch with -32011!
    auto stale_rpc = tr->call("order.sync", FeedJson{{"session_id", sid}, {"login_id", old_lid}, {"account", "us"}});
    REQUIRE_FALSE(stale_rpc.has_value());
    CHECK(stale_rpc.error().code == -32011);

    // H9: order.sync returns report_watermark and report.ack_recovery succeeds
    auto sync_r = tr->call("order.sync",
                           FeedJson{{"session_id", sid}, {"login_id", us.login_id()}, {"account", "us"}, {"force", true}});
    REQUIRE(sync_r.has_value());
    const FeedJson& rwm = field(*sync_r, "report_watermark");
    REQUIRE(rwm.is_object());
    auto ack_r = tr->call("report.ack_recovery",
                          FeedJson{{"session_id", sid}, {"login_id", us.login_id()},
                                   {"sse_gen", field(rwm, "sse_gen")}, {"watermark", field(rwm, "watermark")}});
    REQUIRE(ack_r.has_value());

    // H10 + P2 checks:
    // 1) Empty {} SSE heartbeat rejected; valid {"type":"heartbeat"} accepted
    NativeReportIdentity rid;
    CHECK_FALSE(normalize_sse_event(sid, "heartbeat", FeedJson::object(), 1, rid, 1000).has_value());
    CHECK(normalize_sse_event(sid, "heartbeat", FeedJson{{"type", "heartbeat"}}, 1, rid, 1000).has_value());
    // 2) parse_us_balance rejects malformed "0000-00-00" settlement date (marks payload malformed!)
    const FeedJson bal = {{"currency", "USD"}, {"status", "Fetched"}, {"buying_power", "1000.00"}, {"balance", "1000.00"}};
    const FeedJson bad_settle = FeedJson::array({FeedJson{{"currency", "USD"}, {"net_amount", "-100.00"}, {"date", "0000-00-00"}}});
    const auto pb = parse_us_balance(bal, bad_settle, {}, ny("2026-12-15", 11, 0));
    REQUIRE(pb.has_value());
    CHECK_FALSE(pb->settlement_verified);
    CHECK(pb->settlement_payload_malformed);
    // 3) user_facing_broker_error translates token_stale / X-Shioaji-Instance / sidecar_exit cleanly
    const std::string zh = core::text::user_facing_broker_error("native health probe failed: daemon token_stale");
    CHECK(zh.find("token_stale") == std::string::npos);
    CHECK(zh.find("工作階段") != std::string::npos);

    us.disconnect();
    tr->stop();
}

}  // namespace
