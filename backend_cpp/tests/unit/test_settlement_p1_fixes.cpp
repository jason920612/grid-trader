// Regression suite closing Chief Auditor D01-P1-01, D01-P1-02, D01-P2-01, CRO-P3-01, and CRO-P3-02.
#include "broker/shioaji_tw.hpp"
#include "core/log.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/order_gateway.hpp"
#include "engine/reconcile.hpp"
#include "engine/settlement_fallback.hpp"
#include "engine/us_settlement.hpp"
#include "m4a_support.hpp"

#include <doctest/doctest.h>

#include <string>
#include <vector>

namespace {

using namespace gt;
using core::BrokerType;
using core::Money;
using core::Px;
using core::Ratio;
using core::Shares;
using engine::Json;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::ratio;
using m4a::tpe;

void add_fill(m4a::Env& e, const std::string& oid, core::Action act, const std::string& sym, std::int64_t qty,
              const char* limit_p, const char* fill_p, const char* notional, const char* fee,
              const std::string& session_date, const std::string& ts_iso) {
    storage::OrderRecord o;
    o.id = oid;
    o.broker_order_id = "BRK-" + oid;
    o.symbol = sym;
    o.action = act;
    o.quantity = Shares::of(qty);
    o.filled_quantity = Shares::of(qty);
    o.limit_price = px(limit_p);
    o.notional_usd = money(notional);
    o.fee_usd = money(fee);
    o.status = core::OrderStatus::Filled;
    o.submitted_et_date = session_date;
    o.effective_et_date = session_date;
    o.created_at = ts_iso;
    o.updated_at = ts_iso;
    e.ledger->save_order(o);

    storage::OrderFill f;
    f.id = "fill-" + oid;
    f.order_id = oid;
    f.broker_order_id = o.broker_order_id;
    f.symbol = sym;
    f.action = act == core::Action::Buy ? "BUY" : "SELL";
    f.delta_qty = Shares::of(qty);
    f.cum_filled_qty = Shares::of(qty);
    f.fill_price = px(fill_p);
    f.notional_usd = money(notional);
    f.fee_usd = money(fee);
    f.created_at = ts_iso;
    e.ledger->record_order_fill(f);
}

TEST_CASE("D01-P1-02: Same-NY-day limit spread release blocks deficit buys, rejects ghost cash ack, and reports exact net") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-11", 16, 30), false);
    e.settings.strict_live_balance_check = true;
    e.settings.auto_sync_broker_cash = false;
    e.settings.fee_rate_pct = ratio("0.08");
    e.settings.cash_reconcile_tolerance_usd = money("1.00");

    // Same-day limit $110 filled at $100 x 100 shares -> booked $10,008.00; EOD released $1,001.50 spread,
    // retaining only fill * 0.15% ($10,015.00 in raw_tot - raw_avail).
    add_fill(e, "ord-eod", core::Action::Buy, "NVDA", 100, "110.00", "100.00", "10000.00", "8.00", "2026-12-11",
             "2026-12-11T15:00:00Z");
    e.set_cash(money("20000.00"));
    e.mock->live_balance_check = true;

    broker::BrokerAccountBalance bal;
    bal.currency = "USD";
    bal.total_cash = money("30008.00");
    bal.available_cash = money("19993.00");
    bal.pending_settlement = money("-10008.00");
    bal.pending_payable = money("10008.00");
    bal.settlement_verified = true;
    bal.buy_settlements_prefunded = true;
    bal.settlement_rows = {broker::BrokerSettlement{"2026-12-14", money("-10008.00"), std::nullopt, "USD"}};
    e.mock->balance = bal;

    // 1) Balanced account after EOD spread release: exact match and exact pending_payable_usd == $10,008.00.
    const auto rep_ok = engine::build_cash_report(*e.ctx, e.settings, 0, 0);
    CHECK(rep_ok.status == "matched");
    CHECK(rep_ok.adjusted_diff.value_or(money("-99")) == Money{});
    const Json wd_ok = engine::compute_safe_withdrawable(*e.ctx, true);
    CHECK(wd_ok["pending_payable_usd"].get<double>() == doctest::Approx(10008.0));

    // 2) Scenario B: External -$1,000 shortfall (< released spread $1,001.50) MUST still fail buy gate with CashMismatch.
    e.clock.advance_ms(35'000);
    bal.total_cash = money("29008.00");
    bal.available_cash = money("18993.00");
    e.mock->balance = bal;
    const auto rep_1k = engine::build_cash_report(*e.ctx, e.settings, 0, 0);
    CHECK(rep_1k.status == "mismatch");
    CHECK(rep_1k.adjusted_diff.value_or(Money{}) == money("-1000.00"));
    engine::CashGateOptions gopt;
    gopt.force_refresh_broker = true;
    const auto g_1k = engine::evaluate_buy_cash_gate(*e.ctx, money("100.00"), gopt);
    CHECK_FALSE(g_1k.allowed);
    CHECK(g_1k.block_code == engine::BlockCode::CashMismatch);

    // 3) Scenario A: External -$2,000 shortfall -> acknowledge_cash_deficit writes exact $18,000 (ZERO ghost cash).
    e.clock.advance_ms(35'000);
    bal.total_cash = money("28008.00");
    bal.available_cash = money("17993.00");
    e.mock->balance = bal;
    (void)engine::acknowledge_cash_deficit(*e.ctx, "同日價差釋放後轉出兩千", true, "idem-p102-2k");
    CHECK(e.ctx->pools().broker_cash_usd == money("18000.00"));
}

TEST_CASE("D01-P2-01 & CRO-P3-01/02: unkeyed sync write guard, zero-maintenance post_snap preservation, and bounded fail cache") {
    // 1) D01-P2-01: mixed T-1 settled t0_sell ($5k) + T+0 future_sell ($3k) with unkeyed receivable ($3k):
    // apply_verified_balance_sync write path MUST NOT mint $3k fake cash onto local $20k (stays <= $20k, refuses/conservatively caps).
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-11", 15, 0), false);
        add_fill(e, "ord-t0-sell", core::Action::Sell, "NVDA", 50, "100.00", "100.00", "5000.00", "0.00", "2026-12-10",
                 "2026-12-10T15:00:00Z");
        add_fill(e, "ord-fut-sell", core::Action::Sell, "NVDA", 30, "100.00", "100.00", "3000.00", "0.00", "2026-12-11",
                 "2026-12-11T15:00:00Z");
        e.set_cash(money("20000.00"));
        broker::BrokerAccountBalance bal;
        bal.currency = "USD";
        bal.total_cash = money("17000.00");
        bal.available_cash = money("17000.00");
        bal.pending_settlement = money("3000.00");
        bal.pending_receivable = money("3000.00");
        bal.settlement_verified = true;
        bal.buy_settlements_prefunded = true;
        bal.settlement_rows = {broker::BrokerSettlement{"", money("3000.00"), std::nullopt, "USD"}};  // unkeyed
        (void)engine::apply_verified_balance_sync(*e.ctx, bal, std::nullopt, true, true);
        CHECK(e.ctx->pools().broker_cash_usd == money("20000.00"));  // NEVER minted to $23,000!
    }

    // 2) CRO-P3-01 & CRO-P3-02: 0.00/0.00 maintenance with pending payable does NOT wipe post_snap and does NOT slide 10s cache.
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-12", 13, 10), false);
        e.settings.strict_live_balance_check = true;
        e.set_cash(money("22937.67"));
        e.mock->live_balance_check = true;

        storage::OrderRecord pending;
        pending.id = "ord-pending";
        pending.broker_order_id = "BRK-PEND";
        pending.symbol = "SPCX";
        pending.action = core::Action::Buy;
        pending.quantity = Shares::of(10);
        pending.limit_price = px("100.00");
        pending.notional_usd = money("1000.00");
        pending.status = core::OrderStatus::Submitted;
        pending.created_at = "2026-12-12T18:00:00Z";
        e.ledger->save_order(pending);
        e.ctx->balance().last_observed_avail = money("22931.13");
        e.ctx->balance().post_snap.emplace_back(
            pending.id, engine::PostSnapBuy{money("1000.00"), money("1000.80"), Shares::of(10), e.ctx->mono_ms(),
                                            money("22931.13"), false});

        broker::BrokerAccountBalance bal_z;
        bal_z.currency = "USD";
        bal_z.available_cash = money("0.00");
        bal_z.total_cash = money("0.00");
        bal_z.pending_settlement = money("-4838.77");
        bal_z.pending_payable = money("4838.77");
        bal_z.settlement_verified = true;
        bal_z.buy_settlements_prefunded = true;
        bal_z.settlement_rows = {broker::BrokerSettlement{"2026-12-14", money("-4838.77"), std::nullopt, "USD"}};
        e.mock->balance = bal_z;

        const auto g0 = engine::evaluate_buy_cash_gate(*e.ctx, money("100.00"));
        CHECK_FALSE(g0.allowed);
        CHECK(e.ctx->balance().post_snap.size() == 1);  // CRO-P3-01: avail=0.00 never absorbs post_snap!
        const std::int64_t fail_deadline = e.ctx->balance().fail_until_mono_ms;

        // CRO-P3-02: hitting cached_unverified at +4s and +8s MUST NOT slide fail_until_mono_ms forward!
        e.clock.advance_ms(4'000);
        CHECK_FALSE(engine::evaluate_buy_cash_gate(*e.ctx, money("100.00")).allowed);
        CHECK(e.ctx->balance().fail_until_mono_ms == fail_deadline);
        e.clock.advance_ms(4'000);
        CHECK_FALSE(engine::evaluate_buy_cash_gate(*e.ctx, money("100.00")).allowed);
        CHECK(e.ctx->balance().fail_until_mono_ms == fail_deadline);

        // At +11s total (past original 10s fail cache), live bank recovery immediately unlocks buys!
        e.clock.advance_ms(3'000);
        bal_z.available_cash = money("22931.13");
        bal_z.total_cash = money("27776.44");
        e.mock->balance = bal_z;
        CHECK(engine::evaluate_buy_cash_gate(*e.ctx, money("100.00")).allowed);
    }
}

TEST_CASE("TW T+2 midnight T=1 classification, 01:39 CST overnight bank debit, and lingering past-date settlement exclusion") {
    // Part A: Exact 2026-12-14 incident reproduction + 09:05 market-hour buying power check on balanced account
    {
        m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-14", 0, 5), false);
        tw.settings.strict_live_balance_check = true;
        tw.settings.block_buy_on_cash_mismatch = true;
        tw.settings.auto_sync_broker_cash = false;
        tw.settings.tw_fee_discount = ratio("0.28");
        tw.mock->live_balance_check = true;

        // Trade on Thu 2026-12-10 09:02 CST -> T+2 settles Mon 2026-12-14; statutory=25,964, recorded=25,935.
        add_fill(tw, "ord-0050-dec10", core::Action::Buy, "0050", 280, "92.60", "92.60", "25928.00", "7.00",
                 "2026-12-10", "2026-12-10T01:02:01Z");
        tw.set_cash(money("56596.00"));  // balanced post-settlement local cash (82,560 - 25,964)

        const auto make_tw_t1_stale = [&](std::int64_t bank_twd) {
            auto b = broker::parse_tw_balance(
                broker::FeedJson{{"acc_balance", bank_twd}},
                broker::FeedJson::array({broker::FeedJson{{"date", "2026/12/14"}, {"amount", -25964}, {"T", 1}}}),
                tw.ctx->now_ms());
            REQUIRE(b.has_value());
            return *b;
        };

        // 1) 00:05 CST: bank=82,560 while Shioaji still labels 2026/12/14 with T=1 -> MUST NOT double-count inside watch!
        //    Before actual bank debit, T=0 is genuinely unconfirmed and MUST block balance sync.
        tw.mock->balance = make_tw_t1_stale(82560);
        const auto rep_pre = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep_pre.adjusted_diff.value_or(money("-99")) == Money{});
        const auto w_raw = tw.ctx->db().get_kv("tw_t0_settlement_watch");
        REQUIRE(w_raw.has_value());
        const Json w_json = Json::parse(*w_raw);
        CHECK(w_json["pre_10_bank_raw"].get<std::int64_t>() == 825600000);
        CHECK(w_json["t0_drop_tol_raw"].get<std::int64_t>() == 50000);
        CHECK_FALSE(w_json["pre_10_had_deficit"].get<bool>());
        CHECK_THROWS_AS((void)engine::apply_verified_balance_sync(*tw.ctx, *tw.mock->balance, std::nullopt, false, true),
                        engine::EngineError);

        // 2) 01:39 CST: SinoPac Bank debits 25,964 -> acc_balance drops 82,560 -> 56,596 while T=1 row stays!
        //    Exact -25,964 drop immediately confirms & persists debit_confirmed=true!
        tw.clock.set_utc_ms(tpe("2026-12-14", 1, 39));
        tw.mock->balance = make_tw_t1_stale(56596);
        engine::invalidate_live_balance_cache(*tw.ctx);
        const auto rep_0139 = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep_0139.status == "matched");
        CHECK(rep_0139.adjusted_diff.value_or(money("-99")) == Money{});
        CHECK(rep_0139.json["effective_broker_cash_usd"].get<double>() == doctest::Approx(56596.0));
        CHECK(rep_0139.json["pending_payable_usd"].get<double>() == doctest::Approx(0.0));
        const auto w_0139 = tw.ctx->db().get_kv("tw_t0_settlement_watch");
        REQUIRE(w_0139.has_value());
        CHECK(Json::parse(*w_0139)["debit_confirmed"].get<bool>());

        // 3) 09:09 CST: user deposits +30,000 TWD (56,596 -> 86,596) while resting TW grid Submitted order sits open!
        //    MUST NOT overwrite watch or re-deduct 25,964, AND sync_broker_balance_to_pools MUST succeed immediately!
        tw.clock.set_utc_ms(tpe("2026-12-14", 9, 9));
        tw.mock->balance = make_tw_t1_stale(86596);
        storage::OrderRecord resting;
        resting.id = "ord-tw-grid-rest";
        resting.broker_order_id = "0e89974d";
        resting.broker_type = BrokerType::ShioajiTwLive;
        resting.symbol = "0050";
        resting.action = core::Action::Buy;
        resting.order_type = storage::OrderKind::Lmt;
        resting.tif = storage::TifType::Rod;
        resting.quantity = core::Shares::of(36);
        resting.limit_price = px("85.50");
        resting.notional_usd = money("3078.00");
        resting.fee_usd = money("1.00");
        resting.status = core::OrderStatus::Submitted;
        resting.created_at = tw.ctx->now_iso();
        resting.updated_at = tw.ctx->now_iso();
        tw.ctx->db().save_order(resting);
        broker::BrokerTradeStatus resting_tr;
        resting_tr.broker_order_id = "0e89974d";
        resting_tr.symbol = "0050";
        resting_tr.action = core::Action::Buy;
        resting_tr.has_action = true;
        resting_tr.order_datetime_ms = tw.clock.now_utc_ms();
        resting_tr.status = broker::TradeStatus::Submitted;
        resting_tr.order_qty = core::Shares::of(36);
        tw.mock->statuses["0e89974d"] = resting_tr;
        tw.mock->all_trades.push_back(resting_tr);
        tw.ctx->set_recovery_complete(true);
        engine::invalidate_live_balance_cache(*tw.ctx);
        const auto g_0909 = engine::evaluate_buy_cash_gate(*tw.ctx, money("40000"));
        CHECK(g_0909.allowed);
        const auto p_0909 = engine::tw_combined_payable(*tw.ctx, *tw.mock->balance, money("25964"));
        CHECK_FALSE(p_0909.t0_debit_unconfirmed);
        CHECK(p_0909.adjusted_broker_payable == Money{});
        const auto synced = engine::sync_broker_balance_to_pools(*tw.ctx);
        CHECK(synced["ok"].get<bool>());
        CHECK(tw.ctx->pools().broker_cash_usd == money("86596.00"));
        // Restore local cash to 56,596 and close resting order for Steps 4-6 continuity.
        resting.status = core::OrderStatus::Cancelled;
        tw.ctx->db().save_order(resting);
        tw.mock->statuses.erase("0e89974d");
        tw.mock->all_trades.clear();
        tw.set_cash(money("56596.00"));

        // 4) 10:05 CST: even if Shioaji STILL tags 2026/12/14 as T=1, parse_tw_balance skips past T=0,
        //    watch keeps debit_confirmed=true & records 2026-12-14 in tw_t0_confirmed_dates.
        tw.clock.set_utc_ms(tpe("2026-12-14", 10, 5));
        tw.mock->balance = make_tw_t1_stale(56596);
        CHECK(tw.mock->balance->pending_payable == Money{});
        engine::invalidate_live_balance_cache(*tw.ctx);
        const auto rep_1005 = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep_1005.status == "matched");
        const auto p_1005 = engine::tw_combined_payable(*tw.ctx, *tw.mock->balance, Money{});
        CHECK_FALSE(p_1005.t0_debit_unconfirmed);

        // 5) Next day 2026-12-15 00:10 CST: if Shioaji still returns lingering 2026/12/14 row with T=0 or T=-1,
        //    confirmed settlement date 2026-12-14 is excluded -> zero phantom mismatch overnight!
        tw.clock.set_utc_ms(tpe("2026-12-15", 0, 10));
        auto bal_next = broker::parse_tw_balance(
            broker::FeedJson{{"acc_balance", 56596}},
            broker::FeedJson::array({broker::FeedJson{{"date", "2026/12/14"}, {"amount", -25964}, {"T", 0}}}),
            tw.ctx->now_ms());
        REQUIRE(bal_next.has_value());
        tw.mock->balance = *bal_next;
        engine::invalidate_live_balance_cache(*tw.ctx);
        const auto rep_next = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep_next.status == "matched");
        CHECK(rep_next.adjusted_diff.value_or(money("-99")) == Money{});
        CHECK(engine::evaluate_buy_cash_gate(*tw.ctx, money("40000")).allowed);

        // 6) CRO-P2-01: Consecutive Day 2 (`2026-12-15`) settlement (`-9,994`) debits overnight (`56,596 -> 46,602`)
        //    while confirmed Day 1 lingers as `{2026/12/14, -25964, T: -1}` both before and after 10:00 CST.
        tw.clock.set_utc_ms(tpe("2026-12-15", 0, 15));
        add_fill(tw, "ord-0050-dec11", core::Action::Buy, "0050", 100, "99.80", "99.80", "9980.00", "5.00",
                 "2026-12-11", "2026-12-11T01:02:01Z");
        tw.set_cash(money("46602.00"));  // 56,596 - 9,994 (9,980 + floor(9,980 * 0.1425%) = 9,994)
        const auto rows_d2 = broker::FeedJson::array(
            {broker::FeedJson{{"date", "2026/12/14"}, {"amount", -25964}, {"T", -1}},
             broker::FeedJson{{"date", "2026/12/15"}, {"amount", -9994}, {"T", 0}}});
        auto bal_d2_pre = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 56596}}, rows_d2, tw.ctx->now_ms());
        REQUIRE(bal_d2_pre.has_value());
        tw.mock->balance = *bal_d2_pre;
        engine::invalidate_live_balance_cache(*tw.ctx);
        const auto rep_d2_pre = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep_d2_pre.status == "matched");
        CHECK(rep_d2_pre.adjusted_diff.value_or(money("-99")) == Money{});

        tw.clock.set_utc_ms(tpe("2026-12-15", 10, 5));
        auto bal_d2 = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 46602}}, rows_d2, tw.ctx->now_ms());
        REQUIRE(bal_d2.has_value());
        CHECK(bal_d2->pending_payable == Money{});  // CRO-P1-01: expired past-dated T:-1 (2026/12/14 < 2026-12-15) excluded in parse_tw_balance!
        tw.mock->balance = *bal_d2;
        engine::invalidate_live_balance_cache(*tw.ctx);
        const auto rep_d2 = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep_d2.status == "matched");
        CHECK(rep_d2.adjusted_diff.value_or(money("-99")) == Money{});
        const auto p_d2 = engine::tw_combined_payable(*tw.ctx, *tw.mock->balance, bal_d2->pending_payable);
        CHECK_FALSE(p_d2.t0_debit_unconfirmed);
        CHECK(engine::evaluate_buy_cash_gate(*tw.ctx, money("30000")).allowed);
    }

    // Part B: CRO-P1-01 + CRO-P3-01 — expired past-dated T=0 row (< today) is isolated (no double-deduction),
    // while same-day un-debited T=0 (2026/12/15 10:05) STILL fails CLOSED with exact effective_broker_total!
    {
        m4a::Env tw_fail(BrokerType::ShioajiTwLive, tpe("2026-12-15", 0, 10), false);
        tw_fail.settings.strict_live_balance_check = true;
        tw_fail.settings.block_buy_on_cash_mismatch = true;
        tw_fail.mock->live_balance_check = true;
        tw_fail.set_cash(money("56596.00"));
        auto bal = broker::parse_tw_balance(
            broker::FeedJson{{"acc_balance", 56596}},
            broker::FeedJson::array({broker::FeedJson{{"date", "2026/12/14"}, {"amount", -25964}, {"T", 0}}}),
            tw_fail.ctx->now_ms());
        REQUIRE(bal.has_value());
        CHECK(bal->pending_payable == Money{});
        tw_fail.mock->balance = *bal;
        const auto gate = engine::evaluate_buy_cash_gate(*tw_fail.ctx, money("10000"));
        CHECK(gate.allowed);  // Expired 2026-12-14 row on 2026-12-15 is isolated!

        // CRO-P3-01 check: after 10:00 CST with un-debited T=0 (`25,964` skipped by parse_tw_balance -> pending_payable=0),
        // local_expected = 35,730 while bank = 56,596 (un-debited `-25,964` -> net = 30,632, cash_diff = -5,098).
        tw_fail.clock.set_utc_ms(tpe("2026-12-15", 10, 5));
        tw_fail.set_cash(money("35730.00"));
        auto bal_1005 = broker::parse_tw_balance(
            broker::FeedJson{{"acc_balance", 56596}},
            broker::FeedJson::array({broker::FeedJson{{"date", "2026/12/15"}, {"amount", -25964}, {"T", 0}}}),
            tw_fail.ctx->now_ms());
        REQUIRE(bal_1005.has_value());
        CHECK(bal_1005->pending_payable == Money{});
        tw_fail.mock->balance = *bal_1005;
        engine::invalidate_live_balance_cache(*tw_fail.ctx);
        const auto tw_p_1005 = engine::tw_combined_payable(*tw_fail.ctx, *bal_1005, bal_1005->pending_payable);
        const auto bnd_1005 = engine::compute_live_balance_bounds(*bal_1005, money("35730.00"), money("35730.00"),
                                                                  Money{}, Money{}, Money{}, Money{}, Money{}, tw_p_1005);
        CHECK(bnd_1005.effective_broker_total == money("30632.00"));
        CHECK(bnd_1005.cash_diff == money("-5098.00"));
        const auto gate_1005 = engine::evaluate_buy_cash_gate(*tw_fail.ctx, money("10000"));
        CHECK_FALSE(gate_1005.allowed);
        CHECK(gate_1005.block_code == engine::BlockCode::CashMismatch);
        CHECK(gate_1005.reason.find("30,632.00") != std::string::npos);
    }

    // Part C: TW resting-order sync safety boundaries — ambiguous/in-flight TW orders & US prefunded open orders STILL block!
    {
        m4a::Env tw_s(BrokerType::ShioajiTwLive, tpe("2026-12-14", 9, 15), false);
        tw_s.mock->live_balance_check = true;
        tw_s.ctx->set_recovery_complete(true);
        tw_s.set_cash(money("35730.00"));
        auto bal = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 86596}}, broker::FeedJson::array(),
                                            tw_s.ctx->now_ms());
        REQUIRE(bal.has_value());
        tw_s.mock->balance = *bal;

        const auto mk_ord = [&](const std::string& id, const std::string& bid, core::OrderStatus st) {
            storage::OrderRecord o;
            o.id = id;
            o.broker_order_id = bid;
            o.broker_type = BrokerType::ShioajiTwLive;
            o.symbol = "0050";
            o.action = core::Action::Buy;
            o.order_type = storage::OrderKind::Lmt;
            o.tif = storage::TifType::Rod;
            o.quantity = core::Shares::of(70);
            o.limit_price = px("85.00");
            o.notional_usd = money("5950.00");
            o.fee_usd = money("1.00");
            o.status = st;
            o.created_at = tw_s.ctx->now_iso();
            o.updated_at = tw_s.ctx->now_iso();
            return o;
        };

        // 1) Ambiguous statuses MUST block sync on TW live
        for (const auto st : {core::OrderStatus::PendingSubmit, core::OrderStatus::Unknown, core::OrderStatus::CancelPending}) {
            auto o = mk_ord("ord-ambig", "b-ambig", st);
            tw_s.ctx->db().save_order(o);
            CHECK_THROWS_AS((void)engine::apply_verified_balance_sync(*tw_s.ctx, *bal, std::nullopt, true, true),
                            engine::EngineError);
            o.status = core::OrderStatus::Cancelled;
            tw_s.ctx->db().save_order(o);
        }

        // 2) PartiallyFilled with tentative_fill_price=true MUST block; tentative_fill_price=false MUST allow
        auto pf = mk_ord("ord-pf", "b-pf", core::OrderStatus::PartiallyFilled);
        pf.filled_quantity = core::Shares::of(20);
        pf.fill_price = pf.limit_price;
        pf.notional_usd = pf.cum_filled_value_usd = money("1700");
        pf.booked_fee_usd = pf.fee_usd;
        REQUIRE(tw_s.ledger->record_order_fill({"fill-pf", pf.id, pf.broker_order_id, pf.symbol, "BUY",
            pf.filled_quantity, pf.filled_quantity, *pf.fill_price, pf.notional_usd, pf.booked_fee_usd, pf.created_at}));
        pf.tentative_fill_price = true;
        tw_s.ctx->db().save_order(pf);
        CHECK_THROWS_AS((void)engine::apply_verified_balance_sync(*tw_s.ctx, *bal, std::nullopt, true, true),
                        engine::EngineError);

        // 3) Missing total_cash MUST block when resting orders exist (prevents raw_avail + confirmed_res cash minting)
        pf.tentative_fill_price = false;
        tw_s.ctx->db().save_order(pf);
        auto bal_no_tot = *bal;
        bal_no_tot.total_cash.reset();
        CHECK_THROWS_AS((void)engine::apply_verified_balance_sync(*tw_s.ctx, bal_no_tot, std::nullopt, true, true),
                        engine::EngineError);

        // 4) Confirmed PartiallyFilled + valid total_cash succeeds on TW live
        broker::BrokerTradeStatus pf_tr;
        pf_tr.broker_order_id = "b-pf";
        pf_tr.symbol = "0050";
        pf_tr.action = core::Action::Buy;
        pf_tr.has_action = true;
        pf_tr.order_datetime_ms = tw_s.clock.now_utc_ms();
        pf_tr.status = broker::TradeStatus::PartiallyFilled;
        pf_tr.order_qty = core::Shares::of(70);
        pf_tr.filled_qty = core::Shares::of(20);
        pf_tr.avg_fill_price = px("85.00");
        tw_s.mock->statuses["b-pf"] = pf_tr;
        tw_s.mock->all_trades.push_back(pf_tr);
        const auto ok_pf = engine::sync_broker_balance_to_pools(*tw_s.ctx);
        CHECK(ok_pf["ok"].get<bool>());
        CHECK(tw_s.ctx->pools().broker_cash_usd == money("84895.00"));  // 86,596 - (20 x 85 + 1) pending T+2

        // 5) CRO-P1-05 + AUD-P1-03: US prefunded live resting Submitted BUY blocks when settlements are unverified
        //    OR within the 90s post-fill propagation window, and SUCCEEDS with verified T+1 payables > 90s old!
        m4a::Env us_s(BrokerType::ShioajiLive, ny("2026-12-14", 10, 0), false);
        us_s.mock->live_balance_check = true;
        us_s.ctx->set_recovery_complete(true);
        us_s.set_cash(money("20000.00"));
        broker::BrokerAccountBalance us_bal;
        us_bal.currency = "USD";
        us_bal.settlement_verified = false;
        us_bal.buy_settlements_prefunded = true;
        us_bal.total_cash = money("22000.00");
        us_bal.available_cash = money("15000.00");
        us_bal.pending_payable = money("1000.00");
        us_s.mock->balance = us_bal;
        auto uso = mk_ord("ord-us-rest", "b-us", core::OrderStatus::Submitted);
        uso.broker_type = BrokerType::ShioajiLive;
        uso.symbol = "AAPL";
        us_s.ctx->db().save_order(uso);
        // Unverified settlements with resting US BUY MUST block sync.
        CHECK_THROWS_AS((void)engine::apply_verified_balance_sync(*us_s.ctx, us_bal, std::nullopt, true, true),
                        engine::EngineError);
        // Verified settlements with a BUY fill 30s ago (< 90s propagation window) MUST still block sync.
        us_bal.settlement_verified = true;
        us_bal.settlement_rows = {broker::BrokerSettlement{"2026-12-15", money("-1001.50"), std::nullopt, "USD"}};
        us_bal.pending_payable = money("1001.50");
        us_s.mock->balance = us_bal;
        add_fill(us_s, "ord-us-recent-buy", core::Action::Buy, "NVDA", 10, "100.00", "100.00", "1000.00", "1.50",
                 "2026-12-14", core::format_iso_utc(us_s.clock.now_utc_ms() - 30'000));
        CHECK_THROWS_AS((void)engine::apply_verified_balance_sync(*us_s.ctx, us_bal, std::nullopt, true, true),
                        engine::EngineError);
        // Once > 90s after the T+1 BUY fill (with verified settlements), resting 0-fill US BUY SUCCEEDS cleanly!
        us_s.clock.advance_ms(95'000);
        const auto us_ok = engine::apply_verified_balance_sync(*us_s.ctx, us_bal, std::nullopt, true, true);
        CHECK(us_ok["ok"].get<bool>());
        CHECK(us_s.ctx->pools().broker_cash_usd == money("20998.50"));
    }
}

TEST_CASE("CRO-P1-01..06: TW T=0 SELL credit watch, monthly-rebate netting, T-1 baseline, TOCTOU recheck, OrderGateway post_snap, and deficit ack") {
    // 1) CRO-P1-01: TW T=0 net SELL receivable (+50,000) early bank credit & next-day lingering positive row NEVER mint cash!
    {
        m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-14", 0, 5), false);
        tw.settings.strict_live_balance_check = true;
        tw.settings.auto_sync_broker_cash = true;
        tw.mock->live_balance_check = true;
        tw.ctx->set_recovery_complete(true);
        // Thu 2026-12-10 SELL 50,000 net -> settles Mon 2026-12-14; local already credited 50k -> 100k.
        add_fill(tw, "ord-sell-dec10", core::Action::Sell, "0050", 500, "100.00", "100.00", "50000.00", "0.00",
                 "2026-12-10", "2026-12-10T01:05:00Z");
        tw.set_cash(money("100000.00"));
        const auto rows_sell = broker::FeedJson::array(
            {broker::FeedJson{{"date", "2026/12/14"}, {"amount", 50000}, {"T", 0}}});

        // 00:05 CST: bank still 50,000 (not yet credited) -> watch recorded, t0_debit_unconfirmed=true blocks sync.
        auto b_pre = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 50000}}, rows_sell, tw.ctx->now_ms());
        REQUIRE(b_pre.has_value());
        tw.mock->balance = *b_pre;
        const auto rep_pre = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep_pre.status == "matched");
        CHECK(tw.ctx->pools().broker_cash_usd == money("100000.00"));
        CHECK_THROWS_AS((void)engine::sync_broker_balance_to_pools(*tw.ctx), engine::EngineError);

        // 01:39 CST: bank credits +50,000 early (50,000 -> 100,000) while settlements() still lists +50,000!
        // MUST confirm credit & exclude +50,000 so cash stays 100,000 (NEVER minted to 150,000!).
        tw.clock.set_utc_ms(tpe("2026-12-14", 1, 39));
        auto b_cred = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 100000}}, rows_sell, tw.ctx->now_ms());
        REQUIRE(b_cred.has_value());
        tw.mock->balance = *b_cred;
        engine::invalidate_live_balance_cache(*tw.ctx);
        const auto rep_cred = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep_cred.status == "matched");
        CHECK(tw.ctx->pools().broker_cash_usd == money("100000.00"));
        const auto sync_ok = engine::sync_broker_balance_to_pools(*tw.ctx);
        CHECK(sync_ok["ok"].get<bool>());
        CHECK(tw.ctx->pools().broker_cash_usd == money("100000.00"));

        // Next day 2026-12-15 00:10 CST: lingering positive row {2026/12/14, +50000, T:-1} MUST be excluded!
        tw.clock.set_utc_ms(tpe("2026-12-15", 0, 10));
        auto b_next = broker::parse_tw_balance(
            broker::FeedJson{{"acc_balance", 100000}},
            broker::FeedJson::array({broker::FeedJson{{"date", "2026/12/14"}, {"amount", 50000}, {"T", -1}}}),
            tw.ctx->now_ms());
        REQUIRE(b_next.has_value());
        tw.mock->balance = *b_next;
        engine::invalidate_live_balance_cache(*tw.ctx);
        const auto rep_next = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep_next.status == "matched");
        CHECK(tw.ctx->pools().broker_cash_usd == money("100000.00"));
    }

    // 2) CRO-P1-02: Same-day BUY + SELL netting with monthly-rebate discount (0.28) confirms 01:39 debit & absorbs fee diff!
    {
        m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-14", 0, 5), false);
        tw.settings.strict_live_balance_check = true;
        tw.settings.auto_sync_broker_cash = false;
        tw.settings.tw_fee_discount = ratio("0.28");
        tw.mock->live_balance_check = true;
        tw.ctx->set_recovery_complete(true);
        // Thu 2026-12-10: BUY 100,000 (rec fee 39, stat 142) + SELL 50,000 (rec fee 19, stat 71, tax 150)
        // Netted broker T+2 settlement = -(100,142) + (50,000 - 71 - 150) = -50,363; fee diff = 155.
        add_fill(tw, "ord-net-b", core::Action::Buy, "0050", 1000, "100.00", "100.00", "100000.00", "39.00",
                 "2026-12-10", "2026-12-10T01:05:00Z");
        add_fill(tw, "ord-net-s", core::Action::Sell, "0050", 500, "100.00", "100.00", "50000.00", "169.00",
                 "2026-12-10", "2026-12-10T01:10:00Z");
        // Local cash reflects discounted fees (100,000 - 100,039 + 49,831 = 49,792), while bank before debit is 100,000!
        tw.set_cash(money("49792.00"));
        const auto rows_net = broker::FeedJson::array(
            {broker::FeedJson{{"date", "2026/12/14"}, {"amount", -50363}, {"T", 0}}});

        auto b_pre = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 100000}}, rows_net, tw.ctx->now_ms());
        REQUIRE(b_pre.has_value());
        tw.mock->balance = *b_pre;
        (void)engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        const auto w0 = tw.ctx->db().get_kv("tw_t0_settlement_watch");
        REQUIRE(w0.has_value());
        CHECK_FALSE(Json::parse(*w0)["pre_10_had_deficit"].get<bool>());  // fee diff 155 within surplus_tol!

        // 01:39 CST: bank debits exact -50,363 (100,000 -> 49,637) -> immediately confirmed (no all-day lock)!
        tw.clock.set_utc_ms(tpe("2026-12-14", 1, 39));
        auto b_post = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 49637}}, rows_net, tw.ctx->now_ms());
        REQUIRE(b_post.has_value());
        tw.mock->balance = *b_post;
        engine::invalidate_live_balance_cache(*tw.ctx);
        const auto p_post = engine::tw_combined_payable(*tw.ctx, *b_post, b_post->pending_payable);
        CHECK_FALSE(p_post.t0_debit_unconfirmed);
        CHECK(p_post.adjusted_broker_payable == Money{});
        // Netted fee-rebate auto-alignment (cash_sync.cpp) also absorbs the 155 statutory-vs-discounted gap!
        const auto rep_abs = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep_abs.status == "synced");
        CHECK(tw.ctx->pools().broker_cash_usd == money("49637.00"));
    }

    // 3) CRO-P1-03: T-1 baseline survives full 00:00-08:30 overnight outage; post-10:00 message never lies about "before 10:00"!
    {
        m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-11", 18, 0), false);
        tw.settings.strict_live_balance_check = true;
        tw.mock->live_balance_check = true;
        add_fill(tw, "ord-t1-base", core::Action::Buy, "0050", 280, "92.60", "92.60", "25928.00", "7.00",
                 "2026-12-10", "2026-12-10T01:02:01Z");
        tw.set_cash(money("56596.00"));
        const auto rows_mon = broker::FeedJson::array(
            {broker::FeedJson{{"date", "2026/12/14"}, {"amount", -25964}, {"T", 1}}});
        auto b_fri = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 82560}}, rows_mon, tw.ctx->now_ms());
        REQUIRE(b_fri.has_value());
        tw.mock->balance = *b_fri;
        (void)engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        REQUIRE(tw.ctx->db().get_kv("tw_t1_next_settlement_watch").has_value());

        // Skip ALL of 00:00-08:30 CST on Mon 2026-12-14 -> first poll at 08:30 sees bank already debited to 56,596!
        tw.clock.set_utc_ms(tpe("2026-12-14", 8, 30));
        auto b_mon = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 56596}}, rows_mon, tw.ctx->now_ms());
        REQUIRE(b_mon.has_value());
        tw.mock->balance = *b_mon;
        engine::invalidate_live_balance_cache(*tw.ctx);
        const auto p_mon = engine::tw_combined_payable(*tw.ctx, *b_mon, b_mon->pending_payable);
        CHECK_FALSE(p_mon.t0_debit_unconfirmed);
        CHECK(p_mon.adjusted_broker_payable == Money{});

        // Verify post-10:00 wording does NOT claim "上午 10:00 前自動確認"
        tw.clock.set_utc_ms(tpe("2026-12-14", 10, 30));
        const std::string msg_post10 = engine::tw_t0_unconfirmed_message(*tw.ctx, false);
        CHECK(msg_post10.find("確認今日交割已完成並同步") != std::string::npos);
        CHECK(msg_post10.find("上午 10:00 前自動確認") == std::string::npos);
    }

    // 4) CRO-P1-04: build_cash_report auto-sync MUST abort overwrite if TW resting order fills during get_account_balance()!
    {
        m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-14", 9, 20), false);
        tw.settings.strict_live_balance_check = true;
        tw.settings.auto_sync_broker_cash = true;
        tw.mock->live_balance_check = true;
        tw.ctx->set_recovery_complete(true);
        tw.set_cash(money("50000.00"));
        storage::OrderRecord o;
        o.id = "ord-race-tw";
        o.broker_order_id = "b-race";
        o.broker_type = BrokerType::ShioajiTwLive;
        o.symbol = "0050";
        o.action = core::Action::Buy;
        o.order_type = storage::OrderKind::Lmt;
        o.tif = storage::TifType::Rod;
        o.quantity = Shares::of(10);
        o.limit_price = px("90.00");
        o.notional_usd = money("900.00");
        o.fee_usd = money("1.00");
        o.status = core::OrderStatus::Submitted;
        o.created_at = tw.ctx->now_iso();
        o.updated_at = tw.ctx->now_iso();
        tw.ctx->db().save_order(o);
        tw.mock->set_status("b-race", broker::TradeStatus::Submitted, 10, 0, std::nullopt, "0050", core::Action::Buy);
        tw.mock->all_trades = {tw.mock->statuses["b-race"]};

        // Broker balance differs by +500 (small auto-sync jump), but during get_account_balance() the order fills!
        auto bal = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 50500}}, broker::FeedJson::array(),
                                            tw.ctx->now_ms());
        REQUIRE(bal.has_value());
        tw.mock->balance = *bal;
        tw.mock->on_balance_call = [&] {
            tw.mock->set_status("b-race", broker::TradeStatus::Filled, 10, 10, px("90.00"), "0050", core::Action::Buy);
            tw.mock->all_trades = {tw.mock->statuses["b-race"]};
        };
        const auto rep = engine::build_cash_report(*tw.ctx, tw.settings, 1, 0);
        CHECK_FALSE(rep.json.value("auto_synced", false));
        // Cash reflects ONLY the fill deduction (50,000 - 901 = 49,099), NEVER overwritten to 50,500!
        CHECK(tw.ctx->pools().broker_cash_usd < money("50000.00"));
    }

    // 5) CRO-P1-05 & CRO-P1-06: Real OrderGateway TW resting order (writing post_snap) allows BOTH sync AND acknowledge_cash_deficit!
    {
        m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-14", 9, 25), false);
        tw.settings.strict_live_balance_check = true;
        tw.mock->live_balance_check = true;
        tw.ctx->set_recovery_complete(true);
        tw.set_cash(money("50000.00"));
        tw.mock->quotes["0050"] = px("90.00");
        tw.mock->limits = {px("81.00"), px("99.00")};
        auto b0 = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 50000}}, broker::FeedJson::array(),
                                           tw.ctx->now_ms());
        REQUIRE(b0.has_value());
        tw.mock->balance = *b0;

        tw.mock->results.push_back(m4a::result(broker::OrderOutcome::Submitted, "b-gw-1"));

        engine::SubmitIntent intent;
        intent.draft.symbol = "0050";
        intent.draft.action = core::Action::Buy;
        intent.draft.quantity = Shares::of(36);
        intent.draft.order_type = storage::OrderKind::Lmt;
        intent.draft.tif = storage::TifType::Rod;
        intent.draft.limit_price = px("85.50");
        intent.origin = engine::OrderOrigin::Spot;
        intent.user_action = true;
        const auto sub = tw.gw->submit(intent);
        REQUIRE(sub.kind == engine::SubmitKind::Submitted);
        CHECK(tw.ctx->balance().post_snap.empty());  // CRO-P2-01: TW T+2 never writes US prefunded post_snap earmarks!

        tw.mock->set_status("b-gw-1", broker::TradeStatus::Submitted, 36, 0, std::nullopt, "0050", core::Action::Buy);
        tw.mock->all_trades = {tw.mock->statuses["b-gw-1"]};

        // CRO-P1-05: Deposit +30,000 (50,000 -> 80,000) and sync IMMEDIATELY (< 1s after OrderGateway submit)!
        auto b_dep = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 80000}}, broker::FeedJson::array(),
                                              tw.ctx->now_ms());
        REQUIRE(b_dep.has_value());
        tw.mock->balance = *b_dep;
        const auto s_res = engine::sync_broker_balance_to_pools(*tw.ctx);
        CHECK(s_res["ok"].get<bool>());
        CHECK(tw.ctx->pools().broker_cash_usd == money("80000.00"));

        // CRO-P1-06: Withdraw -5,000 externally (80,000 -> 75,000) while TW ROD order is still open -> acknowledge_cash_deficit succeeds!
        auto b_wd = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 75000}}, broker::FeedJson::array(),
                                             tw.ctx->now_ms());
        REQUIRE(b_wd.has_value());
        tw.mock->balance = *b_wd;
        const auto ack = engine::acknowledge_cash_deficit(*tw.ctx, "轉出生活費", false, "idem-cro-p1-06");
        CHECK(ack["ok"].get<bool>());
        CHECK(tw.ctx->pools().broker_cash_usd == money("75000.00"));
    }

    // 6) CRO-R1-01: TW monthly-rebate (0.28) SELL NT$50,000 confirms 01:39 statutory bank credit (+49,879) &
    //    post-10:00 unconfirmed SELL with external withdrawal NEVER optimistically adds +S to mask real deficit!
    {
        m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-14", 0, 5), false);
        tw.settings.strict_live_balance_check = true;
        tw.settings.tw_fee_discount = ratio("0.28");
        tw.mock->live_balance_check = true;
        tw.ctx->set_recovery_complete(true);
        // Thu SELL 500x100 = 50,000; tax=50, discounted comm=19 -> rec_fee=69 (local net=49,931), statutory=+49,879 (diff 52 > 5).
        add_fill(tw, "ord-r1-sell", core::Action::Sell, "0050", 500, "100.00", "100.00", "50000.00", "69.00",
                 "2026-12-10", "2026-12-10T01:10:00Z");
        tw.set_cash(money("99879.00"));  // After Fri fee-rebate alignment (50,000 + 49,879)
        const auto rows_r1 = broker::FeedJson::array(
            {broker::FeedJson{{"date", "2026/12/14"}, {"amount", 49879}, {"T", 0}}});

        auto b_pre = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 50000}}, rows_r1, tw.ctx->now_ms());
        REQUIRE(b_pre.has_value());
        tw.mock->balance = *b_pre;
        (void)engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        const auto w0 = tw.ctx->db().get_kv("tw_t0_settlement_watch");
        REQUIRE(w0.has_value());
        CHECK(Json::parse(*w0)["t0_pay_raw"].get<std::int64_t>() == money("49879.00").raw());

        // 01:39 CST: bank credits exact +49,879 (50,000 -> 99,879) while Shioaji still keeps T=0 row -> confirms at once!
        tw.clock.set_utc_ms(tpe("2026-12-14", 1, 39));
        auto b_post = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 99879}}, rows_r1, tw.ctx->now_ms());
        REQUIRE(b_post.has_value());
        tw.mock->balance = *b_post;
        engine::invalidate_live_balance_cache(*tw.ctx);
        const auto p_post = engine::tw_combined_payable(*tw.ctx, *b_post, b_post->pending_payable);
        CHECK_FALSE(p_post.t0_debit_unconfirmed);
        CHECK(p_post.adjusted_broker_receivable == Money{});
        const auto rep = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep.status == "matched");
        CHECK(rep.json["effective_broker_cash_usd"].get<double>() == doctest::Approx(99879.0));

        // Post-10:00 unconfirmed SELL + external -10,000 withdrawal (no prior confirm) must expose real -10,000 deficit!
        tw.ctx->db().delete_kv("tw_t0_settlement_watch");
        tw.ctx->db().delete_kv("tw_t0_confirmed_dates");
        tw.clock.set_utc_ms(tpe("2026-12-14", 10, 5));
        auto b_wd = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 89879}}, rows_r1, tw.ctx->now_ms());
        REQUIRE(b_wd.has_value());
        tw.mock->balance = *b_wd;
        engine::invalidate_live_balance_cache(*tw.ctx);
        const auto rep_wd = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep_wd.status == "mismatch");
        CHECK(rep_wd.diff == money("-10000.00"));
        CHECK(engine::evaluate_buy_cash_gate(*tw.ctx, money("1000.00"), {}).block_code == engine::BlockCode::CashMismatch);
    }
}

}  // namespace
