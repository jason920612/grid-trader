// Wave R12 Financial Engine, Negative-Fill Guard, ClassicGrid Edit Checkpoint & Dual Replay, Reversal & Cancel Retry suite:
//   R10-02 Engine (P1: tentative partial fill preserves confirmed prev_cum & estimates only delta; negative delta_gross quarantines)
//   R10-03 (P1: unreconstructible mixed ClassicGrid init-buy correction + simultaneous new fill aborts ENTIRE outer fill!)
//   R10-04 (P1: ClassicGrid structural edit writes cg_edit_ckpt isolating old level 1 from new level 1 price correction replay)
//   R10-08 (P1: cross-day adopted order with user_cancel_requested whose verification times out is retried by retry_stuck_cancels_multi)
//   R10-11 (P2: ClassicGrid dual old/new replay eliminates 1-cent HalfEven drift on 200.02->200.01 with 1/2 partial sell)
//   R10-13 + AG-R10-P3-3 (P2/P3: same-cum-qty full-qty unpriced cancel quarantines; tentative Filled does not auto-recover; pre_fill_tentative)
//   R10-17 + R10-19 + R10-20 (P2/P3: v3+ snapshot missing pre_kv/pre_order_fills aborts; uniquely reconstructible mixed legacy+new
//     reverses cleanly; explicit empty-string KV updated_at restores "")
#include "m4b_support.hpp"

#include "broker/shioaji_common.hpp"
#include "engine/classic_grid_edit.hpp"
#include "engine/classic_grid_exec.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/review_resolution.hpp"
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

namespace {

storage::OrderRecord mk_ord12(m4a::Env& e, const std::string& id, const std::string& bid, const std::string& sym,
                              Action a, std::int64_t qty, const char* lmt, OrderStatus st = OrderStatus::Submitted,
                              storage::LegType lt = storage::LegType::Spot, std::optional<std::string> bot_id = std::nullopt,
                              std::int64_t leg_idx = -1, std::int64_t cyc = 1,
                              std::optional<std::string> date_ov = std::nullopt) {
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
    o.tif = storage::TifType::Day;
    o.quantity = Shares::of(qty);
    o.limit_price = px(lmt);
    o.status = st;
    const std::string d = date_ov.value_or(e.ctx->session().et_date_str);
    o.submitted_et_date = d;
    o.effective_et_date = d;
    o.created_at = e.ctx->now_iso();
    o.updated_at = e.ctx->now_iso();
    e.ledger->save_order(o);
    return o;
}

void seed_cash12(m4a::Env& e, const char* amt) {
    auto p = e.ctx->pools();
    p.broker_cash_usd = money(amt);
    (void)e.ctx->save_pools(p, true);
}

void zero_us_fees12(m4a::Env& e) {
    e.settings.fee_rate_pct = Ratio{};
    e.settings.overflow_fee_rate_pct = Ratio{};
    e.settings.overflow_min_fee_usd = Money{};
    e.settings.taf_fee_per_share_usd = Ratio{};
    e.settings.taf_max_fee_usd = Money{};
    e.settings.sec_fee_rate_per_million = Ratio{};
}

BrokerTradeStatus mk_fill12(const std::string& bid, const std::string& sym, Action a, std::int64_t oq, std::int64_t fq,
                            const char* avg_px, TradeStatus st = TradeStatus::Filled, bool tentative = false) {
    BrokerTradeStatus u;
    u.broker_order_id = bid;
    u.symbol = sym;
    u.action = a;
    u.order_datetime_ms = ny("2026-12-15", 10, 0);
    u.has_action = true;
    u.order_qty = Shares::of(oq);
    u.filled_qty = Shares::of(fq);
    if (avg_px != nullptr) u.avg_fill_price = px(avg_px);
    if (avg_px && !tentative) u.exact_avg_fill_price = m4a::ratio(avg_px);
    u.status = st;
    u.price_is_tentative = tentative;
    return u;
}

storage::BotConfig mk_cg_bot12(m4a::Env& e, const std::string& id, const std::string& sym,
                               const std::vector<const char*>& grid_px, std::int64_t per_grid_sh = 2) {
    storage::BotConfig b;
    b.id = id;
    b.name = "CG-" + id;
    b.symbol = sym;
    b.strategy_type = storage::StrategyType::ClassicGrid;
    b.status = core::BotStatus::Monitoring;
    b.budget_usd = money("10000.00");
    b.cycle_count = 1;
    storage::ClassicGridConfig cg;
    cg.lower_price = px(grid_px.front());
    cg.upper_price = px(grid_px.back());
    cg.grid_count = static_cast<std::int64_t>(grid_px.size()) - 1;
    cg.per_grid_shares = Shares::of(per_grid_sh);
    for (const char* p : grid_px) cg.grid_prices.push_back(px(p));
    for (std::size_t i = 0; i + 1 < grid_px.size(); ++i) {
        storage::ClassicGridLevel lv;
        lv.index = static_cast<std::int64_t>(i);
        lv.buy_price = px(grid_px[i]);
        lv.sell_price = px(grid_px[i + 1]);
        cg.levels.push_back(lv);
    }
    cg.initial_buy_done = true;
    b.classic_grid = std::move(cg);
    return e.ledger->save_bot(b, e.ctx->now_iso());
}

}  // namespace

TEST_SUITE("native_shioaji_r10_wave12_engine") {

TEST_CASE("W12-E1: R10-02 tentative delta & negative-delta quarantine; R10-13 same-cum unpriced cancel & auto-recovery; AG-R10-P3-3") {
    // 1. R10-02 (P1): 99 shares booked exact @ $97 ($9,603), u2 tentative w/ limit $98 -> delta = +$98 (NEVER -$97)!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees12(e);
        seed_cash12(e, "20000.00");
        (void)mk_ord12(e, "ord-r02a", "B-R02A", "NVDA", Action::Buy, 100, "98.00");
        auto u1 = mk_fill12("B-R02A", "NVDA", Action::Buy, 100, 99, "97.00", TradeStatus::PartiallyFilled, false);
        u1.deals_qty = Shares::of(99);
        u1.exact_cum_gross = money("9603.00");
        u1.exact_cum_value = money("9603.00");
        u1.deals = {BrokerDeal{Shares::of(99), px("97.00"), ratio("97"), "1", 1000, 0, ratio("99")}};
        REQUIRE(engine::process_single_order_update(*e.ctx, u1).has_value());
        CHECK(e.ctx->pools().broker_cash_usd == money("10396.99"));  // $9,603 gross + $0.01 US min fee

        auto u2 = mk_fill12("B-R02A", "NVDA", Action::Buy, 100, 100, "98.00", TradeStatus::Filled, /*tentative=*/true);
        u2.avg_price_is_fallback = true;  // Only the limit is available for the last share.
        REQUIRE(engine::process_single_order_update(*e.ctx, u2).has_value());
        CHECK(e.ctx->pools().broker_cash_usd == money("10298.99"));
        const auto o = e.ledger->get_order_by_id("ord-r02a");
        REQUIRE(o.has_value());
        CHECK(o->tentative_fill_price);
        CHECK(o->notional_usd == money("9701.00"));
        const auto fills = e.ledger->list_order_fills(o->id);
        REQUIRE(fills.size() == 2);
        CHECK(fills[0].notional_usd == money("9603.00"));
        CHECK(fills[1].notional_usd == money("98.00"));
    }
    // 2. R10-02 (P1): non-tentative cumulative gross dropping below booked $9,900 on +1 share quarantines BEFORE negative booking!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees12(e);
        seed_cash12(e, "20000.00");
        (void)mk_ord12(e, "ord-r02b", "B-R02B", "NVDA", Action::Buy, 100, "100.00");
        auto u1 = mk_fill12("B-R02B", "NVDA", Action::Buy, 100, 99, "100.00", TradeStatus::PartiallyFilled, false);
        u1.deals_qty = Shares::of(99);
        u1.exact_cum_gross = money("9900.00");
        u1.exact_cum_value = money("9900.00");
        u1.deals = {BrokerDeal{Shares::of(99), px("100.00"), ratio("100"), "1", 1000, 0, ratio("99")}};
        REQUIRE(engine::process_single_order_update(*e.ctx, u1).has_value());
        CHECK(e.ctx->pools().broker_cash_usd == money("10099.99"));

        auto u2 = mk_fill12("B-R02B", "NVDA", Action::Buy, 100, 100, "98.00", TradeStatus::Filled, false);
        (void)engine::process_single_order_update(*e.ctx, u2);
        const auto o = e.ledger->get_order_by_id("ord-r02b");
        REQUIRE(o.has_value());
        CHECK(o->status == OrderStatus::NeedsReview);
        CHECK(o->filled_quantity == Shares::of(99));
        CHECK(e.ctx->pools().broker_cash_usd == money("10099.99"));
    }
    // 3. R10-13 (P2): full-qty tentative fill followed by same-cum-qty unpriced cancel quarantines; tentative Filled does NOT recover!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees12(e);
        seed_cash12(e, "5000.00");
        (void)mk_ord12(e, "ord-r13", "B-R13", "AAPL", Action::Buy, 10, "100.00");
        auto u1 = mk_fill12("B-R13", "AAPL", Action::Buy, 10, 10, "100.00", TradeStatus::Filled, true);
        REQUIRE(engine::process_single_order_update(*e.ctx, u1).has_value());
        CHECK(e.ledger->get_order_by_id("ord-r13")->status == OrderStatus::Filled);

        // Same cum qty (10) unpriced cancel arrives -> MUST transition to NeedsReview (not early-return)!
        auto u2 = mk_fill12("B-R13", "AAPL", Action::Buy, 10, 10, "100.00", TradeStatus::Unknown, true);
        u2.unverified_cancel = true;
        (void)engine::process_single_order_update(*e.ctx, u2);
        CHECK(e.ledger->get_order_by_id("ord-r13")->status == OrderStatus::NeedsReview);
        CHECK(e.ledger->get_kv("unverified_cancel:ord-r13").has_value());

        // Tentative Filled (unpriced) MUST NOT auto-recover NeedsReview!
        auto u3 = mk_fill12("B-R13", "AAPL", Action::Buy, 10, 10, "100.00", TradeStatus::Filled, true);
        (void)engine::process_single_order_update(*e.ctx, u3);
        CHECK(e.ledger->get_order_by_id("ord-r13")->status == OrderStatus::NeedsReview);

        // Confirmed non-tentative Filled auto-recovers cleanly!
        auto u4 = mk_fill12("B-R13", "AAPL", Action::Buy, 10, 10, "100.00", TradeStatus::Filled, false);
        u4.order_datetime_ms = ny("2026-12-15", 10, 0);
        u4.exact_cum_gross = money("1000.00");
        u4.exact_cum_value = money("1000.00");
        (void)engine::process_single_order_update(*e.ctx, u4);
        CHECK(e.ledger->get_order_by_id("ord-r13")->status == OrderStatus::Filled);
        CHECK_FALSE(e.ledger->get_kv("unverified_cancel:ord-r13").has_value());
    }
}

TEST_CASE("W12-E2: R10-03 unreconstructible mixed defer aborts outer fill; R10-11 1-cent HalfEven partial sell exactness") {
    // 1. R10-03 (P1): 2 untracked legacy rows + 1 tracked row (6 sh total) + simultaneous price correction & +1 new share!
    //    MUST abort ENTIRE outer fill & quarantine to NeedsReview (NEVER book $69 for the 7th share)!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees12(e);
        seed_cash12(e, "10000.00");
        (void)mk_cg_bot12(e, "bot-r03", "NVDA", {"80.00", "90.00", "100.00", "110.00"}, 3);
        (void)mk_ord12(e, "ord-r03", "B-R03", "NVDA", Action::Buy, 7, "100.00", OrderStatus::Submitted,
                       storage::LegType::ManualBot, "bot-r03", -1, 1);
        // Book 3 tentative chunks of 2 shares each @ $100 ($600 total)
        for (int q : {2, 4, 6}) {
            auto u = mk_fill12("B-R03", "NVDA", Action::Buy, 7, q, "100.00", TradeStatus::PartiallyFilled, true);
            REQUIRE(engine::process_single_order_update(*e.ctx, u).has_value());
        }
        // Simulate legacy state: delete first 2 chunks' per-fill allocs while keeping 3rd chunk (cum=6) and total cg_init_alloc!
        auto fm = engine::load_cg_init_fill_allocs(*e.ctx, "ord-r03");
        fm.erase(2);
        fm.erase(4);
        e.ledger->delete_kv("cg_init_fills:ord-r03");
        for (const auto& [cq, m] : fm) engine::record_cg_init_fill_alloc(*e.ctx, "ord-r03", Shares::of(cq), m);
        const Money cash_before = e.ctx->pools().broker_cash_usd;

        // Broker sends simultaneous correction ([2@90, 2@95, 2@100]) + new 7th share (1@99) -> cum gross $669!
        auto u_mix = mk_fill12("B-R03", "NVDA", Action::Buy, 7, 7, "95.5714", TradeStatus::Filled, false);
        u_mix.exact_cum_gross = money("669.00");
        u_mix.exact_cum_value = money("669.00");
        u_mix.deals = {BrokerDeal{Shares::of(2), px("90.00"), ratio("90"), "1", 1000, 0, ratio("2")},
                       BrokerDeal{Shares::of(2), px("95.00"), ratio("95"), "2", 1001, 1, ratio("2")},
                       BrokerDeal{Shares::of(2), px("100.00"), ratio("100"), "3", 1002, 2, ratio("2")},
                       BrokerDeal{Shares::of(1), px("99.00"), ratio("99"), "4", 1003, 3, ratio("1")}};
        (void)engine::process_single_order_update(*e.ctx, u_mix);
        const auto o = e.ledger->get_order_by_id("ord-r03");
        REQUIRE(o.has_value());
        CHECK(o->status == OrderStatus::NeedsReview);
        CHECK(o->filled_quantity == Shares::of(6));  // 7th share was NOT booked at corrupt $69!
        CHECK(o->tentative_fill_price);
        CHECK(e.ledger->get_kv("deals_gross_pending:ord-r03").has_value());
        CHECK(e.ctx->pools().broker_cash_usd == cash_before);
    }
    // 2. R10-11 (P2): ClassicGrid level holds 2 sh @ $200.02 -> sells 1 sh @ $120 -> buy corrects to $200.01!
    //    Old sold cost = HalfEven(200.02/2) = $100.01; New sold cost = HalfEven(200.01/2) = $100.00 -> PnL delta MUST be +$0.01!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees12(e);
        seed_cash12(e, "5000.00");
        (void)mk_cg_bot12(e, "bot-r11", "NVDA", {"90.00", "110.00", "130.00"}, 2);
        (void)mk_ord12(e, "ord-b11", "B-B11", "NVDA", Action::Buy, 2, "100.01", OrderStatus::Submitted,
                       storage::LegType::Tranche, "bot-r11", 0, 1);
        auto ub = mk_fill12("B-B11", "NVDA", Action::Buy, 2, 2, "100.01", TradeStatus::Filled, true);
        ub.exact_cum_gross = money("200.02");
        ub.exact_cum_value = money("200.02");
        REQUIRE(engine::process_single_order_update(*e.ctx, ub).has_value());

        // Partial sell of 1 share @ $120 -> booked realized profit = 120.00 - 0.01 (sell min fee) - 100.01 = 19.98, rem basis = 100.01 (+0.01 buy fee)
        (void)mk_ord12(e, "ord-s11", "B-S11", "NVDA", Action::Sell, 1, "120.00", OrderStatus::Submitted,
                       storage::LegType::Tranche, "bot-r11", 0, 1);
        auto us = mk_fill12("B-S11", "NVDA", Action::Sell, 1, 1, "120.00", TradeStatus::Filled, false);
        us.deals_qty = Shares::of(1);
        us.exact_cum_gross = money("120.00");
        us.exact_cum_value = money("120.00");
        REQUIRE(engine::process_single_order_update(*e.ctx, us).has_value());
        CHECK(e.ledger->get_bot("bot-r11")->realized_profit_usd == money("19.98"));

        // Broker confirms buy gross = $200.01 -> exact HalfEven sold cost = $100.00 -> PnL becomes $19.99 (+$0.01!) & held basis stays $100.01 (+$0.01 buy fee = $100.02)!
        auto uc = mk_fill12("B-B11", "NVDA", Action::Buy, 2, 2, "100.0050", TradeStatus::Filled, false);
        uc.deals_qty = Shares::of(2);
        uc.exact_cum_gross = money("200.01");
        uc.exact_cum_value = money("200.01");
        uc.deals = {BrokerDeal{Shares::of(2), px("100.0050"), ratio("100.005"), "1", 1000, 0, ratio("2")}};
        REQUIRE(engine::process_single_order_update(*e.ctx, uc).has_value());
        const auto bot = e.ledger->get_bot("bot-r11");
        REQUIRE(bot.has_value());
        CHECK(bot->realized_profit_usd == money("19.99"));
        CHECK(bot->total_cost_basis == money("100.02"));
        CHECK(engine::load_cg_lv_basis(*e.ctx, "bot-r11").at(0) == money("100.01"));
    }
}

TEST_CASE("W12-E3: R10-04 ClassicGrid structural edit writes cg_edit_ckpt isolating old level 1 from post-edit replay") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
    zero_us_fees12(e);
    seed_cash12(e, "20000.00");
    (void)mk_cg_bot12(e, "bot-r04", "NVDA", {"80.00", "90.00", "100.00", "110.00", "120.00"}, 10);
    // 1. Pre-edit: Level 1 buys 10 shares @ confirmed $90 ($900)
    (void)mk_ord12(e, "ord-pre", "B-PRE", "NVDA", Action::Buy, 10, "90.00", OrderStatus::Submitted,
                   storage::LegType::Tranche, "bot-r04", 1, 1);
    auto u_pre = mk_fill12("B-PRE", "NVDA", Action::Buy, 10, 10, "90.00", TradeStatus::Filled, false);
    u_pre.deals_qty = Shares::of(10);
    u_pre.exact_cum_gross = money("900.00");
    u_pre.exact_cum_value = money("900.00");
    u_pre.deals = {BrokerDeal{Shares::of(10), px("90.00"), ratio("90"), "1", 1000, 0, ratio("10")}};
    REQUIRE(engine::process_single_order_update(*e.ctx, u_pre).has_value());

    // 2. Structural edit: shift grid so ref_px=$95 maps existing 10 shares to Level 3, clearing Level 1!
    e.mock->quotes["NVDA"] = px("95.00");
    engine::ClassicGridEditParams req;
    req.idempotency_key = "r1004-edit-1";
    req.lower_price = px("60.00");
    req.upper_price = px("110.00");
    req.grid_count = 5;
    req.budget_usd = money("15000.00");
    (void)engine::edit_classic_grid_bot(*e.ctx, *e.gw, "bot-r04", req);
    const auto bot_ed = e.ledger->get_bot("bot-r04");
    REQUIRE(bot_ed.has_value());
    REQUIRE(bot_ed->classic_grid.has_value());
    CHECK(bot_ed->classic_grid->levels[1].holding_shares == Shares::of(0));
    CHECK(bot_ed->classic_grid->levels[4].holding_shares == Shares::of(10));
    CHECK(e.ledger->get_kv("cg_edit_ckpt:bot-r04").has_value());
    const Money post_edit_basis = bot_ed->total_cost_basis;

    // 3. Post-edit: new Level 1 buys 10 shares @ tentative $90 ($900), then sells 10 shares @ $100 ($1000 -> PnL $100)
    (void)mk_ord12(e, "ord-post-b", "B-PB", "NVDA", Action::Buy, 10, "90.00", OrderStatus::Submitted,
                   storage::LegType::Tranche, "bot-r04", 1, 1);
    auto u_pb = mk_fill12("B-PB", "NVDA", Action::Buy, 10, 10, "90.00", TradeStatus::Filled, true);
    REQUIRE(engine::process_single_order_update(*e.ctx, u_pb).has_value());

    (void)mk_ord12(e, "ord-post-s", "B-PS", "NVDA", Action::Sell, 10, "100.00", OrderStatus::Submitted,
                   storage::LegType::Tranche, "bot-r04", 1, 1);
    auto u_ps = mk_fill12("B-PS", "NVDA", Action::Sell, 10, 10, "100.00", TradeStatus::Filled, false);
    u_ps.deals_qty = Shares::of(10);
    u_ps.exact_cum_gross = money("1000.00");
    u_ps.exact_cum_value = money("1000.00");
    REQUIRE(engine::process_single_order_update(*e.ctx, u_ps).has_value());
    CHECK(e.ledger->get_bot("bot-r04")->realized_profit_usd == money("99.98"));  // $100 gross - $0.01 buy - $0.01 sell min fee

    // 4. Broker confirms new Level 1 buy @ $89 -> FULL +$10 goes to realized PnL ($109.98) and Level 3 basis stays $900!
    auto u_fix = mk_fill12("B-PB", "NVDA", Action::Buy, 10, 10, "89.00", TradeStatus::Filled, false);
    u_fix.deals_qty = Shares::of(10);
    u_fix.exact_cum_gross = money("890.00");
    u_fix.exact_cum_value = money("890.00");
    u_fix.deals = {BrokerDeal{Shares::of(10), px("89.00"), ratio("89"), "2", 2000, 0, ratio("10")}};
    REQUIRE(engine::process_single_order_update(*e.ctx, u_fix).has_value());
    const auto bot_final = e.ledger->get_bot("bot-r04");
    REQUIRE(bot_final.has_value());
    CHECK(bot_final->realized_profit_usd == money("109.98"));
    CHECK(bot_final->total_cost_basis == post_edit_basis);
}

TEST_CASE("W12-E4: R10-08 user cancel retry after timeout; R10-17 strict v3; R10-19 mixed reverse; R10-20 empty updated_at") {
    // 1. R10-08 (P1): cross-day adopted order with user_cancel_requested stays retryable after transient lookup timeout!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        // Prior day terminal owner sharing the same broker_order_id -> forces multi_broker_id pre-cancel verification!
        (void)mk_ord12(e, "ord-old", "DUP-08", "NVDA", Action::Buy, 5, "100.00", OrderStatus::Cancelled,
                       storage::LegType::Spot, std::nullopt, -1, 1, "2026-12-14");
        auto o2 = mk_ord12(e, "ord-new", "DUP-08", "NVDA", Action::Buy, 5, "100.00", OrderStatus::Submitted,
                           storage::LegType::Spot, std::nullopt, -1, 1, "2026-12-15");
        o2.user_cancel_requested = true;
        e.ledger->save_order(o2);

        // First attempt: broker lookup returns nullopt (timeout!) -> stays Submitted + failed/pending + next_cancel_retry_at set!
        const auto cr = engine::request_cancel_order(*e.ctx, "ord-new", "使用者取消");
        CHECK(cr.failed);
        CHECK(cr.pending);
        const auto after_fail = e.ledger->get_order_by_id("ord-new");
        REQUIRE(after_fail.has_value());
        CHECK(after_fail->status == OrderStatus::Submitted);
        CHECK(after_fail->user_cancel_requested);

        // Advance past cooldown -> broker now reports live Submitted trade for 2026-12-15 -> retry_stuck_cancels_multi MUST cancel!
        e.clock.advance_ms(60'000);
        auto st_today = mk_fill12("DUP-08", "NVDA", Action::Buy, 5, 0, nullptr, TradeStatus::Submitted, false);
        st_today.order_datetime_ms = ny("2026-12-15", 10, 0);
        auto st_yday = mk_fill12("DUP-08", "NVDA", Action::Buy, 5, 0, nullptr, TradeStatus::Cancelled, false);
        st_yday.order_datetime_ms = ny("2026-12-14", 10, 0);
        e.mock->statuses["DUP-08"] = st_today;
        const std::map<std::string, std::vector<BrokerTradeStatus>> multi = {{"DUP-08", {st_yday, st_today}}};
        const std::int64_t cancels_before = e.mock->cancel_calls;
        (void)engine::retry_stuck_cancels_multi(*e.ctx, multi);
        CHECK(e.mock->cancel_calls == cancels_before + 1);
        CHECK(e.ledger->get_order_by_id("ord-new")->status == OrderStatus::CancelPending);
    }
    // 2. R10-17 + R10-19 + R10-20: strict v3 missing pre_kv aborts; reconstructible mixed legacy+new reverses cleanly;
    //    explicit empty "" KV updated_at restores verbatim ""!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees12(e);
        seed_cash12(e, "10000.00");
        (void)mk_cg_bot12(e, "bot-rev", "NVDA", {"80.00", "90.00", "100.00"}, 5);
        (void)mk_ord12(e, "ord-rev", "B-REV", "NVDA", Action::Buy, 12, "100.00", OrderStatus::Submitted,
                       storage::LegType::ManualBot, "bot-rev", -1, 1);
        // Book 2 chunks (5 legacy untracked + 5 tracked = 10 total) before manual fill of remaining 2 shares!
        auto u1 = mk_fill12("B-REV", "NVDA", Action::Buy, 12, 5, "100.00", TradeStatus::PartiallyFilled, false);
        u1.exact_cum_gross = money("500.00"); u1.exact_cum_value = money("500.00");
        REQUIRE(engine::process_single_order_update(*e.ctx, u1).has_value());
        auto u2 = mk_fill12("B-REV", "NVDA", Action::Buy, 12, 10, "100.00", TradeStatus::PartiallyFilled, false);
        u2.exact_cum_gross = money("1000.00"); u2.exact_cum_value = money("1000.00");
        REQUIRE(engine::process_single_order_update(*e.ctx, u2).has_value());
        // Drop chunk 1's per-fill entry -> uniquely reconstructible mixed legacy(5)+new(5) + set explicit empty updated_at!
        auto fm = engine::load_cg_init_fill_allocs(*e.ctx, "ord-rev");
        fm.erase(5);
        e.ledger->delete_kv("cg_init_fills:ord-rev");
        for (const auto& [cq, m] : fm) engine::record_cg_init_fill_alloc(*e.ctx, "ord-rev", Shares::of(cq), m);
        const auto cur_ia = e.ledger->get_kv("cg_init_alloc:ord-rev");
        REQUIRE(cur_ia.has_value());
        e.ledger->set_kv("cg_init_alloc:ord-rev", *cur_ia, "");  // explicit empty timestamp (R10-20)

        // Move order to NeedsReview & manually fill remaining 2 shares -> records v3 snapshot!
        auto o = e.ledger->get_order_by_id("ord-rev").value();
        o.status = OrderStatus::NeedsReview;
        e.ledger->save_order(o);
        engine::ReviewRequest req;
        req.order_id = "ord-rev";
        req.action = engine::ReviewAction::MarkFilled;
        req.fill_price = px("100.00");
        req.filled_quantity = Shares::of(12);
        (void)engine::resolve_review_order(*e.ctx, req);

        // R10-17: corrupt v3 snapshot by removing pre_kv -> reverse_manual_fill MUST throw (never delete+reinsert)!
        auto saved = e.ledger->get_order_by_id("ord-rev").value();
        const std::string good_snap = *saved.manual_fill_snapshot_json;
        auto bad_json = storage::codec::parse_json(good_snap);
        bad_json.erase("pre_kv");
        saved.manual_fill_snapshot_json = bad_json.dump();
        e.ledger->save_order(saved);
        CHECK_THROWS_AS(engine::reverse_manual_fill(*e.ctx, "ord-rev", "test-bad", engine::review_revision(*e.ctx->db().get_order_by_id("ord-rev"))), engine::EngineError);

        // Restore valid v3 snapshot -> R10-19 (mixed legacy+new) reverses cleanly AND R10-20 preserves "" updated_at!
        saved.manual_fill_snapshot_json = good_snap;
        e.ledger->save_order(saved);
        CHECK_NOTHROW(engine::reverse_manual_fill(*e.ctx, "ord-rev", "test-ok", engine::review_revision(*e.ctx->db().get_order_by_id("ord-rev"))));
        const auto kv_after = e.ledger->get_kv_with_updated_at("cg_init_alloc:ord-rev");
        REQUIRE(kv_after.has_value());
        CHECK(kv_after->second.empty());
    }
}

}  // TEST_SUITE
