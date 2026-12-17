// Wave R13 Financial Engine, Execution History, Trailing-Up Finalization, Settlement Ownership, Kill Sweep & Reversal suite:
//   R11-01 + NEW-R11-P1-1 (P0/P1: repeated tentative increments preserve confirmed prefix; NonPosDeltaRollback rolls back SQLite!)
//   R11-02 (P0: ClassicGrid trailing-up refused while tentative buy awaits price finalization; no open orders cancelled!)
//   R11-03 (P0: US settlement fallback & stale-expired earmark require unique day+symbol+action+qty local ownership)
//   R11-05 (P0: multi-owner recycled broker_order_id rejected by cancel, resolve_needs_review_order, and reverse_manual_fill)
//   R11-08 + NEW-R11-P2-4 (P1/P2: aggregate-only official avg finalizes & unlocks TrancheStatus::Filled; reversible price-only MarkFilled)
//   R11-09 + R11-24 + NEW-R11-P3-2 (P1/P2/P3: engine pre-cancel timeout retryable; identity_conflict clears on clean working; cancel_dispatched accurate)
//   R11-14 (P1: Kill Switch list_cancellable_orders never omits today's NeedsReview when yesterday's terminal row shares broker_order_id)
//   R11-16 + NEW-R11-P3-1 (P2/P3: 0-cent HalfEven realized delta on $200.00->$199.99 partial sell stays $0.00 realized & -$0.01 held on ManualSpot/CG)
//   R11-20 + NEW-R11-P3-4 (P2/P3: v3 reversal rejects duplicate fill IDs, missing monetary fields/sum mismatch, missing KV keys; zero "v3+" jargon)
#include "m4b_support.hpp"

#include "engine/classic_grid_exec.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/review_resolution.hpp"
#include "engine/settlement_fallback.hpp"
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

storage::OrderRecord mk_ord13(m4a::Env& e, const std::string& id, const std::string& bid, const std::string& sym,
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

void seed_cash13(m4a::Env& e, const char* amt) {
    auto p = e.ctx->pools();
    p.broker_cash_usd = money(amt);
    (void)e.ctx->save_pools(p, true);
}

void zero_us_fees13(m4a::Env& e) {
    e.settings.fee_rate_pct = Ratio{};
    e.settings.overflow_fee_rate_pct = Ratio{};
    e.settings.overflow_min_fee_usd = Money{};
    e.settings.taf_fee_per_share_usd = Ratio{};
    e.settings.taf_max_fee_usd = Money{};
    e.settings.sec_fee_rate_per_million = Ratio{};
}

BrokerTradeStatus mk_fill13(const std::string& bid, const std::string& sym, Action a, std::int64_t oq, std::int64_t fq,
                            const char* avg_px, TradeStatus st = TradeStatus::Filled, bool tentative = false,
                            bool fallback_avg = false) {
    BrokerTradeStatus u;
    u.broker_order_id = bid;
    u.symbol = sym;
    u.action = a;
    u.order_datetime_ms = ny("2026-12-15", 10, 0);
    u.has_action = true;
    u.order_qty = Shares::of(oq);
    u.filled_qty = Shares::of(fq);
    if (avg_px != nullptr) u.avg_fill_price = px(avg_px);
    if (avg_px && !tentative && !fallback_avg) u.exact_avg_fill_price = m4a::ratio(avg_px);
    u.status = st;
    u.price_is_tentative = tentative;
    u.avg_price_is_fallback = fallback_avg;
    return u;
}

storage::BotConfig mk_wide_bot13(m4a::Env& e, const std::string& id, const std::string& sym) {
    storage::BotConfig b;
    b.id = id;
    b.name = "WG-" + id;
    b.symbol = sym;
    b.strategy_type = storage::StrategyType::WideGrid;
    b.status = core::BotStatus::Monitoring;
    b.budget_usd = money("10000.00");
    b.cycle_count = 1;
    storage::TrancheState tr;
    tr.index = 0;
    tr.trigger_price = px("100.00");
    tr.planned_shares = Shares::of(10);
    tr.status = core::TrancheStatus::Submitted;
    tr.staged_order_id = "ord-w13-tr";
    b.tranches.push_back(tr);
    return e.ledger->save_bot(b, e.ctx->now_iso());
}

storage::BotConfig mk_cg_bot13(m4a::Env& e, const std::string& id, const std::string& sym,
                               const std::vector<const char*>& grid_px, std::int64_t per_grid_sh = 2,
                               bool trailing_up = false) {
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
    cg.trailing_up_enabled = trailing_up;
    cg.initial_buy_done = true;
    for (const char* p : grid_px) cg.grid_prices.push_back(px(p));
    for (std::size_t i = 0; i + 1 < grid_px.size(); ++i) {
        storage::ClassicGridLevel lv;
        lv.index = static_cast<std::int64_t>(i);
        lv.buy_price = px(grid_px[i]);
        lv.sell_price = px(grid_px[i + 1]);
        cg.levels.push_back(lv);
    }
    b.classic_grid = std::move(cg);
    return e.ledger->save_bot(b, e.ctx->now_iso());
}

}  // namespace

TEST_SUITE("native_shioaji_r11_wave13_engine") {

TEST_CASE("W13-E1: R11-01 repeated tentative increments; NEW-R11-P1-1 atomic rollback; R11-08/NEW-R11-P2-4 recovery & price-only MarkFilled") {
    // 1. R11-01 + R12-01 + R12-22: 50 confirmed @ $100 ($5000) -> intervening 25 sh sell @ $120 (realized $500, 25 sh
    //    basis $2500) -> +25 fallback @ $110 -> +25 fallback @ $110 -> official avg $104 ($10,400, residual $5,400)!
    //    Row 0 MUST stay $5,000, earlier sale realized MUST stay $500, remaining 75 sh basis MUST be $7,900!
    //    AND impossible residual ($4,900 < $5,000 confirmed prefix) quarantines cleanly & rolls back!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees13(e);
        seed_cash13(e, "20000.00");
        (void)mk_ord13(e, "ord-r01", "B-R01", "NVDA", Action::Buy, 100, "110.00");
        auto u1 = mk_fill13("B-R01", "NVDA", Action::Buy, 100, 50, "100.00", TradeStatus::PartiallyFilled, false, false);
        u1.deals_qty = Shares::of(50); u1.exact_cum_gross = money("5000.00"); u1.exact_cum_value = money("5000.00");
        u1.deals = {BrokerDeal{Shares::of(50), px("100.00"), ratio("100"), "1", 1000, 0, ratio("50")}};
        REQUIRE(engine::process_single_order_update(*e.ctx, u1).has_value());
        CHECK(e.ledger->get_order_by_id("ord-r01")->notional_usd == money("5000.00"));

        // Intervening sale of 25 sh @ $120 (pass explicit $0 fee so exact basis math has zero $0.01 min-fee noise!)
        e.clock.advance_ms(1000);
        (void)mk_ord13(e, "ord-r01-s", "S-R01", "NVDA", Action::Sell, 25, "120.00");
        auto us = mk_fill13("S-R01", "NVDA", Action::Sell, 25, 25, "120.00", TradeStatus::Filled, false, false);
        us.deals_qty = Shares::of(25); us.exact_cum_gross = money("3000.00"); us.exact_cum_value = money("3000.00");
        REQUIRE(engine::process_single_order_update(*e.ctx, us, money("0.00")).has_value());
        const Money realized_before_corr = e.ledger->total_manual_realized_pnl();
        CHECK(realized_before_corr == money("500.00"));  // $3000 - HalfEven($5000.01/2 = $2500.00) = $500.00!

        e.clock.advance_ms(1000);
        auto u2 = mk_fill13("B-R01", "NVDA", Action::Buy, 100, 75, "110.00", TradeStatus::PartiallyFilled, true, true);
        REQUIRE(engine::process_single_order_update(*e.ctx, u2).has_value());
        CHECK(e.ledger->get_order_by_id("ord-r01")->notional_usd == money("7750.00"));
        CHECK(e.ledger->get_kv("confirmed_fill_prefix:ord-r01").has_value());

        auto u3 = mk_fill13("B-R01", "NVDA", Action::Buy, 100, 100, "110.00", TradeStatus::Filled, true, true);
        REQUIRE(engine::process_single_order_update(*e.ctx, u3).has_value());
        CHECK(e.ledger->get_order_by_id("ord-r01")->notional_usd == money("10500.00"));

        // Official aggregate avg $104.00 ($10,400): row 0 stays $5,000, realized stays $500, 75 sh basis = $7,900.01!
        auto u4 = mk_fill13("B-R01", "NVDA", Action::Buy, 100, 100, "104.00", TradeStatus::Filled, false, false);
        u4.order_datetime_ms = ny("2026-12-15", 10, 0);
        REQUIRE(engine::process_single_order_update(*e.ctx, u4).has_value());
        const auto o = e.ledger->get_order_by_id("ord-r01");
        REQUIRE(o.has_value());
        CHECK_FALSE(o->tentative_fill_price);
        CHECK(o->notional_usd == money("10400.00"));
        CHECK_FALSE(e.ledger->get_kv("confirmed_fill_prefix:ord-r01").has_value());
        const auto fills = e.ledger->list_order_fills("ord-r01");
        REQUIRE(fills.size() == 3U);
        CHECK(fills[0].notional_usd == money("5000.00"));
        CHECK(e.ledger->total_manual_realized_pnl() == realized_before_corr);
        const auto pos = e.ledger->get_manual_position("NVDA");
        REQUIRE(pos.has_value());
        CHECK(pos->shares == Shares::of(75));
        CHECK(pos->total_cost_basis == money("7900.01"));

        // R12-01 negative check: impossible aggregate residual ($4,900 < $5,000 confirmed prefix) quarantines & rolls back!
        (void)mk_ord13(e, "ord-r01-bad", "B-R01B", "AMD", Action::Buy, 100, "110.00");
        auto ub1 = mk_fill13("B-R01B", "AMD", Action::Buy, 100, 50, "100.00", TradeStatus::PartiallyFilled, false, false);
        ub1.deals_qty = Shares::of(50); ub1.exact_cum_gross = money("5000.00"); ub1.exact_cum_value = money("5000.00");
        REQUIRE(engine::process_single_order_update(*e.ctx, ub1).has_value());
        auto ub2 = mk_fill13("B-R01B", "AMD", Action::Buy, 100, 100, "110.00", TradeStatus::Filled, true, true);
        REQUIRE(engine::process_single_order_update(*e.ctx, ub2).has_value());
        const Money cash_pre_bad = e.ctx->pools().broker_cash_usd;
        auto ub3 = mk_fill13("B-R01B", "AMD", Action::Buy, 100, 100, "49.00", TradeStatus::Filled, false, false);
        ub3.order_datetime_ms = ny("2026-12-15", 10, 0);
        (void)engine::process_single_order_update(*e.ctx, ub3);
        const auto ob = e.ledger->get_order_by_id("ord-r01-bad");
        REQUIRE(ob.has_value());
        CHECK(ob->status == OrderStatus::NeedsReview);
        CHECK(ob->notional_usd == money("10500.00"));
        CHECK(e.ctx->pools().broker_cash_usd == cash_pre_bad);
    }

    // 2. NEW-R11-P1-1 (P1): tentative defer reprices 50 sh ($5000 -> $6000 via deals=[50@120]) inside atomic tx, then
    //    cum_gross=$5800 yields negative delta (-$200) -> NonPosDeltaRollback MUST roll back the tentative correction too!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees13(e);
        seed_cash13(e, "20000.00");
        (void)mk_ord13(e, "ord-rb", "B-RB", "NVDA", Action::Buy, 100, "100.00");
        auto u1 = mk_fill13("B-RB", "NVDA", Action::Buy, 100, 50, "100.00", TradeStatus::PartiallyFilled, true, true);
        REQUIRE(engine::process_single_order_update(*e.ctx, u1).has_value());
        const Money cash_before = e.ctx->pools().broker_cash_usd;
        const auto fills_before = e.ledger->list_order_fills("ord-rb").size();
        // Contradictory non-tentative update: deals prefix prices first 50 sh @ $120 ($6000), while cum_gross is $5800!
        auto u2 = mk_fill13("B-RB", "NVDA", Action::Buy, 100, 60, "96.6667", TradeStatus::PartiallyFilled, false, false);
        u2.deals_qty = Shares::of(50);
        u2.exact_cum_gross = money("5800.00");
        u2.exact_cum_value = money("5800.00");
        u2.deals = {BrokerDeal{Shares::of(50), px("120.00"), ratio("120"), "1", 1000, 0, ratio("50")}};
        (void)engine::process_single_order_update(*e.ctx, u2);
        const auto o = e.ledger->get_order_by_id("ord-rb");
        REQUIRE(o.has_value());
        CHECK(o->status == OrderStatus::NeedsReview);
        CHECK(o->filled_quantity == Shares::of(50));
        CHECK(o->notional_usd == money("5000.00"));  // tentative defer ($5000->$6000) was FULLY ROLLED BACK!
        CHECK(o->tentative_fill_price);
        CHECK(e.ctx->pools().broker_cash_usd == cash_before);
        CHECK(e.ledger->list_order_fills("ord-rb").size() == fills_before);
    }

    // 3. R11-08 + NEW-R11-P2-4: full-qty unpriced quarantine auto-recovers on aggregate-only official avg AND unlocks TrancheStatus::Filled!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees13(e);
        seed_cash13(e, "5000.00");
        (void)mk_wide_bot13(e, "bot-tr13", "AAPL");
        (void)mk_ord13(e, "ord-w13-tr", "B-TR13", "AAPL", Action::Buy, 10, "100.00", OrderStatus::Submitted,
                       storage::LegType::Tranche, "bot-tr13", 0, 1);
        auto u1 = mk_fill13("B-TR13", "AAPL", Action::Buy, 10, 10, "100.00", TradeStatus::Filled, true, true);
        REQUIRE(engine::process_single_order_update(*e.ctx, u1).has_value());
        // Simulate full-qty unverified cancel quarantine locking bot tranche to Unknown
        auto u_q = mk_fill13("B-TR13", "AAPL", Action::Buy, 10, 10, "100.00", TradeStatus::Unknown, true, true);
        u_q.unverified_cancel = true;
        (void)engine::process_single_order_update(*e.ctx, u_q);
        auto b_q = e.ledger->get_bot("bot-tr13");
        b_q->tranches[0].status = core::TrancheStatus::Unknown;
        b_q->tranches[0].staged_order_id = "ord-w13-tr";
        (void)e.ledger->save_bot(*b_q, e.ctx->now_iso());

        // Official aggregate-only Filled @ $99.00 arrives -> finalizes price, clears NeedsReview, restores TrancheStatus::Filled!
        auto u_ok = mk_fill13("B-TR13", "AAPL", Action::Buy, 10, 10, "99.00", TradeStatus::Filled, false, false);
        u_ok.order_datetime_ms = ny("2026-12-15", 10, 0);
        REQUIRE(engine::process_single_order_update(*e.ctx, u_ok).has_value());
        CHECK(e.ledger->get_order_by_id("ord-w13-tr")->status == OrderStatus::Filled);
        CHECK(e.ledger->get_order_by_id("ord-w13-tr")->notional_usd == money("990.00"));
        CHECK(e.ledger->get_bot("bot-tr13")->tranches[0].status == core::TrancheStatus::Filled);
    }

    // 4. R11-08 (P1): already-100%-filled NeedsReview order resolved via MarkFilled with operator price is reversible via reverse_manual_fill!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees13(e);
        seed_cash13(e, "5000.00");
        (void)mk_ord13(e, "ord-pm", "B-PM", "MSFT", Action::Buy, 10, "100.00");
        auto u1 = mk_fill13("B-PM", "MSFT", Action::Buy, 10, 10, "100.00", TradeStatus::Filled, true, true);
        REQUIRE(engine::process_single_order_update(*e.ctx, u1).has_value());
        auto o_q = *e.ledger->get_order_by_id("ord-pm");
        o_q.status = OrderStatus::NeedsReview;
        e.ledger->save_order(o_q);
        const Money cash_pre_manual = e.ctx->pools().broker_cash_usd;

        engine::ReviewRequest req;
        req.order_id = "ord-pm";
        req.action = engine::ReviewAction::MarkFilled;
        req.fill_price = px("98.00");
        req.note = "確認均價 98";
        const auto res = engine::resolve_review_order(*e.ctx, req);
        CHECK(res["order"]["status"] == "filled");
        const auto o_after = e.ledger->get_order_by_id("ord-pm");
        REQUIRE(o_after.has_value());
        CHECK_FALSE(o_after->tentative_fill_price);
        CHECK(o_after->notional_usd == money("980.00"));
        CHECK(e.ctx->pools().broker_cash_usd == cash_pre_manual + money("20.00"));

        // Reverse that price-only manual resolution cleanly!
        const auto rev = engine::reverse_manual_fill(*e.ctx, "ord-pm", "撤回更正", engine::review_revision(*e.ctx->db().get_order_by_id("ord-pm")));
        CHECK(rev["order"]["status"] == "needs_review");
        const auto o_rev = e.ledger->get_order_by_id("ord-pm");
        REQUIRE(o_rev.has_value());
        CHECK(o_rev->notional_usd == money("1000.00"));
        CHECK(e.ctx->pools().broker_cash_usd == cash_pre_manual);
    }
}

TEST_CASE("W13-E2: R11-02 ClassicGrid trailing-up blocked by pending tentative fill; R11-16/NEW-R11-P3-1 zero-cent HalfEven replay") {
    // 1. R11-02 + R12-22: flat ClassicGrid (0 sh, eligible resting buy on lv0) MUST NOT trail-up while prior buy
    //    is pending price finalization; once finalization clears, trailing-up MUST succeed & shift upper_price!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees13(e);
        seed_cash13(e, "20000.00");
        auto bot = mk_cg_bot13(e, "bot-trup", "NVDA", {"80.00", "90.00", "100.00"}, 2, /*trailing_up=*/true);
        (void)mk_ord13(e, "ord-cg-tent", "B-CGT", "NVDA", Action::Buy, 2, "80.00", OrderStatus::Submitted,
                       storage::LegType::Tranche, bot.id, 0, 1);
        auto u_tent = mk_fill13("B-CGT", "NVDA", Action::Buy, 2, 2, "80.00", TradeStatus::Filled, true, true);
        REQUIRE(engine::process_single_order_update(*e.ctx, u_tent).has_value());
        // Sell all 2 sh -> bot is now FLAT (total_shares == 0), while ord-cg-tent STILL awaits price finalization!
        (void)mk_ord13(e, "ord-cg-s0", "S-CGT", "NVDA", Action::Sell, 2, "90.00", OrderStatus::Submitted,
                       storage::LegType::TpTier, bot.id, 0, 1);
        auto u_s0 = mk_fill13("S-CGT", "NVDA", Action::Sell, 2, 2, "90.00", TradeStatus::Filled, false, false);
        u_s0.deals_qty = Shares::of(2); u_s0.exact_cum_gross = money("180.00"); u_s0.exact_cum_value = money("180.00");
        REQUIRE(engine::process_single_order_update(*e.ctx, u_s0).has_value());
        REQUIRE(e.ledger->get_bot(bot.id)->total_shares == Shares{});
        // Eligible resting buy on level 0 (flat bot + resting buy -> trailing-up WOULD fire if not for tentative lock!)
        (void)mk_ord13(e, "ord-cg-buy0", "B-CGB0", "NVDA", Action::Buy, 2, "80.00", OrderStatus::Submitted,
                       storage::LegType::Tranche, bot.id, 0, 1);
        auto b_cur = *e.ledger->get_bot(bot.id);
        b_cur.classic_grid->levels[0].active_buy_order_id = "ord-cg-buy0";
        (void)e.ledger->save_bot(b_cur, e.ctx->now_iso());

        e.mock->quotes["NVDA"] = px("120.00");
        const std::int64_t cancels_before = e.mock->cancel_calls;
        (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bot.id);
        const auto b_blocked = e.ledger->get_bot(bot.id);
        REQUIRE(b_blocked.has_value());
        CHECK(b_blocked->classic_grid->upper_price == px("100.00"));
        CHECK(b_blocked->classic_grid->trailing_up_count == 0);
        CHECK(e.mock->cancel_calls == cancels_before);

        // Positive control: once ord-cg-tent finalizes, trailing-up cancels resting buy & shifts grid after cancel ACK!
        auto u_fin = mk_fill13("B-CGT", "NVDA", Action::Buy, 2, 2, "79.50", TradeStatus::Filled, false, false);
        u_fin.deals_qty = Shares::of(2); u_fin.exact_cum_gross = money("159.00"); u_fin.exact_cum_value = money("159.00");
        u_fin.order_datetime_ms = ny("2026-12-15", 10, 0);
        REQUIRE(engine::process_single_order_update(*e.ctx, u_fin).has_value());
        (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bot.id);
        CHECK(e.mock->cancel_calls > cancels_before);
        CHECK(e.ledger->get_bot(bot.id)->classic_grid->trailing_up_count == 0);
        // The first evaluation can also place a level-1 buy. ACK each pending cancel with the mock trading date.
        const auto pending = e.ledger->list_reserved_orders_safe();
        REQUIRE(pending.corrupt.empty());
        REQUIRE_FALSE(pending.valid.empty());
        for (const auto& order : pending.valid) {
            REQUIRE(order.bot_id == bot.id);
            REQUIRE(order.action == Action::Buy);
            REQUIRE(order.status == OrderStatus::CancelPending);
            e.mock->set_status(order.broker_order_id, TradeStatus::Cancelled, order.quantity.count(), 0,
                               std::nullopt, order.symbol, order.action);
        }
        (void)engine::sync_broker_orders(*e.ctx);
        const auto cancelled = e.ledger->get_order_by_id("ord-cg-buy0");
        REQUIRE(cancelled.has_value());
        CHECK(cancelled->status == OrderStatus::Cancelled);
        (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bot.id);
        const auto b_shifted = e.ledger->get_bot(bot.id);
        REQUIRE(b_shifted.has_value());
        CHECK(b_shifted->classic_grid->trailing_up_count >= 1);
        CHECK(b_shifted->classic_grid->upper_price > px("100.00"));
    }

    // 2. R11-16 + NEW-R11-P3-1 (P2/P3): ManualSpot 2 sh tentative @ $200.00 -> sell 1 sh @ $105.00 -> buy corrects to $199.99!
    //    HalfEven(199.99/2) = $100.00 == HalfEven(200.00/2) = $100.00 -> realized PnL delta MUST stay $0.00, held basis -$0.01!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        zero_us_fees13(e);
        seed_cash13(e, "5000.00");
        (void)mk_ord13(e, "ord-ms-b", "B-MSB", "NVDA", Action::Buy, 2, "100.00");
        auto ub = mk_fill13("B-MSB", "NVDA", Action::Buy, 2, 2, "100.00", TradeStatus::Filled, true, true);
        REQUIRE(engine::process_single_order_update(*e.ctx, ub).has_value());

        (void)mk_ord13(e, "ord-ms-s", "B-MSS", "NVDA", Action::Sell, 1, "105.00");
        auto us = mk_fill13("B-MSS", "NVDA", Action::Sell, 1, 1, "105.00", TradeStatus::Filled, false, false);
        us.deals_qty = Shares::of(1);
        us.exact_cum_gross = money("105.00");
        us.exact_cum_value = money("105.00");
        REQUIRE(engine::process_single_order_update(*e.ctx, us).has_value());
        const Money realized_before = e.ledger->total_manual_realized_pnl();
        const auto pos_before = e.ledger->get_manual_position("NVDA");
        REQUIRE(pos_before.has_value());
        const Money held_cost_before = pos_before->total_cost_basis;

        // Aggregate-only official correction: buy gross $200.00 -> $199.99 ($99.995/sh)!
        auto uc = mk_fill13("B-MSB", "NVDA", Action::Buy, 2, 2, "99.9950", TradeStatus::Filled, false, false);
        uc.exact_cum_gross = money("199.99");
        uc.exact_cum_value = money("199.99");
        REQUIRE(engine::process_single_order_update(*e.ctx, uc).has_value());
        const Money realized_after = e.ledger->total_manual_realized_pnl();
        const auto pos_after = e.ledger->get_manual_position("NVDA");
        REQUIRE(pos_after.has_value());
        CHECK(realized_after == realized_before);  // $0.00 realized change (NOT +$0.01!)
        CHECK(pos_after->total_cost_basis == held_cost_before - money("0.01"));
    }
}

TEST_CASE("W13-E3: R11-03 settlement ownership; R11-05 multi-owner guard; R11-09/R11-24 cancel retry & adopt; R11-14 kill sweep") {
    // 1. R11-03 + R12-06 + R12-22: independent fixtures for verified=true & verified=false + positive stale-echo control
    //    + negative checks (wrong day/symbol, undated, missing has_action/qty, working echo matching local Filled)!
    {
        auto run_case = [](const BrokerTradeStatus& tr, OrderStatus local_st, bool want_verified_pos, bool want_fb_ok) {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 17, 30), false);
            seed_cash13(e, "10000.00");
            auto oe = mk_ord13(e, "ord-exp-yday", "REC-03", "NVDA", Action::Buy, 10, "100.00", local_st,
                               storage::LegType::Spot, std::nullopt, -1, 1, "2026-12-14");
            oe.created_at = "2026-12-14T15:00:00Z";
            e.ledger->save_order(oe);
            e.mock->all_trades = {tr};
            e.mock->positions = std::vector<broker::BrokerPosition>{};
            e.ctx->set_recovery_complete(true);
            BrokerAccountBalance bal_v;
            bal_v.currency = "USD"; bal_v.available_cash = money("8998.50"); bal_v.total_cash = money("10000.00");
            bal_v.buy_settlements_prefunded = true; bal_v.settlement_verified = true;
            const Money em = engine::us_verified_stale_expired_buy_earmark(*e.ctx, e.settings, bal_v, Money{});
            CHECK(em.is_positive() == want_verified_pos);
            BrokerAccountBalance bal_fb = bal_v;
            bal_fb.settlement_verified = false;
            CHECK(engine::evaluate_settlement_fallback(*e.ctx, bal_fb).allowed == want_fb_ok);
        };
        auto tr_ok = mk_fill13("REC-03", "NVDA", Action::Buy, 10, 0, nullptr, TradeStatus::Submitted, false, false);
        tr_ok.order_datetime_ms = ny("2026-12-14", 10, 0);
        run_case(tr_ok, OrderStatus::Expired, true, true);      // positive stale-echo control!
        run_case(tr_ok, OrderStatus::Filled, false, false);     // R12-06: working echo vs local Filled MUST fail!
        auto tr_today = tr_ok; tr_today.symbol = "AAPL"; tr_today.order_datetime_ms = ny("2026-12-15", 10, 0);
        run_case(tr_today, OrderStatus::Expired, false, false); // mismatched day/symbol
        auto tr_und = tr_ok; tr_und.order_datetime_ms.reset();
        run_case(tr_und, OrderStatus::Expired, false, false);   // undated echo rejected in BOTH modes
        auto tr_noact = tr_ok; tr_noact.has_action = false;
        run_case(tr_noact, OrderStatus::Expired, false, false); // missing action rejected in BOTH modes
    }

    // 2. R11-05 (P0): multi-owner recycled broker_order_id rejected by cancel, resolve_needs_review_order, reverse_manual_fill!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        (void)mk_ord13(e, "ord-m1", "MULTI-05", "NVDA", Action::Buy, 5, "100.00", OrderStatus::Cancelled,
                       storage::LegType::Spot, std::nullopt, -1, 1, "2026-12-14");
        (void)mk_ord13(e, "ord-m2", "MULTI-05", "NVDA", Action::Buy, 5, "100.00", OrderStatus::NeedsReview,
                       storage::LegType::Spot, std::nullopt, -1, 1, "2026-12-15");
        CHECK_THROWS_AS((void)engine::request_cancel_order(*e.ctx, "MULTI-05", "test"), engine::EngineError);
        engine::ReviewRequest req;
        req.order_id = "MULTI-05";
        req.action = engine::ReviewAction::MarkCancelled;
        CHECK_THROWS_AS((void)engine::resolve_review_order(*e.ctx, req), engine::EngineError);
        CHECK_THROWS_AS((void)engine::reverse_manual_fill(*e.ctx, "MULTI-05", "test", engine::review_revision(e.ledger->get_order_by_id("ord-m2").value())), engine::EngineError);
    }

    // 3. R11-09 + R11-24 + NEW-R11-P3-2 + R11-14: engine pre-cancel timeout retries; identity_conflict clears on clean working;
    //    AdoptBrokerOrder reports cancel_dispatched=false on failed cancel; kill sweep keeps today's NeedsReview despite yday terminal!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        // Prior-day cancelled + today Submitted sharing DUP-09 -> forces pre-cancel broker verify!
        (void)mk_ord13(e, "ord-y09", "DUP-09", "NVDA", Action::Buy, 5, "100.00", OrderStatus::Cancelled,
                       storage::LegType::Spot, std::nullopt, -1, 1, "2026-12-14");
        (void)mk_ord13(e, "ord-t09", "DUP-09", "NVDA", Action::Buy, 5, "100.00", OrderStatus::Submitted,
                       storage::LegType::Spot, std::nullopt, -1, 1, "2026-12-15");
        // Engine-initiated cancel (user_cancel_requested == false) when broker verify times out -> MUST set retry & broker_cancel_sent=false!
        const auto cr = engine::request_cancel_order(*e.ctx, "ord-t09", "系統重平衡取消");
        CHECK(cr.failed);
        CHECK(cr.pending);
        CHECK_FALSE(cr.broker_cancel_sent);
        const auto o_mid = e.ledger->get_order_by_id("ord-t09");
        REQUIRE(o_mid.has_value());
        CHECK(o_mid->cancel_attempts == 1);
        CHECK(o_mid->next_cancel_retry_at.has_value());

        // Advance past retry cooldown -> broker recovers -> retry_stuck_cancels_multi MUST retry engine cancel!
        e.clock.advance_ms(60'000);
        auto st_today = mk_fill13("DUP-09", "NVDA", Action::Buy, 5, 0, nullptr, TradeStatus::Submitted, false, false);
        st_today.order_datetime_ms = ny("2026-12-15", 10, 0);
        auto st_yday = mk_fill13("DUP-09", "NVDA", Action::Buy, 5, 0, nullptr, TradeStatus::Cancelled, false, false);
        st_yday.order_datetime_ms = ny("2026-12-14", 10, 0);
        e.mock->statuses["DUP-09"] = st_today;
        const std::int64_t cb0 = e.mock->cancel_calls;
        (void)engine::retry_stuck_cancels_multi(*e.ctx, {{"DUP-09", {st_yday, st_today}}});
        CHECK(e.mock->cancel_calls == cb0 + 1);

        // R11-09: identity_conflict:<oid> auto-clears on clean working status (unlike latched unverified_cancel)!
        (void)mk_ord13(e, "ord-idc", "B-IDC", "MSFT", Action::Buy, 5, "100.00", OrderStatus::NeedsReview);
        e.ledger->set_kv("identity_conflict:ord-idc", e.ctx->now_iso(), e.ctx->now_iso());
        auto st_idc = mk_fill13("B-IDC", "MSFT", Action::Buy, 5, 0, nullptr, TradeStatus::Submitted, false, false);
        st_idc.order_datetime_ms = ny("2026-12-15", 10, 0);
        (void)engine::process_single_order_update(*e.ctx, st_idc);
        CHECK(e.ledger->get_order_by_id("ord-idc")->status == OrderStatus::Submitted);
        CHECK_FALSE(e.ledger->get_kv("identity_conflict:ord-idc").has_value());

        // R11-14 (P1): Kill Switch list_cancellable_orders MUST NOT drop today's NeedsReview when yday terminal shares ID!
        (void)mk_ord13(e, "ord-nr-y", "KS-14", "TSLA", Action::Buy, 3, "200.00", OrderStatus::Cancelled,
                       storage::LegType::Spot, std::nullopt, -1, 1, "2026-12-14");
        (void)mk_ord13(e, "ord-nr-t", "KS-14", "TSLA", Action::Buy, 3, "200.00", OrderStatus::NeedsReview,
                       storage::LegType::Spot, std::nullopt, -1, 1, "2026-12-15");
        auto ks_yday = mk_fill13("KS-14", "TSLA", Action::Buy, 3, 0, nullptr, TradeStatus::Cancelled, false, false);
        ks_yday.order_datetime_ms = ny("2026-12-14", 10, 0);
        e.mock->statuses["KS-14"] = ks_yday;  // only yesterday's terminal row visible!
        engine::Json unverif = engine::Json::array();
        const auto cands = engine::list_cancellable_orders(*e.ctx, std::nullopt, &unverif);
        bool found_today = false;
        for (const auto& c : cands) {
            if (c.id == "ord-nr-t") found_today = true;
        }
        CHECK(found_today);

        // R11-24 + R12-16 + R12-22: adopt WORKING order under cancel request with local transport refusal ->
        // cancel_dispatched=false (branch genuinely exercised!); positive control with Dispatched -> true!
        auto o_ad = mk_ord13(e, "ord-ad-src", "", "AMD", Action::Buy, 4, "100.00", OrderStatus::Unknown);
        o_ad.user_cancel_requested = true;
        e.ledger->save_order(o_ad);
        auto st_ad = mk_fill13("AD-WORK", "AMD", Action::Buy, 4, 0, nullptr, TradeStatus::Submitted, false, false);
        st_ad.order_datetime_ms = ny("2026-12-15", 10, 0);
        e.mock->statuses["AD-WORK"] = st_ad;
        e.mock->cancel_result = {false, "local hint refused"};
        e.mock->cancel_dispatch_override = CancelDispatchState::Unsent;
        const std::int64_t cc_ad0 = e.mock->cancel_calls;
        engine::ReviewRequest areq;
        areq.order_id = "ord-ad-src";
        areq.action = engine::ReviewAction::AdoptBrokerOrder;
        areq.broker_order_id = "AD-WORK";
        const auto ares = engine::resolve_review_order(*e.ctx, areq);
        CHECK(e.mock->cancel_calls == cc_ad0 + 1);
        CHECK_FALSE(ares.value("cancel_dispatched", true));

        auto o_ad2 = mk_ord13(e, "ord-ad-src2", "", "AMD", Action::Buy, 4, "100.00", OrderStatus::Unknown);
        o_ad2.user_cancel_requested = true;
        e.ledger->save_order(o_ad2);
        auto st_ad2 = st_ad; st_ad2.broker_order_id = "AD-WORK2";
        e.mock->statuses["AD-WORK2"] = st_ad2;
        e.mock->cancel_result = {true, "cancel sent"};
        e.mock->cancel_dispatch_override = CancelDispatchState::Dispatched;
        engine::ReviewRequest areq2;
        areq2.order_id = "ord-ad-src2";
        areq2.action = engine::ReviewAction::AdoptBrokerOrder;
        areq2.broker_order_id = "AD-WORK2";
        const auto ares2 = engine::resolve_review_order(*e.ctx, areq2);
        CHECK(ares2.value("cancel_dispatched", false));
        e.mock->cancel_dispatch_override.reset();
    }
}

TEST_CASE("W13-E4: R11-20 strict v3 reversal rejects dup fill IDs, missing money fields, sum mismatch, missing KV; NEW-R11-P3-4 no v3+ jargon") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
    zero_us_fees13(e);
    seed_cash13(e, "10000.00");
    (void)mk_ord13(e, "ord-rev20", "B-REV20", "NVDA", Action::Buy, 10, "100.00", OrderStatus::Submitted);
    // Book two partial fills F1 (4 sh) and F2 (6 sh) so order has 2 distinct order_fills rows!
    auto u1 = mk_fill13("B-REV20", "NVDA", Action::Buy, 10, 4, "100.00", TradeStatus::PartiallyFilled, false, false);
    u1.deals_qty = Shares::of(4);
    u1.exact_cum_gross = money("400.00");
    u1.exact_cum_value = money("400.00");
    REQUIRE(engine::process_single_order_update(*e.ctx, u1).has_value());
    auto u2 = mk_fill13("B-REV20", "NVDA", Action::Buy, 10, 8, "100.00", TradeStatus::PartiallyFilled, false, false);
    u2.deals_qty = Shares::of(8);
    u2.exact_cum_gross = money("800.00");
    u2.exact_cum_value = money("800.00");
    REQUIRE(engine::process_single_order_update(*e.ctx, u2).has_value());
    auto o_q = *e.ledger->get_order_by_id("ord-rev20");
    o_q.status = OrderStatus::NeedsReview;
    e.ledger->save_order(o_q);

    engine::ReviewRequest req;
    req.order_id = "ord-rev20";
    req.action = engine::ReviewAction::MarkFilled;
    req.fill_price = px("100.00");
    (void)engine::resolve_review_order(*e.ctx, req);
    const auto o_after = e.ledger->get_order_by_id("ord-rev20");
    REQUIRE(o_after.has_value());
    REQUIRE(o_after->manual_fill_snapshot_json.has_value());
    const auto good_snap = engine::Json::parse(*o_after->manual_fill_snapshot_json);
    REQUIRE(good_snap.contains("pre_order_fills"));
    REQUIRE(good_snap["pre_order_fills"].size() == 2U);

    const auto set_snap = [&](const engine::Json& j) {
        auto cur = *e.ledger->get_order_by_id("ord-rev20");
        cur.manual_fill_snapshot_json = j.dump();
        e.ledger->save_order(cur);
    };
    const auto expect_reject_clean_msg = [&]() {
        try {
            (void)engine::reverse_manual_fill(*e.ctx, "ord-rev20", "test", engine::review_revision(*e.ctx->db().get_order_by_id("ord-rev20")));
            FAIL("expected EngineError on corrupt snapshot");
        } catch (const engine::EngineError& ex) {
            const std::string msg(ex.what());
            CHECK(msg.find("v3+") == std::string::npos);  // NEW-R11-P3-4: zero internal jargon!
        }
    };

    // 1. Duplicate fill ID [F1, F1] with matching qty total (4+4=8) MUST reject!
    {
        auto bad = good_snap;
        bad["pre_order_fills"][1]["id"] = bad["pre_order_fills"][0]["id"];
        set_snap(bad);
        expect_reject_clean_msg();
    }
    // 2. Missing explicit monetary field (notional_usd removed) MUST reject!
    {
        auto bad = good_snap;
        bad["pre_order_fills"][0].erase("notional_usd");
        set_snap(bad);
        expect_reject_clean_msg();
    }
    // 3. Monetary sum mismatch against pre_order.notional_usd MUST reject!
    {
        auto bad = good_snap;
        bad["pre_order_fills"][0]["notional_usd"] = 123.0;
        set_snap(bad);
        expect_reject_clean_msg();
    }
    // 4. Empty pre_kv missing required deals_gross_pending:<oid> key MUST reject!
    {
        auto bad = good_snap;
        bad["pre_kv"] = engine::Json::object();
        set_snap(bad);
        expect_reject_clean_msg();
    }
    // 5. Non-string/non-null pre_kv value (integer 42) MUST reject!
    {
        auto bad = good_snap;
        bad["pre_kv"]["deals_gross_pending:ord-rev20"] = 42;
        set_snap(bad);
        expect_reject_clean_msg();
    }
    // 6. Restoring valid v3 snapshot succeeds cleanly!
    set_snap(good_snap);
    const auto rev = engine::reverse_manual_fill(*e.ctx, "ord-rev20", "恢復正常撤回", engine::review_revision(*e.ctx->db().get_order_by_id("ord-rev20")));
    CHECK(rev["order"]["status"] == "needs_review");
    CHECK(e.ledger->get_order_by_id("ord-rev20")->filled_quantity == Shares::of(8));
}

}  // TEST_SUITE
