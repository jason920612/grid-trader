// Regression suite closing Chief Auditor D01-P1-01, D01-P1-02, D01-P2-01, CRO-P3-01, and CRO-P3-02.
#include "broker/shioaji_tw.hpp"
#include "core/log.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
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
        tw.mock->balance = make_tw_t1_stale(82560);
        const auto rep_pre = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep_pre.adjusted_diff.value_or(money("-99")) == Money{});
        const auto w_raw = tw.ctx->db().get_kv("tw_t0_settlement_watch");
        REQUIRE(w_raw.has_value());
        const Json w_json = Json::parse(*w_raw);
        CHECK(w_json["pre_10_bank_raw"].get<std::int64_t>() == 825600000);
        CHECK(w_json["t0_drop_tol_raw"].get<std::int64_t>() == 50000);
        CHECK_FALSE(w_json["pre_10_had_deficit"].get<bool>());

        // 2) 01:39 CST: SinoPac Bank debits 25,964 -> acc_balance drops 82,560 -> 56,596 while T=1 row stays!
        tw.clock.set_utc_ms(tpe("2026-12-14", 1, 39));
        tw.mock->balance = make_tw_t1_stale(56596);
        engine::invalidate_live_balance_cache(*tw.ctx);
        const auto rep_0139 = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep_0139.status == "matched");
        CHECK(rep_0139.adjusted_diff.value_or(money("-99")) == Money{});
        CHECK(rep_0139.json["effective_broker_cash_usd"].get<double>() == doctest::Approx(56596.0));
        CHECK(rep_0139.json["pending_payable_usd"].get<double>() == doctest::Approx(0.0));

        // 3) 09:05 CST live market open: 40,000 TWD buy MUST pass (not docked by already-debited 25,964!),
        //    while V-01 keeps t0_debit_unconfirmed=true before 10:00 CST so cash sync / ack remain blocked.
        tw.clock.set_utc_ms(tpe("2026-12-14", 9, 5));
        tw.mock->balance = make_tw_t1_stale(56596);
        const auto g_0905 = engine::evaluate_buy_cash_gate(*tw.ctx, money("40000"));
        CHECK(g_0905.allowed);
        CHECK(g_0905.effective_free == money("56596.00"));
        const auto p_0905 = engine::tw_combined_payable(*tw.ctx, *tw.mock->balance, money("25964"));
        CHECK(p_0905.t0_debit_unconfirmed);
        CHECK_THROWS_AS((void)engine::apply_verified_balance_sync(*tw.ctx, *tw.mock->balance, std::nullopt, false, true),
                        engine::EngineError);

        // 4) 10:05 CST: even if Shioaji STILL tags 2026/12/14 as T=1, parse_tw_balance skips past T=0,
        //    watch confirms debit_confirmed=true & records 2026-12-14 in tw_t0_confirmed_dates.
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
        CHECK(bal_d2->pending_payable == money("25964.00"));  // T:-1 passed parse_tw_balance, T:0 skipped!
        tw.mock->balance = *bal_d2;
        engine::invalidate_live_balance_cache(*tw.ctx);
        const auto rep_d2 = engine::build_cash_report(*tw.ctx, tw.settings, 0, 0);
        CHECK(rep_d2.status == "matched");
        CHECK(rep_d2.adjusted_diff.value_or(money("-99")) == Money{});
        const auto p_d2 = engine::tw_combined_payable(*tw.ctx, *tw.mock->balance, bal_d2->pending_payable);
        CHECK_FALSE(p_d2.t0_debit_unconfirmed);
        CHECK(engine::evaluate_buy_cash_gate(*tw.ctx, money("30000")).allowed);
    }

    // Part B: Negative safety test — an UNCONFIRMED past-dated settlement row (never debited/confirmed) fails CLOSED!
    // Also checks CRO-P3-01: effective_broker_total in CashMismatch message deducts unconfirmed T=0 payable!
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
        tw_fail.mock->balance = *bal;
        const auto gate = engine::evaluate_buy_cash_gate(*tw_fail.ctx, money("10000"));
        CHECK_FALSE(gate.allowed);
        CHECK(gate.block_code == engine::BlockCode::CashMismatch);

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
}

}  // namespace
