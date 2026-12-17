// Wave R9 Financial Engine, Attribution, Reversal, T+1 Cap & Disposition regression suite (Round 7 + AG R7):
//   R7-06 + AG-P3-2 (same symbol/action/qty multi-candidate cancel blocked; .TWO suffix normalized)
//   R7-07 + R7-26 + AG-P2-2 (undated recycled broker_order_id quarantined as ambiguous; throttled deals_gross_pending preserved)
//   R7-08 (1-row avg-only fill -> intermediate sell -> multi-price deals + new delta replays prior sold basis accurately)
//   R7-09 (ClassicGrid initial buy on upper level lv1 isolated from lower level lv0 sell: zero cross-level bleed)
//   R7-10 + AG-P1-1 (ETF bot old-cycle pure price correction preserves Cycle 1 & replays Cycle 1 sell P&L + skim)
//   R7-11 + R7-32 (transfer checks DESTINATION pending price finalization; delete_bot blocks BEFORE cancelling live orders)
//   R7-12 (tw_yd_map preserves confirmed 1,000 sell cap across failed force refresh & subsequent non-force query)
//   R7-27 + AG-P2-3 (disposition reconcile uses ONE list_reserve_details snapshot & plain Traditional Chinese UX)
//   R7-02 + R7-33 (complete reverse_manual_fill restores exact pre_order_fills, 0.00 net ledger cashflows, 0.00 net manual
//     realized P&L on Buy correction, AND rolled-back resolve_review_order emits ZERO notifications)
#include "m4b_support.hpp"

#include "engine/bot_lifecycle.hpp"
#include "engine/classic_grid_exec.hpp"
#include "engine/disposition.hpp"
#include "engine/etf/fills_etf.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/pools.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/review_resolution.hpp"
#include "engine/t1_lock.hpp"
#include "engine/tentative_price.hpp"

#include <atomic>
#include <string>
#include <vector>

using namespace gt;
using namespace gt::broker;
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
                            Action a, std::int64_t qty, const char* lmt, OrderStatus st = OrderStatus::Submitted,
                            storage::LegType lt = storage::LegType::Spot, std::optional<std::string> bot_id = std::nullopt,
                            std::int64_t leg_idx = -1, std::int64_t cyc = 1) {
    storage::OrderRecord o;
    o.id = id;
    o.broker_order_id = bid;
    o.broker_type = e.ctx->account();
    o.bot_id = std::move(bot_id);
    o.leg_type = lt;
    o.leg_index = leg_idx;
    o.cycle_count = cyc;
    o.symbol = sym;
    o.action = a;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = core::market_of(o.broker_type) == core::Market::TW ? storage::TifType::Rod : storage::TifType::Day;
    o.quantity = Shares::of(qty);
    o.limit_price = px(lmt);
    o.status = st;
    o.submitted_et_date = e.ctx->session().et_date_str;
    o.effective_et_date = e.ctx->session().et_date_str;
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

void zero_us_fees(m4a::Env& e) {
    e.settings.fee_rate_pct = Ratio{};
    e.settings.overflow_fee_rate_pct = Ratio{};
    e.settings.overflow_min_fee_usd = Money{};
    e.settings.taf_fee_per_share_usd = Ratio{};
    e.settings.taf_max_fee_usd = Money{};
    e.settings.sec_fee_rate_per_million = Ratio{};
}

BrokerTradeStatus mk_fill(const std::string& bid, const std::string& sym, Action a, std::int64_t oq, std::int64_t fq,
                          const char* avg_px, TradeStatus st = TradeStatus::Filled, bool tentative = false) {
    BrokerTradeStatus u;
    u.broker_order_id = bid;
    u.symbol = sym;
    u.action = a;
    u.order_datetime_ms = ny("2026-12-15", 10, 0);
    u.has_action = true;
    u.order_qty = Shares::of(oq);
    u.filled_qty = Shares::of(fq);
    u.status = st;
    if (avg_px != nullptr) u.avg_fill_price = px(avg_px);
    if (avg_px && !tentative) u.exact_avg_fill_price = m4a::ratio(avg_px);
    u.price_is_tentative = tentative;
    return u;
}

storage::EtfConstituent mk_ec(const char* sym, const char* w, std::int64_t sh, const char* avg, const char* cost) {
    storage::EtfConstituent c;
    c.symbol = sym;
    c.target_weight_pct = ratio(w);
    c.shares = Shares::of(sh);
    c.avg_cost = px(avg);
    c.total_cost_basis = money(cost);
    return c;
}

}  // namespace

TEST_SUITE("native.shioaji.r7.wave9.engine") {

TEST_CASE("W9-E1: R7-06 multi-candidate cancel blocked + R7-07 undated recycled broker_order_id + R7-26 throttled pending") {
    // R7-06: two open orders sharing recycled broker_order_id with SAME symbol/action/qty -> cancel MUST send 0 RPCs!
    {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 0), false);
        (void)mk_ord(e, "ord-dup-1", "REC-01", "2330", Action::Buy, 1000, "100.00", OrderStatus::Submitted);
        (void)mk_ord(e, "ord-dup-2", "REC-01", "2330", Action::Buy, 1000, "100.00", OrderStatus::Submitted);
        e.mock->set_status("REC-01", TradeStatus::Submitted, 1000, 0, std::nullopt, "2330.TWO", Action::Buy);
        const std::int64_t before = e.mock->cancel_calls;
        const auto cr = engine::request_cancel_order(*e.ctx, "ord-dup-1", "test cancel");
        CHECK_FALSE(cr.confirmed);
        CHECK(e.mock->cancel_calls == before);
    }

    // R7-07: yesterday terminal Filled + today active Submitted share broker_order_id; undated report -> AMBIGUOUS (no fill!)
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
        seed_cash(e, "50000.00");
        auto yest = mk_ord(e, "ord-yest", "REC-DAY", "NVDA", Action::Buy, 10, "100.00", OrderStatus::Filled);
        yest.filled_quantity = Shares::of(10);
        yest.submitted_et_date = "2026-12-14";
        yest.effective_et_date = "2026-12-14";
        e.ledger->save_order(yest);

        (void)mk_ord(e, "ord-today", "REC-DAY", "NVDA", Action::Buy, 10, "100.00", OrderStatus::Submitted);

        BrokerTradeStatus undated = mk_fill("REC-DAY", "NVDA", Action::Buy, 10, 10, "100.00", TradeStatus::Filled, false);
        undated.order_datetime_ms.reset();  // explicitly undated!
        (void)engine::process_single_order_update(*e.ctx, undated);

        const auto today_after = *e.ledger->get_order_by_id("ord-today");
        CHECK(today_after.status == OrderStatus::NeedsReview);
        CHECK(today_after.filled_quantity == Shares::of(0));
    }

    // R7-26 + AG-P2-2: >= 36h prior-day non-tentative deals_gross_pending NOT expired when skipped by 10-min throttle!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
        auto old_ord = mk_ord(e, "ord-old-p", "OLD-PEND-1", "AAPL", Action::Buy, 10, "100.00", OrderStatus::Filled);
        old_ord.filled_quantity = Shares::of(10);
        old_ord.tentative_fill_price = false;
        old_ord.fill_price = px("100");
        old_ord.notional_usd = old_ord.cum_filled_value_usd = money("1000");
        REQUIRE(e.ledger->record_order_fill({"", old_ord.id, old_ord.broker_order_id, old_ord.symbol, "BUY",
            old_ord.quantity, old_ord.quantity, *old_ord.fill_price, old_ord.notional_usd, {}, old_ord.created_at}));
        old_ord.submitted_et_date = "2026-12-13";
        old_ord.effective_et_date = "2026-12-13";
        e.ledger->save_order(old_ord);
        e.ledger->set_kv("deals_gross_pending:" + old_ord.id, "2026-12-13T10:00:00Z", e.ctx->now_iso());

        // Poll #1: broker still returns the order (without full deals) -> queried once, still present -> pending stays!
        BrokerTradeStatus present = mk_fill("OLD-PEND-1", "AAPL", Action::Buy, 10, 10, "100.00", TradeStatus::Filled, false);
        present.order_datetime_ms = ny("2026-12-13", 11, 0);
        e.mock->statuses["OLD-PEND-1"] = present;
        (void)engine::sync_broker_orders(*e.ctx, true, true);
        CHECK(e.ledger->get_kv("deals_gross_pending:" + old_ord.id).has_value());

        // Poll #2 (1 minute later -> within 10-min throttle!): broker clears it, but this order is NOT queried -> MUST STAY!
        e.clock.advance_ms(60'000);
        e.mock->statuses.clear();
        (void)engine::sync_broker_orders(*e.ctx, true, true);
        CHECK(e.ledger->get_kv("deals_gross_pending:" + old_ord.id).has_value());

        // Poll #3 (11 minutes later -> throttle elapsed, ACTUALLY queried & absent) -> cleanly expires!
        e.clock.advance_ms(11 * 60'000);
        (void)engine::sync_broker_orders(*e.ctx, true, true);
        CHECK_FALSE(e.ledger->get_kv("deals_gross_pending:" + old_ord.id).has_value());
    }
}

TEST_CASE("W9-E2: R7-08 1-row avg-only fill -> intermediate sell -> full deals + new delta replays prior sold basis") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "50000.00");
    zero_us_fees(e);

    (void)mk_ord(e, "ord-r708-b", "B-708", "NVDA", Action::Buy, 2000, "10.00", OrderStatus::Submitted);
    // Partial fill #1: 1000 @ $10.00 avg-only (no deals[] -> sets deals_gross_pending!)
    auto u1 = mk_fill("B-708", "NVDA", Action::Buy, 2000, 1000, "10.00", TradeStatus::PartiallyFilled, false);
    (void)engine::process_single_order_update(*e.ctx, u1);
    CHECK(e.ledger->get_kv("deals_gross_pending:ord-r708-b").has_value());

    // Intermediate sell of all 1000 shares @ $11.00 (US min fee $0.01 on buy + $0.01 on sell -> $999.98 realized)
    (void)mk_ord(e, "ord-r708-s", "S-708", "NVDA", Action::Sell, 1000, "11.00", OrderStatus::Submitted);
    auto us = mk_fill("S-708", "NVDA", Action::Sell, 1000, 1000, "11.00", TradeStatus::Filled, false);
    us.deals_qty = Shares::of(1000);
    us.exact_cum_gross = money("11000.00");
    (void)engine::process_single_order_update(*e.ctx, us);
    const Money pnl_before = e.ledger->total_manual_realized_pnl();
    CHECK(pnl_before == money("999.98"));

    // Partial fill #2 arrives WITH complete deals: [500@9.99, 500@10.00, 1000@10.00] -> first 1000 was actually $9,995!
    auto u2 = mk_fill("B-708", "NVDA", Action::Buy, 2000, 2000, "9.9975", TradeStatus::Filled, false);
    u2.deals_qty = Shares::of(2000);
    u2.exact_cum_gross = money("19995.00");
    u2.deals = {
        BrokerDeal{Shares::of(500), px("9.99"), ratio("9.99"), "1", 1001, 0},
        BrokerDeal{Shares::of(500), px("10.00"), ratio("10.00"), "2", 1002, 0},
        BrokerDeal{Shares::of(1000), px("10.00"), ratio("10.00"), "3", 1003, 0},
    };
    (void)engine::process_single_order_update(*e.ctx, u2);

    // Prior 1000 sold basis corrected $10,000->$9,995 and R20-07/R21-P2-01 shifts the $0.01 US flat minimum onto
    // larger chunk #2 ($10,000 > $9,995) -> realized P&L == $1,004.99 and remaining 1000 sh cost basis == $10,000.01!
    CHECK(e.ledger->total_manual_realized_pnl() == money("1004.99"));
    const auto pos = e.ledger->get_manual_position("NVDA");
    REQUIRE(pos.has_value());
    CHECK(pos->shares == Shares::of(1000));
    CHECK(pos->avg_cost == px("10.00"));
    CHECK(pos->total_cost_basis == money("10000.01"));
}

TEST_CASE("W9-E3: R7-09 ClassicGrid initial buy on upper level lv1 isolated from lower level lv0 sell (zero bleed)") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "100000.00");
    zero_us_fees(e);

    storage::BotConfig cg;
    cg.id = "bot-cg-r709";
    cg.name = "CG R709";
    cg.symbol = "NVDA";
    cg.broker_mode = BrokerType::ShioajiLive;
    cg.strategy_type = storage::StrategyType::ClassicGrid;
    cg.status = core::BotStatus::Monitoring;
    cg.budget_usd = money("10000");
    storage::ClassicGridConfig cfg;
    cfg.lower_price = px("8");
    cfg.upper_price = px("12");
    cfg.grid_count = 2;
    cfg.per_grid_shares = Shares::of(100);
    cfg.grid_prices = {px("8"), px("10"), px("12")};
    cfg.initial_buy_done = false;
    storage::ClassicGridLevel lv0, lv1;
    lv0.index = 0; lv0.buy_price = px("8"); lv0.sell_price = px("10");
    lv1.index = 1; lv1.buy_price = px("10"); lv1.sell_price = px("12");
    cfg.levels = {lv0, lv1};
    cg.classic_grid = cfg;
    e.ledger->save_bot(cg, e.ctx->now_iso());

    // 1. Initial buy 100 @ $10 tentative -> allocated to upper level lv1!
    (void)mk_ord(e, "ord-init", "INIT-1", "NVDA", Action::Buy, 100, "10.00", OrderStatus::Submitted,
                 storage::LegType::ManualBot, cg.id, -1, 1);
    (void)engine::process_single_order_update(*e.ctx, mk_fill("INIT-1", "NVDA", Action::Buy, 100, 100, "10.00", TradeStatus::Filled, true));
    REQUIRE(e.ledger->get_bot(cg.id)->classic_grid->levels[1].holding_shares == Shares::of(100));

    // 2. Lower level lv0 buys 100 @ $8 and sells 100 @ $10!
    (void)mk_ord(e, "ord-lv0-b", "LV0-B", "NVDA", Action::Buy, 100, "8.00", OrderStatus::Submitted,
                 storage::LegType::Tranche, cg.id, 0, 1);
    auto u0b = mk_fill("LV0-B", "NVDA", Action::Buy, 100, 100, "8.00");
    u0b.deals_qty = Shares::of(100); u0b.exact_cum_gross = money("800.00");
    (void)engine::process_single_order_update(*e.ctx, u0b);

    (void)mk_ord(e, "ord-lv0-s", "LV0-S", "NVDA", Action::Sell, 100, "10.00", OrderStatus::Submitted,
                 storage::LegType::TpTier, cg.id, 0, 1);
    auto u0s = mk_fill("LV0-S", "NVDA", Action::Sell, 100, 100, "10.00");
    u0s.deals_qty = Shares::of(100); u0s.exact_cum_gross = money("1000.00");
    (void)engine::process_single_order_update(*e.ctx, u0s);
    const Money grid_pnl_before = e.ledger->get_bot(cg.id)->classic_grid->realized_grid_profit_usd;

    // 3. Initial buy price corrects $10 -> $9: 100% belongs to lv1 (entry_price == 9.00), ZERO extra realized grid profit!
    auto ucorr = mk_fill("INIT-1", "NVDA", Action::Buy, 100, 100, "9.00", TradeStatus::Filled, false);
    ucorr.deals_qty = Shares::of(100);
    ucorr.exact_cum_gross = money("900.00");
    ucorr.deals = {BrokerDeal{Shares::of(100), px("9.00"), ratio("9.00"), "1", 1000, 0}};
    (void)engine::process_single_order_update(*e.ctx, ucorr);

    const auto after = *e.ledger->get_bot(cg.id);
    CHECK(after.classic_grid->levels[1].entry_price == px("9.00"));
    CHECK(after.classic_grid->realized_grid_profit_usd == grid_pnl_before);
}

TEST_CASE("W9-E4: R7-10 + AG-P1-1 ETF bot old-cycle pure buy price correction keeps Cycle 1 & replays P&L + 50% skim") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "50000.00");
    zero_us_fees(e);

    storage::BotConfig eb;
    eb.id = "bot-etf-r710";
    eb.name = "ETF R710";
    eb.symbol = "AI-ETF";
    eb.custom_etf_id = "etf-r710";
    eb.broker_mode = BrokerType::ShioajiLive;
    eb.status = core::BotStatus::Monitoring;
    eb.budget_usd = money("10000");
    eb.skim_ratio_pct = ratio("50");
    eb.auto_reset_cycle = true;
    eb.cycle_count = 1;
    eb.etf_constituents = {mk_ec("NVDA", "100", 0, "0", "0")};
    e.ledger->save_bot(eb, e.ctx->now_iso());

    // Cycle 1 buy: 1 @ $100 tentative
    (void)mk_ord(e, "ord-e-b1", "EB-1", "NVDA", Action::Buy, 1, "100.00", OrderStatus::Submitted,
                 storage::LegType::ManualBot, eb.id, -1, 1);
    (void)engine::process_single_order_update(*e.ctx, mk_fill("EB-1", "NVDA", Action::Buy, 1, 1, "100.00", TradeStatus::Filled, true));

    // Cycle 1 sell: 1 @ $120 -> clears position & auto-resets bot to Cycle 2!
    auto sb = mk_ord(e, "ord-e-s1", "ES-1", "NVDA", Action::Sell, 1, "120.00", OrderStatus::Submitted,
                     storage::LegType::ManualBot, eb.id, -1, 1);
    sb.etf_basket_id = "bsk-r710";
    e.ledger->save_order(sb);
    auto us = mk_fill("ES-1", "NVDA", Action::Sell, 1, 1, "120.00");
    us.deals_qty = Shares::of(1); us.exact_cum_gross = money("120.00");
    (void)engine::process_single_order_update(*e.ctx, us);
    REQUIRE(e.ledger->get_bot(eb.id)->cycle_count == 2);
    CHECK(e.ledger->get_order_by_id("ord-e-s1")->cycle_count == 1);

    // Cycle 1 buy price corrects $100 -> $90: order MUST remain Cycle 1, P&L +$10 ($29.98 net w/ $0.02 min fees), skim 50%!
    auto ucorr = mk_fill("EB-1", "NVDA", Action::Buy, 1, 1, "90.00", TradeStatus::Filled, false);
    ucorr.deals_qty = Shares::of(1);
    ucorr.exact_cum_gross = money("90.00");
    ucorr.deals = {BrokerDeal{Shares::of(1), px("90.00"), ratio("90.00"), "1", 1000, 0}};
    (void)engine::process_single_order_update(*e.ctx, ucorr);

    CHECK(e.ledger->get_order_by_id("ord-e-b1")->cycle_count == 1);
    CHECK(e.ledger->get_bot(eb.id)->cycle_count == 2);
    CHECK(e.ledger->get_bot(eb.id)->realized_profit_usd == money("29.98"));
    CHECK(e.ctx->pools().skimmed_cash_pool_usd == money("14.99"));
}

TEST_CASE("W9-E5: R7-11 dest transfer lock + R7-32 delete_bot pre-check + R7-12 tw_yd_map preserve + R7-27 single snapshot") {
    // R7-11 + R7-32: destination bot has tentative buy -> transfer_manual_shares_to_bot blocked; delete_bot blocks BEFORE cancelling!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
        seed_cash(e, "50000.00");
        zero_us_fees(e);
        storage::BotConfig b;
        b.id = "bot-r711";
        b.name = "R711";
        b.symbol = "NVDA";
        b.broker_mode = BrokerType::ShioajiLive;
        b.status = core::BotStatus::Monitoring;
        b.budget_usd = money("10000");
        e.ledger->save_bot(b, e.ctx->now_iso());

        (void)mk_ord(e, "ord-711-b", "B-711", "NVDA", Action::Buy, 50, "10.00", OrderStatus::Submitted,
                     storage::LegType::ManualBot, b.id, -1, 1);
        (void)engine::process_single_order_update(*e.ctx, mk_fill("B-711", "NVDA", Action::Buy, 50, 50, "10.00", TradeStatus::Filled, true));
        // Resting live sell order on the bot
        (void)mk_ord(e, "ord-711-live", "L-711", "NVDA", Action::Sell, 50, "12.00", OrderStatus::Submitted,
                     storage::LegType::TpTier, b.id, 0, 1);

        storage::ManualPosition mp;
        mp.symbol = "NVDA";
        mp.shares = Shares::of(50);
        mp.avg_cost = px("10.00");
        e.ledger->save_manual_position(mp, e.ctx->now_iso());

        // R7-11: source (manual) is clean, DESTINATION (bot) has tentative buy -> MUST reject transfer!
        CHECK_THROWS_AS((void)engine::transfer_manual_shares_to_bot(*e.ctx, b.id, Shares::of(50)), engine::EngineError);

        // R7-32: delete_bot MUST fail BEFORE sending ANY broker cancel for ord-711-live!
        const std::int64_t cancels_before = e.mock->cancel_calls;
        CHECK_THROWS_AS((void)engine::delete_bot(*e.ctx, b.id, false), engine::EngineError);
        CHECK(e.mock->cancel_calls == cancels_before);
    }

    // R7-12: tw_yd_map preserves confirmed 1,000 sell cap across failed force refresh AND subsequent non-force query!
    {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 0), false);
        BrokerPosition bp;
        bp.symbol = "2330";
        bp.quantity = Shares::of(2000);
        bp.yd_quantity = Shares::of(1000);
        bp.avg_price = px("100");
        e.mock->positions = std::vector<BrokerPosition>{bp};

        const auto r1 = engine::broker_sell_cap_status(*e.ctx, "2330", false);
        CHECK(r1.status == engine::BrokerSellCapResult::Status::Confirmed);
        CHECK(r1.cap == Shares::of(1000));

        // Broker positions RPC fails on force refresh -> MUST NOT erase cached 1,000 cap!
        e.mock->positions = std::nullopt;
        (void)engine::broker_sell_cap_status(*e.ctx, "2330", true);
        const auto r3 = engine::broker_sell_cap_status(*e.ctx, "2330", false);
        CHECK(r3.status == engine::BrokerSellCapResult::Status::Confirmed);
        CHECK(r3.cap == Shares::of(1000));
    }

    // R7-27 + AG-P2-3: reconcile_disposition_pending_reserve fetches list_reserve_details ONCE & avoids developer jargon!
    {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 0), false);
        const engine::Json pend_kv = {
            {"date", "2026-12-15"},
            {"reserved", engine::Json::object()},
            {"pending", {{"2330", {{"delta", 1000}, {"baseline", 0}, {"phase", "unknown_outcome"},
                                   {"boot_id", "b1"}, {"dispatched_ms", 1000},
                                   {"prior_rejected_count", 0}, {"prior_accepted_count", 0}}}}},
        };
        e.ledger->set_kv(engine::kDispReservedKv, pend_kv.dump(), e.ctx->now_iso());
        ReserveStockDetailItem ok_row;
        ok_row.symbol = "2330";
        ok_row.shares = Shares::of(1000);
        ok_row.status = true;
        ok_row.ts_utc_ms = 2000;
        ReserveStockDetailItem rej_row;
        rej_row.symbol = "2330";
        rej_row.shares = Shares::of(1000);
        rej_row.status = false;
        rej_row.ts_utc_ms = 2000;
        e.mock->reserve_details = std::vector<ReserveStockDetailItem>{ok_row, rej_row};
        e.mock->reserved_stocks = std::map<std::string, Shares>{};
        e.mock->list_reserve_details_calls = 0;

        // Post-dispatch accept MUST override reject in the SAME single snapshot (never auto-cleared)!
        const auto res = engine::reconcile_disposition_pending_reserve(*e.ctx, "2330", false);
        CHECK(e.mock->list_reserve_details_calls == 1);
        CHECK_FALSE(res.resolved);
        CHECK(res.status == "still_pending");
        CHECK(res.message.find("confirm_not_reserved") == std::string::npos);
    }
}

TEST_CASE("W9-E6: R7-02 complete reverse_manual_fill (0.00 net ledger & manual PnL, exact chunks) + R7-33 zero rolled-back notify") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "50000.00");
    zero_us_fees(e);

    // 1. Manual Spot buy with 2 distinct price chunks (1 @ $95, 1 @ $105) + tentative flag + sibling sell 1 @ $120!
    (void)mk_ord(e, "ord-m-b", "MB-1", "AAPL", Action::Buy, 3, "105.00", OrderStatus::Submitted);
    auto u1 = mk_fill("MB-1", "AAPL", Action::Buy, 3, 1, "95.00", TradeStatus::PartiallyFilled, false);
    u1.deals_qty = Shares::of(1);
    u1.exact_cum_gross = money("95.00");
    (void)engine::process_single_order_update(*e.ctx, u1);
    (void)engine::process_single_order_update(*e.ctx, mk_fill("MB-1", "AAPL", Action::Buy, 3, 2, "100.00", TradeStatus::PartiallyFilled, true));
    const auto fills_before = e.ledger->list_order_fills("ord-m-b");
    REQUIRE(fills_before.size() == 2);
    CHECK(fills_before[0].fill_price == px("95.00"));
    CHECK(fills_before[1].fill_price == px("105.00"));

    (void)mk_ord(e, "ord-m-s", "MS-1", "AAPL", Action::Sell, 1, "120.00", OrderStatus::Submitted);
    auto ums = mk_fill("MS-1", "AAPL", Action::Sell, 1, 1, "120.00");
    ums.deals_qty = Shares::of(1); ums.exact_cum_gross = money("120.00");
    (void)engine::process_single_order_update(*e.ctx, ums);

    const Money pnl_before = e.ledger->total_manual_realized_pnl();
    const auto sum_ledger_pnl = [&]() {
        Money s;
        for (const auto& cf : e.ledger->list_ledger(500)) s += cf.realized_profit_usd;
        return s;
    };
    const Money cf_pnl_before = sum_ledger_pnl();

    auto mb = *e.ledger->get_order_by_id("ord-m-b");
    mb.status = OrderStatus::NeedsReview;
    e.ledger->save_order(mb);
    e.clock.advance_ms(5'000);

    // Resolve review order (MarkFilled 3 @ $90 -> triggers buy price correction on chunks 1+2 + delta 1!)
    engine::ReviewRequest rreq;
    rreq.order_id = "ord-m-b";
    rreq.action = engine::ReviewAction::MarkFilled;
    rreq.fill_price = px("90.00");
    rreq.filled_quantity = Shares::of(3);
    rreq.fee = money("0.01");
    rreq.note = "r702 test";
    rreq.idempotency_key = "rev-r702-1";
    REQUIRE(engine::resolve_review_order(*e.ctx, rreq).value("ok", false));
    CHECK(e.ledger->total_manual_realized_pnl() != pnl_before);

    // Reverse manual fill -> restores exact 2 chunks ($95 & $105), EXACT 0.00 delta on manual realized P&L AND ledger sum!
    REQUIRE(engine::reverse_manual_fill(*e.ctx, "ord-m-b", "undo r702", engine::review_revision(*e.ctx->db().get_order_by_id("ord-m-b"))).value("ok", false));
    CHECK(e.ledger->total_manual_realized_pnl() == pnl_before);
    CHECK(sum_ledger_pnl() == cf_pnl_before);
    const auto fills_after = e.ledger->list_order_fills("ord-m-b");
    REQUIRE(fills_after.size() == 2);
    CHECK(fills_after[0].fill_price == px("95.00"));
    CHECK(fills_after[1].fill_price == px("105.00"));

    // 2. R7-33: rolled-back resolve_review_order (ambiguous broker_order_id -> 0 delta throws) emits ZERO events!
    (void)mk_ord(e, "ord-rb-1", "AMB-RB", "MSFT", Action::Buy, 10, "100.00", OrderStatus::NeedsReview);
    (void)mk_ord(e, "ord-rb-2", "AMB-RB", "MSFT", Action::Buy, 10, "100.00", OrderStatus::Submitted);
    e.events.clear();
    e.notified.clear();
    engine::ReviewRequest rb_req;
    rb_req.order_id = "ord-rb-1";
    rb_req.action = engine::ReviewAction::MarkFilled;
    rb_req.fill_price = px("100.00");
    rb_req.filled_quantity = Shares::of(10);
    rb_req.note = "rollback test";
    rb_req.idempotency_key = "rev-r733-1";
    CHECK_THROWS_AS((void)engine::resolve_review_order(*e.ctx, rb_req), engine::EngineError);
    CHECK(e.events.empty());
    CHECK(e.notified.empty());
}

}  // TEST_SUITE
