// Regression suite closing Chief Auditor D01-P1-01, D01-P1-02, D01-P2-01, CRO-P3-01, and CRO-P3-02.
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

}  // namespace
