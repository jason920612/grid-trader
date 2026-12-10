// Stage 2.3 Quantitative Historical-K-Bar + ATR(14) Classic Spot Grid AI Recommender + Bank-Audit P1/P2 regressions.
#include "engine/bot_lifecycle.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/classic_grid.hpp"
#include "engine/classic_grid_ai.hpp"
#include "engine/classic_grid_edit.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/order_updates.hpp"
#include "engine/position_protections.hpp"
#include "engine/trailing_exit.hpp"
#include "engine/tw_resting.hpp"
#include "m4a_support.hpp"
#include "m4c_api_support.hpp"
#include "storage/codec_bot.hpp"

#include <doctest/doctest.h>

#include <cstdint>
#include <string>
#include <vector>

namespace {

using namespace gt;
using core::BrokerType;
using core::Money;
using core::Px;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::tpe;
using m4capi::Json;

// Deterministic oscillating daily bars in exact integer arithmetic (zero floats needed).
std::vector<storage::KBar> make_osc_bars(std::int64_t center_cents, std::int64_t amp_cents,
                                         std::int64_t intraday_half_cents, int count, int period = 10) {
    // 10-step triangle wave in [-100, +100] percent of amplitude
    const std::int64_t wave[10] = {0, 40, 80, 100, 60, 0, -40, -80, -100, -60};
    std::vector<storage::KBar> bars;
    bars.reserve(static_cast<std::size_t>(count));
    std::int64_t prev_c = center_cents;
    for (int i = 0; i < count; ++i) {
        const int idx = (i % period) * 10 / period;
        const std::int64_t c = center_cents + (amp_cents * wave[idx % 10]) / 100;
        const std::int64_t o = prev_c;
        const std::int64_t hi = std::max(o, c) + intraday_half_cents;
        const std::int64_t lo = std::max<std::int64_t>(100, std::min(o, c) - intraday_half_cents);
        storage::KBar b;
        const int day_num = i + 1;
        b.time = "2026-" + std::string(day_num < 10 ? "0" : "") + std::to_string((day_num / 28) + 1) + "-" +
                 std::string(((day_num % 28) + 1) < 10 ? "0" : "") + std::to_string((day_num % 28) + 1);
        b.open = Px::from_raw(o * 100);
        b.high = Px::from_raw(hi * 100);
        b.low = Px::from_raw(lo * 100);
        b.close = Px::from_raw(c * 100);
        b.volume = 1'000'000;
        bars.push_back(b);
        prev_c = c;
    }
    return bars;
}

}  // namespace

TEST_SUITE("stage2_3_classic_grid_ai") {
    TEST_CASE("Low-vol vs high-vol stocks select narrow Arithmetic vs wide Geometric ranges with positive net profit") {
        m4a::Env e(BrokerType::Paper, ny("2026-12-10", 11, 0), true);
        e.set_cash(money("50000"));
        e.md->set_override("KO", px("100"));
        e.md->set_override("NVDA", px("100"));

        const auto low_vol_bars = make_osc_bars(10000, 350, 80, 75, 10);    // ~$96.5..$103.5
        const auto high_vol_bars = make_osc_bars(10000, 2200, 450, 75, 10);  // ~$78..$122

        engine::ClassicGridAiParams req_lo;
        req_lo.symbol = "KO";
        req_lo.horizon_days = 60;
        req_lo.budget_usd = money("10000");
        req_lo.current_price = px("100");
        const auto res_lo = engine::recommend_classic_grid(*e.ctx, req_lo, low_vol_bars, "yahoo");

        engine::ClassicGridAiParams req_hi = req_lo;
        req_hi.symbol = "NVDA";
        const auto res_hi = engine::recommend_classic_grid(*e.ctx, req_hi, high_vol_bars, "yahoo");

        CHECK_FALSE(res_lo["fallback_used"].get<bool>());
        CHECK_FALSE(res_hi["fallback_used"].get<bool>());
        CHECK(res_lo["grid_mode"] == "arithmetic");
        CHECK(res_hi["grid_mode"] == "geometric");
        CHECK(res_hi["range_width_pct"].get<double>() > res_lo["range_width_pct"].get<double>());
        CHECK(res_hi["atr_14_pct"].get<double>() > res_lo["atr_14_pct"].get<double>());
        CHECK(res_lo["lower_price"].get<double>() < 100.0);
        CHECK(res_lo["upper_price"].get<double>() > 100.0);
        CHECK(res_hi["lower_price"].get<double>() < 100.0);
        CHECK(res_hi["upper_price"].get<double>() > 100.0);
        CHECK(res_lo["plan"]["min_profit_pct"].get<double>() > 0.0);
        CHECK(res_hi["plan"]["min_profit_pct"].get<double>() > 0.0);
        CHECK(res_lo["plan"]["per_grid_shares"].get<std::int64_t>() >= 1);
        CHECK(res_hi["plan"]["per_grid_shares"].get<std::int64_t>() >= 1);
    }

    TEST_CASE("Tight budget auto-reduces grid_count so per_grid_shares >= 1 and required_budget <= budget_usd") {
        m4a::Env e(BrokerType::Paper, ny("2026-12-10", 11, 0), true);
        e.set_cash(money("50000"));
        e.md->set_override("QQQM", px("200"));
        const auto bars = make_osc_bars(20000, 1800, 350, 75, 10);  // $200 ± $18

        engine::ClassicGridAiParams tight;
        tight.symbol = "QQQM";
        tight.horizon_days = 60;
        tight.budget_usd = money("1200");  // can afford at most ~5-6 grids of 1 share
        tight.current_price = px("200");
        const auto res = engine::recommend_classic_grid(*e.ctx, tight, bars, "yahoo");

        CHECK(res["grid_count"].get<std::int64_t>() >= 2);
        CHECK(res["grid_count"].get<std::int64_t>() <= 6);
        CHECK(res["plan"]["per_grid_shares"].get<std::int64_t>() >= 1);
        CHECK(res["plan"]["required_budget_usd"].get<double>() <= 1200.0);
        CHECK(res["plan"]["min_profit_pct"].get<double>() > 0.0);

        // Ultra-tiny budget (< 2 shares) still succeeds without throwing and emits a clear warning.
        engine::ClassicGridAiParams tiny = tight;
        tiny.budget_usd = money("50");
        const auto res_tiny = engine::recommend_classic_grid(*e.ctx, tiny, bars, "yahoo");
        CHECK(res_tiny["grid_count"].get<std::int64_t>() == 2);
        CHECK(res_tiny["plan"]["per_grid_shares"].get<std::int64_t>() == 0);
        CHECK_FALSE(res_tiny["plan"]["warnings"].empty());
    }

    TEST_CASE("TW market 0.3% securities tax + tick ladder yields positive net profit and valid suggested risk prices") {
        m4a::Env e(BrokerType::PaperTw, tpe("2026-12-10", 10, 0), true);
        e.set_cash(money("500000"));
        e.md->set_override("2330", px("1000"));
        const auto bars = make_osc_bars(100000, 8000, 1500, 75, 10);  // NT$1000 ± NT$80

        engine::ClassicGridAiParams req;
        req.symbol = "2330";
        req.horizon_days = 60;
        req.budget_usd = money("100000");
        req.current_price = px("1000");
        const auto res = engine::recommend_classic_grid(*e.ctx, req, bars, "yahoo");

        CHECK_FALSE(res["fallback_used"].get<bool>());
        CHECK(res["plan"]["min_profit_pct"].get<double>() > 0.0);
        CHECK(res["plan"]["per_grid_shares"].get<std::int64_t>() >= 1);
        const double lo = res["lower_price"].get<double>();
        const double hi = res["upper_price"].get<double>();
        REQUIRE(res["suggested_stop_loss_price"].is_number());
        REQUIRE(res["suggested_trailing_up_cap_price"].is_number());
        CHECK(res["suggested_stop_loss_price"].get<double>() > 0.0);
        CHECK(res["suggested_stop_loss_price"].get<double>() < lo);
        CHECK(res["suggested_trailing_up_cap_price"].get<double>() > hi);
    }

    TEST_CASE("Sparse history (< 15 bars) triggers graceful horizon-aware fallback without throwing") {
        m4a::Env e(BrokerType::Paper, ny("2026-12-10", 11, 0), true);
        e.set_cash(money("20000"));
        e.md->set_override("AAPL", px("200"));
        const auto sparse = make_osc_bars(20000, 500, 200, 5, 5);

        engine::ClassicGridAiParams r30;
        r30.symbol = "AAPL";
        r30.horizon_days = 30;
        r30.budget_usd = money("5000");
        r30.current_price = px("200");
        const auto j30 = engine::recommend_classic_grid(*e.ctx, r30, sparse, "unavailable");

        engine::ClassicGridAiParams r120 = r30;
        r120.horizon_days = 120;
        const auto j120 = engine::recommend_classic_grid(*e.ctx, r120, sparse, "unavailable");

        CHECK(j30["fallback_used"].get<bool>());
        CHECK(j120["fallback_used"].get<bool>());
        CHECK(j30["backtest_days"].get<std::int64_t>() == 0);
        CHECK(j120["range_width_pct"].get<double>() > j30["range_width_pct"].get<double>());
        CHECK(j30["plan"]["min_profit_pct"].get<double>() > 0.0);
        CHECK(j120["plan"]["min_profit_pct"].get<double>() > 0.0);
    }

    TEST_CASE("Conservative daily OHLC backtest counts realistic arbitrage cycles and non-negative drawdown") {
        m4a::Env e(BrokerType::Paper, ny("2026-12-10", 11, 0), true);
        e.set_cash(money("50000"));
        e.md->set_override("NVDA", px("150"));
        const auto bars = make_osc_bars(15000, 1800, 350, 80, 10);  // 8 complete oscillation waves

        engine::ClassicGridAiParams req;
        req.symbol = "NVDA";
        req.horizon_days = 60;
        req.budget_usd = money("15000");
        req.current_price = px("150");
        const auto res = engine::recommend_classic_grid(*e.ctx, req, bars, "yahoo");

        CHECK(res["backtest_days"].get<std::int64_t>() == 60);
        CHECK(res["backtest_arbitrage_count"].get<std::int64_t>() >= 5);
        CHECK(res["backtest_grid_profit_usd"].get<double>() > 0.0);
        CHECK(res["backtest_grid_apr_pct"].get<double>() > 0.0);
        CHECK(res["max_drawdown_pct"].get<double>() >= 0.0);
        CHECK(res["in_range_days_pct"].get<double>() >= 70.0);
        CHECK_FALSE(res["disclaimer"].get<std::string>().empty());
    }

    TEST_CASE("Live account ignores untrusted client current_price hint") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-10", 11, 0), false);
        e.set_cash(money("50000"));
        e.mock->quotes["NVDA"] = px("150");
        const auto bars = make_osc_bars(15000, 1200, 250, 75, 10);  // real closes around $150

        engine::ClassicGridAiParams req;
        req.symbol = "NVDA";
        req.horizon_days = 60;
        req.budget_usd = money("5000");
        req.current_price = px("9999");  // spoofed client hint MUST be ignored on live!
        const auto res = engine::recommend_classic_grid(*e.ctx, req, bars, "yahoo");

        CHECK(res["reference_price"].get<double>() < 300.0);
        CHECK(res["upper_price"].get<double>() < 500.0);
    }

    TEST_CASE("HTTP POST /api/bots/classic-grid/ai-recommend validates inputs and stays strictly read-only") {
        m4capi::Rig rig;

        // Valid US Paper requests across all 3 horizons
        for (const int h : {30, 60, 120}) {
            const auto r = rig.post("/api/bots/classic-grid/ai-recommend",
                                    Json{{"symbol", "QQQM"}, {"horizon_days", h}, {"budget_usd", 2000}}, "paper");
            REQUIRE(r.status == 200);
            CHECK(r.json["symbol"] == "QQQM");
            CHECK(r.json["horizon_days"] == h);
            CHECK(r.json["lower_price"].get<double>() < r.json["upper_price"].get<double>());
            CHECK(r.json["grid_count"].get<std::int64_t>() >= 2);
            CHECK(r.json["plan"]["min_profit_pct"].get<double>() > 0.0);
        }

        // Valid TW Paper request
        const auto tw = rig.post("/api/bots/classic-grid/ai-recommend",
                                 Json{{"symbol", "2330"}, {"horizon_days", 60}, {"budget_usd", 100000}}, "paper_tw");
        REQUIRE(tw.status == 200);
        CHECK(tw.json["symbol"] == "2330");
        CHECK(tw.json["plan"]["min_profit_pct"].get<double>() > 0.0);

        // Invalid horizon / zero budget -> 422 (schema validation); cross-market symbol -> 400 (business rule)
        CHECK(rig.post("/api/bots/classic-grid/ai-recommend",
                       Json{{"symbol", "QQQM"}, {"horizon_days", 45}, {"budget_usd", 2000}}, "paper")
                  .status == 422);
        CHECK(rig.post("/api/bots/classic-grid/ai-recommend",
                       Json{{"symbol", "2330"}, {"horizon_days", 60}, {"budget_usd", 2000}}, "paper")
                  .status == 400);
        CHECK(rig.post("/api/bots/classic-grid/ai-recommend",
                       Json{{"symbol", "QQQM"}, {"horizon_days", 60}, {"budget_usd", 0}}, "paper")
                  .status == 422);

        // Strictly read-only: zero bots or orders created
        const auto dash = rig.call("GET", "/api/dashboard", {}, "paper");
        REQUIRE(dash.status == 200);
        CHECK(dash.json["bots"].empty());
    }

    TEST_CASE("Audit P1-1: TW 08:30 resting TP & carryover exit fail closed when corp action unverified or TP < limit_down") {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-10", 8, 35), false);
        e.set_cash(money("500000"));
        e.mock->limits = {px("90"), px("110")};
        e.mock->quotes["2330"] = px("100");
        // Unscaled TP (58) below today's limit-down (90) must NEVER clamp up to limit-down!
        CHECK_FALSE(engine::tw_resting_price(*e.ctx, "2330", px("58"), core::Action::Sell).has_value());
        CHECK(engine::tw_resting_price(*e.ctx, "2330", px("95"), core::Action::Sell) == std::optional<Px>(px("95")));

        // Seed a holding WideGrid bot with TP1=95 and Tier-3 Exiting carryover stop_line=95
        storage::BotConfig b;
        b.id = "bot-p1-1";
        b.name = "2330 寬網格";
        b.symbol = "2330";
        b.strategy_type = storage::StrategyType::WideGrid;
        b.broker_mode = BrokerType::ShioajiTwLive;
        b.status = core::BotStatus::Holding;
        b.budget_usd = money("200000");
        b.total_shares = core::Shares::of(1000);
        b.avg_cost = px("85");
        b.total_cost_basis = money("85000");
        b.reference_high = px("100");
        storage::TakeProfitTierState t1, t2, t3;
        t1.tier = 1; t1.planned_shares = core::Shares::of(300); t1.target_price = px("95"); t1.status = core::TierStatus::Waiting;
        t2.tier = 2; t2.planned_shares = core::Shares::of(300); t2.target_price = px("105"); t2.status = core::TierStatus::Waiting;
        t3.tier = 3; t3.planned_shares = core::Shares::of(400); t3.exit_active = true; t3.status = core::TierStatus::Exiting;
        b.trailing_high_price = px("105");
        b.tp_tiers = {t1, t2, t3};
        b.trailing_stop_pct = core::Ratio::from_units(9);
        (void)e.ledger->save_bot(b, e.ctx->now_iso());

        // Mark corp_action_pending_verify for today -> BOTH place_tw_resting_tps and tw_preopen_exit_carryover MUST block!
        e.ledger->set_kv("corp_action_pending_verify:2330", "2026-12-10", e.ctx->now_iso());
        const auto sess = e.ctx->session();
        CHECK(engine::place_tw_resting_tps(*e.ctx, *e.gw, b.id, sess).empty());
        CHECK(engine::tw_preopen_exit_carryover(*e.ctx, *e.gw, b.id, sess).empty());
        CHECK(e.mock->placed.empty());
    }

    TEST_CASE("Audit P1-2: Position protection caps desired_sell_shares & target_shares by held after partial manual sell") {
        m4a::Env e(BrokerType::PaperTw, tpe("2026-12-10", 10, 0), true);
        e.set_cash(money("500000"));
        e.md->set_override("2330", px("1000"));

        // Hold 400 shares (200 prior-day free + 200 today T+0 locked) while plan.base_shares = 1000 (after partial manual sell)
        storage::ManualPosition mp;
        mp.symbol = "2330";
        mp.shares = core::Shares::of(400);
        mp.avg_cost = px("950");
        mp.total_cost_basis = money("380000");
        e.ledger->save_manual_position(mp, e.ctx->now_iso());
        // Record a filled today-buy order of 200 shares so 200 shares are T+0 locked
        storage::OrderRecord today_buy;
        today_buy.id = "ord-today-t0";
        today_buy.symbol = "2330";
        today_buy.action = core::Action::Buy;
        today_buy.leg_type = storage::LegType::Spot;
        today_buy.quantity = core::Shares::of(200);
        today_buy.filled_quantity = core::Shares::of(200);
        today_buy.limit_price = px("980");
        today_buy.fill_price = px("980");
        today_buy.broker_order_id = "BRK-TODAY-T0";
        today_buy.status = core::OrderStatus::Filled;
        today_buy.submitted_et_date = "2026-12-10";
        today_buy.created_at = e.ctx->now_iso();
        today_buy.updated_at = e.ctx->now_iso();
        e.ledger->save_order(today_buy);
        storage::OrderFill f;
        f.id = "fill-today-t0";
        f.order_id = today_buy.id;
        f.broker_order_id = today_buy.broker_order_id;
        f.symbol = "2330";
        f.action = "BUY";
        f.delta_qty = core::Shares::of(200);
        f.cum_filled_qty = core::Shares::of(200);
        f.fill_price = px("980");
        f.notional_usd = engine::notional_4dp(px("980"), core::Shares::of(200));
        f.fee_usd = money("150");
        f.created_at = e.ctx->now_iso();
        REQUIRE(e.ledger->record_order_fill(f));

        engine::PositionProtectionPlan plan;
        plan.symbol = "2330";
        plan.base_shares = core::Shares::of(1000);
        engine::PositionProtectionRule r;
        r.id = "rule-tp1";
        r.label = "TP1";
        r.kind = engine::ProtectionKind::TakeProfit;
        r.qty_mode = engine::ProtectionQtyMode::Percent;
        r.qty_pct = core::Ratio::from_units(50);  // 50% of 1000 = 500 > held (400)
        r.trigger_price = px("990");
        r.status = engine::ProtectionStatus::Active;
        plan.rules.push_back(r);
        e.ledger->set_kv(std::string(engine::kPositionProtectionKvPrefix) + "2330", engine::encode_protection_plan(plan).dump(), e.ctx->now_iso());

        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "2330");
        const auto after = engine::get_position_protection(*e.ctx, "2330");
        REQUIRE(after.has_value());
        REQUIRE(after->rules.size() == 1U);
        // target_shares MUST be capped at 400 (actual held), NEVER 500!
        CHECK(after->rules[0].target_shares == core::Shares::of(400));
        // Rule stays Triggered tracking the 200-share next-day T+0 comp (NEVER bounces back to Active!)
        CHECK(after->rules[0].status == engine::ProtectionStatus::Triggered);
        REQUIRE(after->rules[0].linked_comp_id.has_value());
        const auto comp = e.ledger->get_compensation_order(*after->rules[0].linked_comp_id);
        REQUIRE(comp.has_value());
        CHECK(comp->quantity == core::Shares::of(200));
    }

    TEST_CASE("Audit P1-3: SL partial fill during OCO TP cancel resumes immediately with zero 60s cooldown") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-10", 11, 0), false);
        e.set_cash(money("50000"));
        e.mock->quotes["NVDA"] = px("90");

        storage::ManualPosition mp;
        mp.symbol = "NVDA";
        mp.shares = core::Shares::of(100);
        mp.avg_cost = px("100");
        mp.total_cost_basis = money("10000");
        e.ledger->save_manual_position(mp, e.ctx->now_iso());

        // Resting TP1 order locking 50 shares
        storage::OrderRecord tp_ord;
        tp_ord.id = "ord-tp1-live";
        tp_ord.broker_order_id = "BRK-TP1";
        tp_ord.symbol = "NVDA";
        tp_ord.action = core::Action::Sell;
        tp_ord.leg_type = storage::LegType::Spot;
        tp_ord.quantity = core::Shares::of(50);
        tp_ord.limit_price = px("120");
        tp_ord.status = core::OrderStatus::Submitted;
        tp_ord.created_at = e.ctx->now_iso();
        e.ledger->save_order(tp_ord);

        engine::PositionProtectionPlan plan;
        plan.symbol = "NVDA";
        plan.base_shares = core::Shares::of(100);
        engine::PositionProtectionRule tp;
        tp.id = "rule-tp";
        tp.label = "TP1";
        tp.kind = engine::ProtectionKind::TakeProfit;
        tp.qty_mode = engine::ProtectionQtyMode::Shares;
        tp.qty_shares = core::Shares::of(50);
        tp.trigger_price = px("120");
        tp.status = engine::ProtectionStatus::Triggered;
        tp.target_shares = core::Shares::of(50);
        tp.linked_order_ids = {"ord-tp1-live"};
        engine::PositionProtectionRule sl;
        sl.id = "rule-sl";
        sl.label = "SL";
        sl.kind = engine::ProtectionKind::StopLoss;
        sl.qty_mode = engine::ProtectionQtyMode::Percent;
        sl.qty_pct = core::Ratio::from_units(100);
        sl.trigger_price = px("95");
        sl.status = engine::ProtectionStatus::Active;
        plan.rules = {tp, sl};
        e.ledger->set_kv(std::string(engine::kPositionProtectionKvPrefix) + "NVDA", engine::encode_protection_plan(plan).dump(), e.ctx->now_iso());

        // Mock SL first 50-share fill immediately while TP1 stays CancelPending
        e.mock->results.push_back(m4a::result(broker::OrderOutcome::Filled, "BRK-SL1", "filled",
                                              broker::BrokerErrorCode::None, px("90")));
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "NVDA");
        CHECK(e.mock->cancel_calls == 1);  // OCO cancelled TP1
        REQUIRE(e.mock->placed.size() == 1U);
        CHECK(e.mock->placed[0].quantity == core::Shares::of(50));

        const auto mid = engine::get_position_protection(*e.ctx, "NVDA");
        REQUIRE(mid.has_value());
        CHECK(mid->rules[1].status == engine::ProtectionStatus::Active);
        // P1-3: SL MUST NOT be locked in a 60s retry cooldown after partial fill!
        CHECK_FALSE(mid->rules[1].next_retry_at.has_value());

        // Broker confirms TP1 cancel 1 second later -> next tick immediately sells remaining 50 shares!
        e.clock.advance_ms(1000);
        auto tp_upd = e.ledger->get_order_by_id("ord-tp1-live");
        REQUIRE(tp_upd.has_value());
        tp_upd->status = core::OrderStatus::Cancelled;
        e.ledger->save_order(*tp_upd);
        (void)engine::reconcile_position_protections(*e.ctx, "NVDA");
        e.mock->results.push_back(m4a::result(broker::OrderOutcome::Filled, "BRK-SL2", "filled",
                                              broker::BrokerErrorCode::None, px("89")));
        (void)engine::evaluate_position_protections(*e.ctx, *e.gw, "NVDA");
        REQUIRE(e.mock->placed.size() == 2U);
        CHECK(e.mock->placed[1].quantity == core::Shares::of(50));
    }

    TEST_CASE("Audit P1-4 & P2-3: ClassicGrid surfaces initial_order_unknown and blocks creation while kill_switch active") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-10", 11, 0), false);
        e.set_cash(money("50000"));
        e.mock->quotes["NVDA"] = px("120");

        // P2-3: Kill switch active MUST block both create_classic_grid_bot and create_bot!
        e.settings.kill_switch = true;
        engine::ClassicGridParams cg_req;
        cg_req.symbol = "NVDA";
        cg_req.lower_price = px("100");
        cg_req.upper_price = px("140");
        cg_req.grid_count = 4;
        cg_req.budget_usd = money("10000");
        cg_req.idempotency_key = "cg-kill-block";
        CHECK_THROWS_AS(engine::create_classic_grid_bot(*e.ctx, *e.gw, cg_req), engine::EngineError);

        engine::CreateBotRequest wg_req;
        wg_req.symbol = "NVDA";
        wg_req.budget_usd = money("5000");
        wg_req.tranche_weights = {core::Ratio::from_units(100)};
        wg_req.buy_drops_pct = {core::Ratio::from_units(0)};
        wg_req.tp1_pct = core::Ratio::from_units(10);
        wg_req.tp2_pct = core::Ratio::from_units(20);
        wg_req.trailing_stop_pct = core::Ratio::from_units(8);
        wg_req.idempotency_key = "wg-kill-block";
        CHECK_THROWS_AS(engine::create_bot(*e.ctx, *e.gw, wg_req), engine::EngineError);

        // P1-4: Release kill switch and inject broker Unknown timeout on initial buy -> must return initial_order_unknown=true!
        e.settings.kill_switch = false;
        e.mock->results.push_back(m4a::result(broker::OrderOutcome::Unknown, "", "timeout",
                                              broker::BrokerErrorCode::None));
        cg_req.idempotency_key = "cg-unk-test";
        const auto created = engine::create_classic_grid_bot(*e.ctx, *e.gw, cg_req);
        CHECK(created.value("initial_order_unknown", false));
        CHECK(created.value("unknown", false));
        CHECK_FALSE(created.value("message", std::string()).empty());
    }

    TEST_CASE("Audit P2-4: AI backtest respects downward-cross in pure dip-buy mode & discards divergent KbarStore cache") {
        m4a::Env e(BrokerType::Paper, ny("2026-12-10", 11, 0), true);
        e.set_cash(money("50000"));
        e.md->set_override("QQQM", px("200"));

        // Stale KbarStore cache around $50 vs live $200 (>50% divergence) -> must discard cache and set fallback_used=true
        const auto stale_bars = make_osc_bars(5000, 300, 50, 60, 10);
        engine::ClassicGridAiParams req;
        req.symbol = "QQQM";
        req.horizon_days = 60;
        req.budget_usd = money("5000");
        req.current_price = px("200");
        const auto res = engine::recommend_classic_grid(*e.ctx, req, stale_bars, "cache");
        CHECK(res["fallback_used"].get<bool>());
        CHECK(res["lower_price"].get<double>() > 120.0);
        CHECK(res["upper_price"].get<double>() > 200.0);

        // Pure dip-buy on monotonic slight rally from start_px=100 -> 105 (never dips below any grid level) -> 0 arbitrage!
        e.md->set_override("KO", px("105"));
        std::vector<storage::KBar> mono;
        for (int i = 0; i < 30; ++i) {
            storage::KBar b;
            b.time = "2026-11-" + std::string(i + 1 < 10 ? "0" : "") + std::to_string(i + 1);
            const std::int64_t p = 10000 + i * 15;  // $100.00 -> $104.35 monotonic up
            b.open = Px::from_raw(p * 100);
            b.low = Px::from_raw(p * 100);
            b.high = Px::from_raw((p + 15) * 100);
            b.close = Px::from_raw((p + 15) * 100);
            b.volume = 100000;
            mono.push_back(b);
        }
        engine::ClassicGridAiParams dip_req;
        dip_req.symbol = "KO";
        dip_req.horizon_days = 30;
        dip_req.budget_usd = money("5000");
        dip_req.initial_buy_enabled = false;
        dip_req.current_price = px("105");
        const auto dip_res = engine::recommend_classic_grid(*e.ctx, dip_req, mono, "yahoo");
        CHECK(dip_res["backtest_arbitrage_count"].get<std::int64_t>() == 0);
    }

    TEST_CASE("US & TW live cash sync directly computes post-settlement cash without blocking normal T+1/T+2 settlements") {
        // 1) Exact US live regression: bought 19 SPCX ($2,459.05) on 2026-12-08 (prefunded),
        //    deposited +$7,007.41 on 2026-12-09 NY -> balance = buying_power = $7,178.58.
        //    Must NOT subtract $2,459.05 again AND sync_broker_balance_to_pools MUST succeed directly!
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-09", 22, 20), false);
            e.mock->live_balance_check = true;
            e.set_cash(money("171.17"));
            storage::OrderFill spcx;
            spcx.id = "fill-spcx-dec08";
            spcx.order_id = "ord-spcx-dec08";
            spcx.broker_order_id = "brk-spcx-dec08";
            spcx.symbol = "SPCX";
            spcx.action = "BUY";
            spcx.delta_qty = core::Shares::of(19);
            spcx.cum_filled_qty = core::Shares::of(19);
            spcx.fill_price = px("129.32");
            spcx.notional_usd = money("2457.08");
            spcx.fee_usd = money("1.97");
            spcx.created_at = "2026-12-08T14:32:01Z";
            REQUIRE(e.ledger->record_order_fill(spcx));

            broker::BrokerAccountBalance bal;
            bal.currency = "USD";
            bal.available_cash = money("7178.58");
            bal.total_cash = money("7178.58");
            bal.settlement_verified = true;
            bal.buy_settlements_prefunded = true;
            e.mock->balance = bal;

            const auto rep = engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0);
            CHECK(rep.status == "mismatch");
            REQUIRE(rep.adjusted_diff.has_value());
            CHECK(*rep.adjusted_diff == money("7007.41"));
            const auto wd = engine::compute_safe_withdrawable(*e.ctx);
            CHECK(wd["safe_withdrawable_usd"].get<double>() == doctest::Approx(7178.58));

            const auto synced = engine::sync_broker_balance_to_pools(*e.ctx);
            CHECK(synced["ok"].get<bool>());
            CHECK(e.ctx->pools().broker_cash_usd == money("7178.58"));
            const auto after = engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0);
            CHECK(after.status == "matched");
        }

        // 2) D01-P1-01 Scenario A (payable > receivable): total=$10,000, avail=$9,500, pay=$2,000, recv=$1,500
        //    -> settled=$9,500 (auto_sync NEVER inflates to $11,000), safe_withdrawable=$8,000, deficit=$1,500 caught!
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-09", 15, 0), false);
            e.mock->live_balance_check = true;
            e.set_cash(money("5000"));
            e.settings.auto_sync_broker_cash = true;

            broker::BrokerAccountBalance bal;
            bal.currency = "USD";
            bal.total_cash = money("10000");
            bal.available_cash = money("9500");
            bal.pending_payable = money("2000");
            bal.pending_receivable = money("1500");
            bal.pending_settlement = money("-500");
            bal.settlement_verified = true;
            bal.buy_settlements_prefunded = true;
            e.mock->balance = bal;

            const auto res = engine::apply_verified_balance_sync(*e.ctx, bal, std::nullopt, true, true);
            CHECK(res["ok"].get<bool>());
            CHECK(e.ctx->pools().broker_cash_usd == money("9500"));
            const auto rep = engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0);
            CHECK(rep.status == "matched");
            CHECK(e.ctx->pools().broker_cash_usd == money("9500"));  // auto_sync MUST NOT inflate to $11,000!
            const auto wd = engine::compute_safe_withdrawable(*e.ctx, true);
            CHECK(wd["broker_verified"].get<bool>());
            CHECK(wd["safe_withdrawable_usd"].get<double>() == doctest::Approx(8000.0));  // $10,000 - $2,000 payable

            // Real external withdrawal of $1,500 (local=$11,000 vs net=$9,500) -> CashMismatch + ack succeeds!
            e.settings.auto_sync_broker_cash = false;
            e.set_cash(money("11000"));
            engine::invalidate_live_balance_cache(*e.ctx);
            const auto g = engine::evaluate_buy_cash_gate(*e.ctx, money("100"));
            CHECK_FALSE(g.allowed);
            CHECK(g.block_code == engine::BlockCode::CashMismatch);
            const auto ack = engine::acknowledge_cash_deficit(*e.ctx, "轉出銀行生活費", true, "idem-p101-a");
            CHECK(ack["ok"].get<bool>());
            CHECK(e.ctx->pools().broker_cash_usd == money("9500"));
        }

        // 2b) D01-P1-01 Scenario B (receivable > payable) & Scenario C (payable == receivable)
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-09", 15, 0), false);
            e.mock->live_balance_check = true;
            e.set_cash(money("5000"));
            broker::BrokerAccountBalance bal;
            bal.currency = "USD";
            bal.total_cash = money("10000");
            bal.available_cash = money("10500");
            bal.pending_payable = money("2000");
            bal.pending_receivable = money("2500");
            bal.pending_settlement = money("500");
            bal.settlement_verified = true;
            bal.buy_settlements_prefunded = true;
            e.mock->balance = bal;

            const auto res = engine::apply_verified_balance_sync(*e.ctx, bal, std::nullopt, true, true);
            CHECK(res["ok"].get<bool>());
            CHECK(e.ctx->pools().broker_cash_usd == money("10500"));  // NEVER $12,500!
            CHECK(engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0).status == "matched");
            const auto wd = engine::compute_safe_withdrawable(*e.ctx, true);
            CHECK(wd["safe_withdrawable_usd"].get<double>() == doctest::Approx(8000.0));  // $10,000 - $2,000

            // Equal buy/sell ($2,000 vs $2,000 -> total=10000, avail=10000) -> net=$10,000, withdrawable=$8,000
            bal.available_cash = money("10000");
            bal.pending_receivable = money("2000");
            bal.pending_settlement = money("0");
            e.mock->balance = bal;
            engine::invalidate_live_balance_cache(*e.ctx);
            const auto res_eq = engine::apply_verified_balance_sync(*e.ctx, bal, std::nullopt, true, true);
            CHECK(res_eq["ok"].get<bool>());
            CHECK(e.ctx->pools().broker_cash_usd == money("10000"));
            CHECK(engine::compute_safe_withdrawable(*e.ctx, true)["safe_withdrawable_usd"].get<double>() ==
                  doctest::Approx(8000.0));
        }

        // 2c) D01-P1-02: compute_safe_withdrawable fails closed on unabsorbed post_snap full/partial BUY fill
        //     without poisoning 30s c.verified cache, then recovers immediately once broker balance drops!
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-09", 15, 0), false);
            e.mock->live_balance_check = true;
            e.set_cash(money("6000"));
            storage::OrderRecord filled_buy;
            filled_buy.id = "ord-p102-full";
            filled_buy.broker_order_id = "brk-p102-full";
            filled_buy.symbol = "NVDA";
            filled_buy.action = core::Action::Buy;
            filled_buy.quantity = core::Shares::of(40);
            filled_buy.filled_quantity = core::Shares::of(40);
            filled_buy.limit_price = px("100");
            filled_buy.fill_price = px("100");
            filled_buy.status = core::OrderStatus::Filled;
            filled_buy.created_at = e.ctx->now_iso();
            e.ledger->save_order(filled_buy);

            e.ctx->balance().last_observed_avail = money("10000");
            e.ctx->balance().post_snap.emplace_back(
                filled_buy.id, engine::PostSnapBuy{money("4000"), money("4000"), core::Shares{}, e.ctx->mono_ms(),
                                                   money("10000"), true});

            broker::BrokerAccountBalance bal;
            bal.currency = "USD";
            bal.total_cash = money("10000");
            bal.available_cash = money("10000");  // broker has NOT deducted the $4,000 buy yet
            bal.settlement_verified = true;
            bal.buy_settlements_prefunded = true;
            e.mock->balance = bal;

            const auto wd_unabs = engine::compute_safe_withdrawable(*e.ctx, false);
            CHECK_FALSE(wd_unabs["broker_verified"].get<bool>());
            CHECK(wd_unabs["safe_withdrawable_usd"].get<double>() == doctest::Approx(0.0));
            CHECK_FALSE(e.ctx->balance().verified.has_value());  // never locked stale balance into 30s cache!

            // Once broker balance drops to $6,000, next refresh immediately absorbs post_snap and reports $6,000!
            bal.total_cash = money("6000");
            bal.available_cash = money("6000");
            e.mock->balance = bal;
            const auto wd_abs = engine::compute_safe_withdrawable(*e.ctx, false);
            CHECK(wd_abs["broker_verified"].get<bool>());
            CHECK(wd_abs["safe_withdrawable_usd"].get<double>() == doctest::Approx(6000.0));
            CHECK(e.ctx->balance().post_snap.empty());

            // Partial fill (20 of 40 shares filled, closed_pending_drop=false) while broker un-deducted -> fail closed!
            storage::OrderRecord part_buy = filled_buy;
            part_buy.id = "ord-p102-part";
            part_buy.broker_order_id = "brk-p102-part";
            part_buy.filled_quantity = core::Shares::of(20);
            part_buy.status = core::OrderStatus::PartiallyFilled;
            e.ledger->save_order(part_buy);
            e.ctx->balance().verified.reset();
            e.ctx->balance().last_observed_avail = money("6000");
            e.ctx->balance().post_snap.emplace_back(
                part_buy.id, engine::PostSnapBuy{money("4000"), money("4000"), core::Shares::of(20), e.ctx->mono_ms(),
                                                 money("6000"), false});
            const auto wd_part = engine::compute_safe_withdrawable(*e.ctx, false);
            CHECK_FALSE(wd_part["broker_verified"].get<bool>());
            CHECK(wd_part["safe_withdrawable_usd"].get<double>() == doctest::Approx(0.0));
        }

        // 3) US same-day unposted sell proceeds ($3,000) preserved when syncing bank balance ($5,000 -> $8,000)
        {
            m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-09", 15, 0), false);
            e.set_cash(money("6000"));
            storage::OrderFill sell_f;
            sell_f.id = "fill-us-sell-t0";
            sell_f.order_id = "ord-us-sell-t0";
            sell_f.broker_order_id = "brk-us-sell-t0";
            sell_f.symbol = "NVDA";
            sell_f.action = "SELL";
            sell_f.delta_qty = core::Shares::of(20);
            sell_f.cum_filled_qty = core::Shares::of(20);
            sell_f.fill_price = px("150");
            sell_f.notional_usd = money("3000");
            sell_f.fee_usd = money("0");
            sell_f.created_at = "2026-12-09T19:00:00Z";
            REQUIRE(e.ledger->record_order_fill(sell_f));

            broker::BrokerAccountBalance bal;
            bal.currency = "USD";
            bal.total_cash = money("5000");
            bal.available_cash = money("5000");
            bal.settlement_verified = true;
            bal.buy_settlements_prefunded = true;

            const auto res = engine::apply_verified_balance_sync(*e.ctx, bal, std::nullopt, true, true);
            CHECK(res["ok"].get<bool>());
            CHECK(e.ctx->pools().broker_cash_usd == money("8000"));
        }

        // 4) TW live T+2 pending payable (-NT$25,964) directly computes net settled cash (NT$82,560 - 25,964 = NT$56,596)
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-10", 11, 0), false);
            e.mock->live_balance_check = true;
            e.set_cash(money("35730"));
            broker::BrokerAccountBalance bal;
            bal.currency = "TWD";
            bal.available_cash = money("82560");
            bal.total_cash = money("82560");
            bal.pending_payable = money("25964");
            bal.pending_settlement = money("-25964");
            bal.settlement_verified = true;
            bal.buy_settlements_prefunded = false;
            broker::BrokerSettlement row;
            row.date = "2026-12-12";
            row.t_day = 2;
            row.amount = money("-25964");
            bal.settlement_rows.push_back(row);
            e.mock->balance = bal;

            const auto res = engine::sync_broker_balance_to_pools(*e.ctx);
            CHECK(res["ok"].get<bool>());
            CHECK(e.ctx->pools().broker_cash_usd == money("56596"));
            const auto after = engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0);
            CHECK(after.status == "matched");
        }
    }
}
