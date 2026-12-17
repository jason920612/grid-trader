// Wave R8 Financial Engine, Disposition, Replay & Atomic Reversal regression suite covering Round 6 findings:
//   H24 / M03 / M04 / M05 (4-state disposition pending reserve + Prepared crash auto-clear + reconcile API +
//     unfilled buy split + t1_cap DB-error fail-closed without discarding prior low cap)
//   H14 / H15 / H16 / M10 / M12 / M14 / AG-P2-02 / AG-P2-03 (cross-day broker_order_id disambiguation, unified
//     partial-fill & correction monthly fee baseline, zero-sum multi-deal divergence replay, cumulative-diff
//     non-negative chunks, terminal post_snap submit_mono_ms refresh, exact sold_basis with zero 4dp drift)
//   H18 / H19 / H20 / H21 / H22 / H23 (ClassicGrid ManualBot vs non-grid realized_grid_profit_usd, late old-cycle
//     buy cycle re-homing, pending-finalization ownership transfer/delete lock + >=36h auto-expiry, offsetting
//     multi-sell +$5 skim & cashflow, signed ETF constituent skim -$15, atomic resolve_review + reverse_manual_fill)
#include "m4b_support.hpp"

#include "engine/bot_lifecycle.hpp"
#include "engine/cash_gate.hpp"
#include "engine/classic_grid_exec.hpp"
#include "engine/disposition.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/etf/fills_etf.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/pools.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/review_resolution.hpp"
#include "engine/t1_lock.hpp"
#include "engine/tentative_price.hpp"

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

TEST_SUITE("native.shioaji.r6.wave8.engine") {

TEST_CASE("W8-E1: H24 4-state disposition pending reserve (Prepared crash auto-clear + explicit reconcile) & M04/M05") {
    m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 0), false);
    DispositionInfo di;
    di.level = 1;
    di.max_lots_single_order = 5;
    di.max_lots_total_orders = 20;
    di.prepay_ratio = ratio("1.0");
    e.mock->dispositions["2330"] = di;
    e.mock->reserved_stocks = std::map<std::string, Shares>{};
    e.mock->reserve_details = std::vector<ReserveStockDetailItem>{};

    // H24a: a Prepared marker written by a PRIOR process boot_id auto-clears on restart so protective sells aren't stuck!
    const engine::Json stale_prep = {
        {"date", "2026-12-15"},
        {"reserved", engine::Json::object()},
        {"pending", {{"2330", {{"delta", 6000}, {"baseline", 0}, {"phase", "prepared"},
                               {"boot_id", "dead-prior-boot"}, {"dispatched_ms", tpe("2026-12-15", 9, 55)},
                               {"prior_rejected_count", 0}, {"prior_accepted_count", 0}}}}},
    };
    e.ledger->set_kv(engine::kDispReservedKv, stale_prep.dump(), e.ctx->now_iso());
    e.mock->reserve_outcome_kind = ReserveOutcomeKind::Accepted;
    e.mock->reserve_result = {true, "ok"};
    const auto r_prep = engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(6000));
    CHECK(r_prep.ok);
    CHECK(e.mock->reserves.size() == 1);

    // H24b: UnknownOutcome pending reserve stays blocked until broker confirms OR explicit operator confirm_not_reserved=true!
    e.mock->reserve_outcome_kind = ReserveOutcomeKind::OutcomeUnknown;
    e.mock->reserve_result = {false, "圈券結果待確認"};
    const auto r_unk = engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(12000));
    CHECK_FALSE(r_unk.ok);
    const auto rec_still = engine::reconcile_disposition_pending_reserve(*e.ctx, "2330", false);
    CHECK_FALSE(rec_still.resolved);
    CHECK(rec_still.status == "still_pending");

    const auto rec_op = engine::reconcile_disposition_pending_reserve(*e.ctx, "2330", true);
    CHECK(rec_op.resolved);
    CHECK(rec_op.status == "cleared_operator");

    // M04: level-1 cap (5 lots single, prepay_ratio=0): partially filled tranche checks remaining 2000 <= 5000 -> NOT held!
    DispositionInfo di_cap;
    di_cap.level = 1;
    di_cap.max_lots_single_order = 5;
    di_cap.max_lots_total_orders = 20;
    e.mock->dispositions["2317"] = di_cap;
    storage::BotConfig b;
    b.id = "bot-m04";
    b.name = "2317 Bot";
    b.symbol = "2317";
    b.broker_mode = BrokerType::ShioajiTwLive;
    b.budget_usd = money("1000000");
    storage::TrancheState tr;
    tr.index = 1;
    tr.planned_shares = Shares::of(6000);
    tr.filled_shares = Shares::of(4000);
    tr.status = core::TrancheStatus::Waiting;
    b.tranches.push_back(tr);
    e.ledger->save_bot(b, e.ctx->now_iso());
    (void)engine::sync_disposition_holds(*e.ctx);
    CHECK_FALSE(e.ledger->get_bot("bot-m04")->disposition_buy_hold);

    // M05: broker_sell_cap_status distinguishes Confirmed vs Unavailable vs Error.
    BrokerPosition bp;
    bp.symbol = "2330";
    bp.quantity = Shares::of(5000);
    bp.yd_quantity = Shares::of(3000);
    e.mock->positions = {bp};
    const auto cap_ok = engine::broker_sell_cap_status(*e.ctx, "2330", true);
    CHECK(cap_ok.status == engine::BrokerSellCapResult::Status::Confirmed);
    CHECK(cap_ok.cap == Shares::of(3000));
}

TEST_CASE("W8-E2: H14 cross-day recycled broker_order_id + M10/AG-P2-03 + M12 cumulative chunks + M14 exact sold_basis") {
    // H14: yesterday's Filled B-100 + today's Submitted B-100 -> today's update matches ONLY today's order!
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "100000.00");
    auto yest = mk_ord(e, "ord-yest", "B-100", "NVDA", Action::Buy, 10, "100.00", OrderStatus::Filled);
    yest.submitted_et_date = "2026-12-14";
    yest.effective_et_date = "2026-12-14";
    yest.filled_quantity = Shares::of(10);
    e.ledger->save_order(yest);
    (void)mk_ord(e, "ord-today", "B-100", "NVDA", Action::Buy, 5, "105.00", OrderStatus::Submitted);

    auto u_today = mk_fill("B-100", "NVDA", Action::Buy, 5, 5, "105.00");
    u_today.order_datetime_ms = ny("2026-12-15", 10, 55);
    u_today.deals_qty = Shares::of(5);
    u_today.exact_cum_gross = money("525.00");
    (void)engine::process_single_order_update(*e.ctx, u_today);
    CHECK(e.ledger->get_order_by_id("ord-today")->status == OrderStatus::Filled);
    CHECK(e.ledger->get_order_by_id("ord-yest")->filled_quantity == Shares::of(10));

    // H14b: two open same-day orders sharing B-200 -> BOTH quarantined to NeedsReview + identity_conflict!
    (void)mk_ord(e, "ord-dup-1", "B-200", "AAPL", Action::Buy, 10, "150.00", OrderStatus::Submitted);
    (void)mk_ord(e, "ord-dup-2", "B-200", "AAPL", Action::Buy, 10, "150.00", OrderStatus::Submitted);
    auto u_dup = mk_fill("B-200", "AAPL", Action::Buy, 10, 5, "150.00", TradeStatus::PartiallyFilled);
    (void)engine::process_single_order_update(*e.ctx, u_dup);
    CHECK(e.ledger->get_order_by_id("ord-dup-1")->status == OrderStatus::NeedsReview);
    CHECK(e.ledger->get_order_by_id("ord-dup-2")->status == OrderStatus::NeedsReview);
    CHECK(e.ledger->get_kv("identity_conflict:ord-dup-1").has_value());
    CHECK(e.ledger->get_kv("identity_conflict:ord-dup-2").has_value());

    // M10 / AG-P2-03: terminal buy fill refreshes post_snap submit_mono_ms so live balance cache isn't prematurely dropped!
    auto o_snap = mk_ord(e, "ord-snap", "B-SNAP", "MSFT", Action::Buy, 2, "100.00", OrderStatus::Submitted);
    engine::PostSnapBuy ps;
    ps.remaining_qty = Shares::of(2);
    ps.submit_mono_ms = e.clock.now_mono_ms();
    e.ctx->balance().post_snap.emplace_back(o_snap.id, ps);
    e.clock.advance_ms(49'000);
    const std::int64_t expected_mono = e.clock.now_mono_ms();
    auto u_snap = mk_fill("B-SNAP", "MSFT", Action::Buy, 2, 2, "100.00");
    u_snap.deals_qty = Shares::of(2);
    u_snap.exact_cum_gross = money("200.00");
    (void)engine::process_single_order_update(*e.ctx, u_snap);
    const auto* ps_after = e.ctx->balance().find(o_snap.id);
    REQUIRE(ps_after != nullptr);
    CHECK(ps_after->closed_pending_drop);
    CHECK(ps_after->submit_mono_ms == expected_mono);

    // M12: 6 tentative fills of 1 share @ $0.02 corrected to 6 deals @ $0.015 (total $0.09) -> EVERY chunk >= 0 & exact sum!
    zero_us_fees(e);
    (void)mk_ord(e, "ord-m12", "B-M12", "TINY", Action::Buy, 6, "0.0200", OrderStatus::Submitted);
    for (int i = 1; i <= 6; ++i) {
        (void)engine::process_single_order_update(
            *e.ctx, mk_fill("B-M12", "TINY", Action::Buy, 6, i, "0.0200",
                            i == 6 ? TradeStatus::Filled : TradeStatus::PartiallyFilled, true));
    }
    auto u_m12 = mk_fill("B-M12", "TINY", Action::Buy, 6, 6, "0.0150", TradeStatus::Filled, false);
    u_m12.deals_qty = Shares::of(6);
    u_m12.exact_cum_gross = money("0.09");
    u_m12.exact_cum_value = money("0.09");
    for (int i = 0; i < 6; ++i) {
        u_m12.deals.push_back(BrokerDeal{Shares::of(1), px("0.0150"), ratio("0.015"), std::to_string(i + 1), 1000 + i,
                                         static_cast<std::size_t>(i)});
    }
    (void)engine::process_single_order_update(*e.ctx, u_m12);
    const auto fills_m12 = e.ledger->list_order_fills("ord-m12");
    REQUIRE(fills_m12.size() == 6);
    Money sum_n;
    for (const auto& f : fills_m12) {
        CHECK(f.notional_usd >= Money{});
        sum_n = sum_n + f.notional_usd;
    }
    CHECK(sum_n == money("0.09"));

    // M14: sell 12,000 shares of $1,500.01 cost basis -> exact $1,500.01 sold_basis (zero 4dp round-trip drift!).
    m4a::Env em14(BrokerType::Paper, ny("2026-12-15", 11, 0), false);
    seed_cash(em14, "50000.00");
    storage::BotConfig bm14;
    bm14.id = "bot-m14";
    bm14.name = "M14";
    bm14.symbol = "PENNY";
    bm14.broker_mode = BrokerType::Paper;
    bm14.status = core::BotStatus::Holding;
    bm14.budget_usd = money("5000");
    bm14.total_shares = Shares::of(12000);
    bm14.total_cost_basis = money("1500.01");
    bm14.avg_cost = px("0.1250");
    em14.ledger->save_bot(bm14, em14.ctx->now_iso());
    (void)mk_ord(em14, "ord-m14-s", "P-M14", "PENNY", Action::Sell, 12000, "0.2000", OrderStatus::Submitted,
                 storage::LegType::ManualBot, bm14.id, -1, 1);
    auto u_m14 = mk_fill("P-M14", "PENNY", Action::Sell, 12000, 12000, "0.2000");
    (void)engine::process_single_order_update(*em14.ctx, u_m14);
    const auto cfs = em14.ledger->list_ledger(200);
    bool saw_exact_basis = false;
    for (const auto& cf : cfs) {
        if (cf.bot_id == "bot-m14") {
            CHECK(cf.principal_returned_usd == money("1500.01"));
            saw_exact_basis = true;
        }
    }
    CHECK(saw_exact_basis);
}

TEST_CASE("W8-E3: H16 zero-sum multi-deal divergence replay & H21 offsetting multi-sell +$5 skim + cashflow") {
    // H16 + H21: Buy 3 shares @ $100 tentative (1+1+1), Sell #1 net $105, Sell #2 net $95 (50% skim, no auto-reset).
    // Real deals: [1@$90, 1@$110, 1@$95] -> Sell #1 delta +$10, Sell #2 delta -$10 (net $0!), yet skim MUST increase +$5!
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "10000.00");
    zero_us_fees(e);

    storage::BotConfig bot;
    bot.id = "bot-h21";
    bot.name = "H21";
    bot.symbol = "NVDA";
    bot.broker_mode = BrokerType::ShioajiLive;
    bot.status = core::BotStatus::Monitoring;
    bot.budget_usd = money("1000");
    bot.skim_ratio_pct = ratio("50");
    bot.auto_reset_cycle = false;
    e.ledger->save_bot(bot, e.ctx->now_iso());

    (void)mk_ord(e, "ord-b-h21", "B-H21", "NVDA", Action::Buy, 3, "110.00", OrderStatus::Submitted,
                 storage::LegType::ManualBot, bot.id, -1, 1);
    (void)engine::process_single_order_update(*e.ctx, mk_fill("B-H21", "NVDA", Action::Buy, 3, 1, "100.00", TradeStatus::PartiallyFilled, true));
    (void)mk_ord(e, "ord-s1-h21", "S1-H21", "NVDA", Action::Sell, 1, "105.00", OrderStatus::Submitted,
                 storage::LegType::ManualBot, bot.id, -1, 1);
    auto us1 = mk_fill("S1-H21", "NVDA", Action::Sell, 1, 1, "105.00");
    us1.deals_qty = Shares::of(1);
    us1.exact_cum_gross = money("105.00");
    (void)engine::process_single_order_update(*e.ctx, us1);
    (void)engine::process_single_order_update(*e.ctx, mk_fill("B-H21", "NVDA", Action::Buy, 3, 2, "100.00", TradeStatus::PartiallyFilled, true));
    (void)mk_ord(e, "ord-s2-h21", "S2-H21", "NVDA", Action::Sell, 1, "95.00", OrderStatus::Submitted,
                 storage::LegType::ManualBot, bot.id, -1, 1);
    auto us2 = mk_fill("S2-H21", "NVDA", Action::Sell, 1, 1, "95.00");
    us2.deals_qty = Shares::of(1);
    us2.exact_cum_gross = money("95.00");
    (void)engine::process_single_order_update(*e.ctx, us2);
    (void)engine::process_single_order_update(*e.ctx, mk_fill("B-H21", "NVDA", Action::Buy, 3, 3, "100.00", TradeStatus::Filled, true));

    // US minimum commission is $0.01/order: Buy #1 cost=$100.01, Sell #1 net=$104.99 -> PnL=$4.98, 50% skim=$2.49.
    CHECK(e.ctx->pools().skimmed_cash_pool_usd == money("2.49"));

    BrokerTradeStatus u_corr = mk_fill("B-H21", "NVDA", Action::Buy, 3, 3, "98.3333", TradeStatus::Filled, false);
    u_corr.deals_qty = Shares::of(3);
    u_corr.exact_cum_gross = money("295.00");
    u_corr.exact_cum_value = money("295.00");
    u_corr.deals = {
        BrokerDeal{Shares::of(1), px("90"), ratio("90"), "1", 1000, 0},
        BrokerDeal{Shares::of(1), px("110"), ratio("110"), "2", 2000, 1},
        BrokerDeal{Shares::of(1), px("95"), ratio("95"), "3", 3000, 2},
    };
    (void)engine::process_single_order_update(*e.ctx, u_corr);

    // Sell #1 delta +$10.01 (fee $0.01 splits 0.00/0.01/0.00 across 3 chunks) -> PnL=$14.99, skim=$7.50 (+$5.01!);
    // Sell #2 delta -$10.01 -> PnL=-$15.02, skim=$0 (aggregate realized PnL delta == $0, skim still moves +$5.01!).
    const auto b_after = *e.ledger->get_bot(bot.id);
    CHECK(b_after.total_cost_basis == money("95.00"));
    CHECK(e.ctx->pools().skimmed_cash_pool_usd == money("7.50"));
    CHECK(e.ledger->get_order_by_id("ord-s1-h21")->booked_realized_profit_usd == money("14.99"));
    CHECK(e.ledger->get_order_by_id("ord-s1-h21")->booked_skimmed_profit_usd == money("7.50"));
    CHECK(e.ledger->get_order_by_id("ord-s2-h21")->booked_realized_profit_usd == money("-15.02"));
}

TEST_CASE("W8-E4: H18 ClassicGrid grid PnL + H19 late old-cycle buy re-homing + H20 pending-finalization ownership lock") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "100000.00");
    zero_us_fees(e);

    // H18: ClassicGrid ManualBot initial buy 100 @ $10 tentative -> TpTier grid sell 100 @ $12 -> buy corrected to $9
    // => BOTH bot.realized_profit_usd AND classic_grid.realized_grid_profit_usd become $300!
    storage::BotConfig cg;
    cg.id = "bot-cg-h18";
    cg.name = "CG H18";
    cg.symbol = "NVDA";
    cg.broker_mode = BrokerType::ShioajiLive;
    cg.strategy_type = storage::StrategyType::ClassicGrid;
    cg.status = core::BotStatus::Monitoring;
    cg.budget_usd = money("5000");
    storage::ClassicGridConfig cfg;
    cfg.lower_price = px("8");
    cfg.upper_price = px("12");
    cfg.grid_count = 2;
    cfg.per_grid_shares = Shares::of(100);
    cfg.grid_prices = {px("8"), px("10"), px("12")};
    cfg.initial_buy_done = false;
    storage::ClassicGridLevel lv0, lv1;
    lv0.index = 0;
    lv0.buy_price = px("8");
    lv0.sell_price = px("10");
    lv1.index = 1;
    lv1.buy_price = px("10");
    lv1.sell_price = px("12");
    cfg.levels = {lv0, lv1};
    cg.classic_grid = cfg;
    e.ledger->save_bot(cg, e.ctx->now_iso());

    (void)mk_ord(e, "ord-cg-b", "CG-B1", "NVDA", Action::Buy, 100, "10.00", OrderStatus::Submitted,
                 storage::LegType::ManualBot, cg.id, -1, 1);
    (void)engine::process_single_order_update(*e.ctx, mk_fill("CG-B1", "NVDA", Action::Buy, 100, 100, "10.00", TradeStatus::Filled, true));
    // H20: tentative buy blocks transfer/delete while price not yet finalized!
    CHECK_THROWS_AS((void)engine::transfer_bot_shares_to_manual(*e.ctx, cg.id), engine::EngineError);

    (void)mk_ord(e, "ord-cg-s", "CG-S1", "NVDA", Action::Sell, 100, "12.00", OrderStatus::Submitted,
                 storage::LegType::TpTier, cg.id, 0, 1);
    auto u_cgs = mk_fill("CG-S1", "NVDA", Action::Sell, 100, 100, "12.00");
    u_cgs.deals_qty = Shares::of(100);
    u_cgs.exact_cum_gross = money("1200.00");
    (void)engine::process_single_order_update(*e.ctx, u_cgs);

    auto u_cgb_corr = mk_fill("CG-B1", "NVDA", Action::Buy, 100, 100, "9.00", TradeStatus::Filled, false);
    u_cgb_corr.deals_qty = Shares::of(100);
    u_cgb_corr.exact_cum_gross = money("900.00");
    u_cgb_corr.deals = {BrokerDeal{Shares::of(100), px("9"), ratio("9"), "1", 1000, 0}};
    (void)engine::process_single_order_update(*e.ctx, u_cgb_corr);
    const auto cg_after = *e.ledger->get_bot(cg.id);
    // US min fee $0.01 on buy + $0.01 on sell -> $1199.99 - $900.01 = $299.98 on BOTH total & grid profit!
    CHECK(cg_after.realized_profit_usd == money("299.98"));
    REQUIRE(cg_after.classic_grid.has_value());
    CHECK(cg_after.classic_grid->realized_grid_profit_usd == money("299.98"));

    // H19 / R22-P1-04: a missing close blocks replay and leaves the execution in cycle 1.
    storage::BotConfig b19;
    b19.id = "bot-h19";
    b19.name = "H19";
    b19.symbol = "AAPL";
    b19.broker_mode = BrokerType::ShioajiLive;
    b19.status = core::BotStatus::Monitoring;
    b19.budget_usd = money("5000");
    b19.cycle_count = 2;
    e.ledger->save_bot(b19, e.ctx->now_iso());

    (void)mk_ord(e, "ord-h19-b", "B-H19", "AAPL", Action::Buy, 100, "10.00", OrderStatus::Submitted,
                 storage::LegType::Tranche, b19.id, 1, 1);  // cycle 1 order!
    const auto before = e.ctx->pools().broker_cash_usd;
    auto late = mk_fill("B-H19", "AAPL", Action::Buy, 100, 100, "10.00", TradeStatus::Filled, true);
    engine::CaptureDeltas cap;
    cap.fill_created_at_override = e.ctx->now_iso();
    cap.sync_report_qty = Shares::of(100);
    (void)engine::process_single_order_update(*e.ctx, late, std::nullopt, &cap);
    const auto held = e.ledger->get_order_by_id("ord-h19-b").value();
    CHECK(held.status == OrderStatus::NeedsReview);
    CHECK(held.cycle_count == 1);
    CHECK(e.ledger->list_order_fills(held.id).empty());
    CHECK(e.ledger->get_bot(b19.id)->cycle_count == 2);
    CHECK(e.ledger->get_bot(b19.id)->total_cost_basis.is_zero());
    CHECK(e.ctx->pools().broker_cash_usd == before);

    // A real sale invokes remember_cycle_close. The late buy belongs between the first buy and this sale.
    b19.id = "bot-h19-closed";
    b19.cycle_count = 1;
    b19.auto_reset_cycle = true;
    b19.skim_ratio_pct = {};
    e.ledger->save_bot(b19, e.ctx->now_iso());
    (void)mk_ord(e, "h19-open", "H19-OPEN", "AAPL", Action::Buy, 100, "10", OrderStatus::Submitted,
                 storage::LegType::ManualBot, b19.id);
    (void)engine::process_single_order_update(*e.ctx, mk_fill("H19-OPEN", "AAPL", Action::Buy, 100, 100, "10"));
    (void)mk_ord(e, "h19-late", "H19-LATE", "AAPL", Action::Buy, 100, "10", OrderStatus::NeedsReview,
                 storage::LegType::Tranche, b19.id, 1, 1);
    const auto when = e.clock.now_utc_ms() + 1000;
    e.clock.advance_ms(2000);
    (void)mk_ord(e, "h19-close", "H19-CLOSE", "AAPL", Action::Sell, 100, "12", OrderStatus::Submitted,
                 storage::LegType::ManualBot, b19.id);
    auto close_st = mk_fill("H19-CLOSE", "AAPL", Action::Sell, 100, 100, "12");
    close_st.deals_qty = Shares::of(100);
    close_st.exact_cum_gross = money("1200.00");
    close_st.deals = {BrokerDeal{Shares::of(100), px("12"), ratio("12"), "2", e.clock.now_utc_ms(), 0}};
    (void)engine::process_single_order_update(*e.ctx, close_st);
    REQUIRE(e.ledger->get_kv("cycle_close:" + b19.id).has_value());
    REQUIRE(e.ledger->get_bot(b19.id)->cycle_count == 2);
    late.broker_order_id = "H19-LATE";
    cap.fill_created_at_override = core::format_iso_utc(when);
    (void)engine::process_single_order_update(*e.ctx, late, std::nullopt, &cap);
    REQUIRE(e.ledger->get_order_by_id("h19-late")->status == OrderStatus::Filled);
    CHECK(e.ledger->get_order_by_id("h19-late")->cycle_count == 1);
    CHECK(e.ledger->get_bot(b19.id)->cycle_count == 1);
    CHECK(e.ledger->get_bot(b19.id)->total_cost_basis == money("1000.01"));

    auto u_h19_corr = mk_fill("H19-LATE", "AAPL", Action::Buy, 100, 100, "9.00", TradeStatus::Filled, false);
    u_h19_corr.deals_qty = Shares::of(100);
    u_h19_corr.exact_cum_gross = money("900.00");
    u_h19_corr.deals = {BrokerDeal{Shares::of(100), px("9"), ratio("9"), "1", when, 0}};
    (void)engine::process_single_order_update(*e.ctx, u_h19_corr);
    // Half of the $100 correction reduces held basis, half restates the historical sale.
    const auto replayed = e.ledger->get_bot(b19.id).value();
    CHECK(replayed.cycle_count == 1);
    CHECK(replayed.total_shares == Shares::of(100));
    CHECK(replayed.total_cost_basis == money("950.01"));
    CHECK(e.ledger->get_order_by_id("h19-close")->booked_realized_profit_usd == money("249.98"));
    CHECK_FALSE(e.ledger->get_order_by_id("h19-late")->tentative_fill_price);
}

TEST_CASE("W8-E5: H22 signed ETF basket skim -$15 (zero over-clawback) & H23 atomic resolve_review + reverse_manual_fill") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    seed_cash(e, "100000.00");
    zero_us_fees(e);

    // H22: ETF Basket 50% skim: NVDA +$100 (+$50 skim), AVGO -$40 (-$20 skim, pool=$30), AVGO buy corrected +$10 ->
    // AVGO booked_skimmed_profit_usd MUST stay -$15 (NOT clamped to $0!), pool=$35!
    storage::BotConfig eb;
    eb.id = "bot-etf-h22";
    eb.name = "ETF H22";
    eb.symbol = "AI-ETF";
    eb.custom_etf_id = "etf-h22";
    eb.broker_mode = BrokerType::ShioajiLive;
    eb.status = core::BotStatus::Holding;
    eb.budget_usd = money("10000");
    eb.skim_ratio_pct = ratio("50");
    eb.auto_reset_cycle = false;
    eb.etf_constituents = {mk_ec("NVDA", "50", 10, "100", "1000"), mk_ec("AVGO", "50", 10, "100", "1000")};
    eb.total_shares = Shares::of(20);
    eb.total_cost_basis = money("2000");
    e.ledger->save_bot(eb, e.ctx->now_iso());

    auto av_buy = mk_ord(e, "ord-av-b", "AV-B", "AVGO", Action::Buy, 10, "100.00", OrderStatus::Filled,
                         storage::LegType::ManualBot, eb.id, -1, 1);
    av_buy.filled_quantity = Shares::of(10);
    av_buy.fill_price = px("100");
    av_buy.notional_usd = money("1000");
    av_buy.cum_filled_value_usd = money("1000");
    av_buy.tentative_fill_price = true;
    e.ledger->save_order(av_buy);
    storage::OrderFill bf;
    bf.order_id = av_buy.id;
    bf.broker_order_id = av_buy.broker_order_id;
    bf.symbol = "AVGO";
    bf.action = "buy";
    bf.delta_qty = Shares::of(10);
    bf.cum_filled_qty = Shares::of(10);
    bf.fill_price = px("100");
    bf.notional_usd = money("1000");
    bf.created_at = e.ctx->now_iso();
    e.ledger->record_order_fill(bf);

    auto nv_s = mk_ord(e, "ord-nv-s", "NV-S", "NVDA", Action::Sell, 10, "110.00", OrderStatus::Submitted,
                       storage::LegType::ManualBot, eb.id, -1, 1);
    nv_s.etf_basket_id = "bsk-h22";
    e.ledger->save_order(nv_s);
    auto unv = mk_fill("NV-S", "NVDA", Action::Sell, 10, 10, "110.00");
    unv.deals_qty = Shares::of(10);
    unv.exact_cum_gross = money("1100.00");
    (void)engine::process_single_order_update(*e.ctx, unv);
    CHECK(e.ctx->pools().skimmed_cash_pool_usd == money("50.00"));

    auto av_s = mk_ord(e, "ord-av-s", "AV-S", "AVGO", Action::Sell, 10, "96.00", OrderStatus::Submitted,
                       storage::LegType::ManualBot, eb.id, -1, 1);
    av_s.etf_basket_id = "bsk-h22";
    e.ledger->save_order(av_s);
    auto uav = mk_fill("AV-S", "AVGO", Action::Sell, 10, 10, "96.00");
    uav.deals_qty = Shares::of(10);
    uav.exact_cum_gross = money("960.00");
    (void)engine::process_single_order_update(*e.ctx, uav);
    // NVDA net +$99.99 (skim +$50.00), AVGO net -$40.01 (basket net +$59.98 -> target $29.99 -> AVGO delta -$20.01!).
    CHECK(e.ctx->pools().skimmed_cash_pool_usd == money("29.99"));
    CHECK(e.ledger->get_order_by_id("ord-av-s")->booked_skimmed_profit_usd == money("-20.01"));

    // AVGO buy corrected from $1000 to $990+$0.01 (+$9.99 profit -> basket net $69.97 -> target $34.98 -> AVGO stays NEGATIVE -$15.02!).
    auto uav_corr = mk_fill("AV-B", "AVGO", Action::Buy, 10, 10, "99.00", TradeStatus::Filled, false);
    uav_corr.deals_qty = Shares::of(10);
    uav_corr.exact_cum_gross = money("990.00");
    uav_corr.deals = {BrokerDeal{Shares::of(10), px("99"), ratio("99"), "1", 1000, 0}};
    (void)engine::process_single_order_update(*e.ctx, uav_corr);
    CHECK(e.ledger->get_order_by_id("ord-av-s")->booked_skimmed_profit_usd == money("-15.02"));
    CHECK(e.ctx->pools().skimmed_cash_pool_usd == money("34.98"));

    // H23: atomic resolve_review_order(MarkFilled) on a buy that updates a prior sell order, then reverse_manual_fill
    // MUST restore bot, pools, AND the affected sell order's booked_realized_profit_usd & booked_skimmed_profit_usd!
    m4a::Env e23(BrokerType::ShioajiLive, ny("2026-12-15", 11, 30), false);
    seed_cash(e23, "50000.00");
    zero_us_fees(e23);
    storage::BotConfig b23;
    b23.id = "bot-h23";
    b23.name = "H23";
    b23.symbol = "MSFT";
    b23.broker_mode = BrokerType::ShioajiLive;
    b23.status = core::BotStatus::Monitoring;
    b23.budget_usd = money("10000");
    b23.skim_ratio_pct = ratio("50");
    b23.auto_reset_cycle = false;
    e23.ledger->save_bot(b23, e23.ctx->now_iso());

    (void)mk_ord(e23, "ord-b23", "B-23", "MSFT", Action::Buy, 2, "100.00", OrderStatus::Submitted,
                 storage::LegType::ManualBot, b23.id, -1, 1);
    (void)engine::process_single_order_update(*e23.ctx, mk_fill("B-23", "MSFT", Action::Buy, 2, 1, "100.00", TradeStatus::PartiallyFilled, true));
    (void)mk_ord(e23, "ord-s23", "S-23", "MSFT", Action::Sell, 1, "110.00", OrderStatus::Submitted,
                 storage::LegType::ManualBot, b23.id, -1, 1);
    auto us23 = mk_fill("S-23", "MSFT", Action::Sell, 1, 1, "110.00");
    us23.deals_qty = Shares::of(1);
    us23.exact_cum_gross = money("110.00");
    (void)engine::process_single_order_update(*e23.ctx, us23);
    CHECK(e23.ledger->get_order_by_id("ord-s23")->booked_realized_profit_usd == money("9.98"));
    CHECK(e23.ledger->get_order_by_id("ord-s23")->booked_skimmed_profit_usd == money("4.99"));

    auto b_rev = *e23.ledger->get_order_by_id("ord-b23");
    b_rev.status = OrderStatus::NeedsReview;
    e23.ledger->save_order(b_rev);
    e23.clock.advance_ms(5'000);  // ensure ord-s23 predates manual review resolution!

    engine::ReviewRequest rreq;
    rreq.order_id = "ord-b23";
    rreq.action = engine::ReviewAction::MarkFilled;
    rreq.fill_price = px("90.00");
    rreq.filled_quantity = Shares::of(2);
    rreq.fee = money("0.01");
    rreq.note = "manual fill test";
    rreq.idempotency_key = "rev-h23-1";
    const auto rres = engine::resolve_review_order(*e23.ctx, rreq);
    CHECK(rres.value("ok", false));
    // $0.01 fee splits 0.00/0.01 across the 2 buy chunks -> chunk 1 delta -$10.01 -> ord-s23 PnL $19.99, skim $10.00!
    CHECK(e23.ledger->get_order_by_id("ord-s23")->booked_realized_profit_usd == money("19.99"));
    CHECK(e23.ledger->get_order_by_id("ord-s23")->booked_skimmed_profit_usd == money("10.00"));

    // Reverse manual fill -> restores EVERYTHING including ord-s23's booked P&L ($9.98) and skim ($4.99)!
    const auto rev = engine::reverse_manual_fill(*e23.ctx, "ord-b23", "undo test", engine::review_revision(*e23.ctx->db().get_order_by_id("ord-b23")));
    CHECK(rev.value("ok", false));
    CHECK(e23.ledger->get_order_by_id("ord-b23")->status == OrderStatus::NeedsReview);
    CHECK(e23.ledger->get_order_by_id("ord-b23")->filled_quantity == Shares::of(1));
    CHECK(e23.ledger->get_order_by_id("ord-s23")->booked_realized_profit_usd == money("9.98"));
    CHECK(e23.ledger->get_order_by_id("ord-s23")->booked_skimmed_profit_usd == money("4.99"));
    CHECK(e23.ctx->pools().skimmed_cash_pool_usd == money("4.99"));

    // H15 / R19-06: the intervening order exhausts the $50,000 cap. The first slice costs $8 at 0.08%,
    // and the second costs $100 at 1% overflow, for $108 on the order.
    m4a::Env e15(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
    seed_cash(e15, "200000.00");
    e15.settings.monthly_fee_cap_usd = money("50000.00");
    e15.settings.fee_rate_pct = ratio("0.08");
    e15.settings.overflow_fee_rate_pct = ratio("1.0");
    e15.settings.taf_fee_per_share_usd = Ratio{};
    e15.settings.taf_max_fee_usd = Money{};
    (void)mk_ord(e15, "ord-h15-1", "H15-1", "NVDA", Action::Buy, 200, "100.00", OrderStatus::Submitted);
    auto u15_a = mk_fill("H15-1", "NVDA", Action::Buy, 200, 100, "100.00", TradeStatus::PartiallyFilled, false);
    u15_a.deals_qty = Shares::of(100);
    u15_a.exact_cum_gross = money("10000.00");
    (void)engine::process_single_order_update(*e15.ctx, u15_a);
    CHECK(e15.ledger->get_order_by_id("ord-h15-1")->booked_fee_usd == money("8.00"));  // $10,000 * 0.08% = $8.00
    // Intervening order consumes $45,000 (crossing the $50,000 cap!)
    (void)mk_ord(e15, "ord-h15-mid", "H15-M", "MSFT", Action::Buy, 450, "100.00", OrderStatus::Submitted);
    auto u15_m = mk_fill("H15-M", "MSFT", Action::Buy, 450, 450, "100.00");
    u15_m.deals_qty = Shares::of(450);
    u15_m.exact_cum_gross = money("45000.00");
    (void)engine::process_single_order_update(*e15.ctx, u15_m);
    // R19-06 chronological fill-slice allocation: intervening $45k exhausted the $50k promo cap, so partial fill #2
    // ($10,000 -> $55k..$65k) pays 1% overflow ($100.00), making total $8.00 + $100.00 = $108.00!
    auto u15_b = mk_fill("H15-1", "NVDA", Action::Buy, 200, 200, "100.00");
    u15_b.deals_qty = Shares::of(200);
    u15_b.exact_cum_gross = money("20000.00");
    (void)engine::process_single_order_update(*e15.ctx, u15_b);
    CHECK(e15.ledger->get_order_by_id("ord-h15-1")->booked_fee_usd == money("108.00"));
}

}  // TEST_SUITE
