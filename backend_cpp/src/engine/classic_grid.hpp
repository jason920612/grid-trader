// GridTrader Stage 2 - Pionex-style Classic Spot Grid Bot (planning, creation, and profit extraction).
// Zero binary floats: all arithmetic uses exact fixed-point Px / Money / Ratio / Shares and I128.
#pragma once

#include "engine/engine_context.hpp"
#include "engine/order_gateway.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

struct ClassicGridParams {
    std::string symbol;
    std::string name;
    Px lower_price;
    Px upper_price;
    std::int64_t grid_count{10};
    storage::ClassicGridMode grid_mode{storage::ClassicGridMode::Arithmetic};
    Money budget_usd;
    Ratio slippage_limit_pct = Ratio::from_raw(30'000'000);  // 0.30%
    std::optional<Px> trigger_price;
    std::optional<Px> take_profit_price;
    std::optional<Px> stop_loss_price;
    bool initial_buy_enabled{true};
    bool trailing_up_enabled{false};
    std::optional<Px> trailing_up_cap_price;
    std::optional<Px> current_price;  // optional override for preview
    std::string idempotency_key;
};

struct ClassicGridPlan {
    std::vector<Px> grid_prices;
    Shares per_grid_shares;
    std::int64_t buy_grid_count{0};
    std::int64_t sell_grid_count{0};
    Shares initial_buy_shares;
    Money initial_buy_cost_usd;
    Money reserve_buy_cost_usd;
    Money required_budget_usd;
    Money per_grid_notional_usd;
    Ratio min_profit_pct;
    Ratio max_profit_pct;
    Money available_cash_usd;
    bool can_afford{false};
    Px reference_price;
    std::vector<std::string> warnings;
};

// Pure fixed-point grid level generator (Arithmetic or Geometric via I128 binary search), snapped to market ticks.
// Throws EngineError if range/count is invalid or adjacent ticks collapse.
std::vector<Px> compute_classic_grid_prices(Px lower, Px upper, std::int64_t grid_count,
                                            storage::ClassicGridMode mode, core::Market market,
                                            const std::string& symbol);

// Shared fixed-point plan builder and DTO serializer (single source of truth for preview, create, and AI recommender).
ClassicGridPlan compute_classic_grid_plan(EngineContext& ctx, const ClassicGridParams& req, const std::string& sym,
                                          Px ref_px, const storage::AppSettings& s);
Json classic_grid_plan_to_json(const ClassicGridPlan& p, const ClassicGridParams& req, const std::string& sym);
// P1-4: inspect evaluate_classic_grid_bot events + reserved orders to surface SubmitKind::Unknown explicitly to UI.
bool classic_grid_has_unknown_order(EngineContext& ctx, const std::string& bot_id,
                                    const std::vector<EngineEvent>& eval_evs);

// Preview a Classic Spot Grid plan (read-only on the account strand).
Json preview_classic_grid(EngineContext& ctx, const ClassicGridParams& req);

// Create a Classic Spot Grid bot (idempotent per key) and run initial evaluation.
Json create_classic_grid_bot(EngineContext& ctx, OrderGateway& gw, const ClassicGridParams& req);

// Extract realized grid arbitrage profit out of a Classic Grid bot into the account's skimmed_cash_pool_usd
// (safe-withdrawable / wallet transfer pool). Requires X-Idempotency-Key and caps against safe withdrawable cash.
Json extract_classic_grid_profit(EngineContext& ctx, const std::string& bot_id,
                                 std::optional<Money> amount_opt, const std::string& idempotency_key);

// CR-P1-05: cancel active resting orders of ClassicGrid bots prior to TW ex-dividend scaling, and scale all grid levels.
void cancel_classic_grid_orders_for_ex_div(EngineContext& ctx, const std::vector<std::string>& bot_ids);
bool scale_classic_grid_for_ex_dividend(EngineContext& ctx, storage::BotConfig& bot, Px reference, Px close);

// CR-P2-08: cash reserve required by waiting (unfilled, non-resting) ClassicGrid buy levels outside the active window.
Money classic_grid_waiting_buy_reserve(EngineContext& ctx, const storage::AppSettings& s, const storage::BotConfig& bot);

// CR-REG-P1-01: arm ClassicGrid's native persistent exit state machine for manual full sell (never queues a doomed
// compensation_queue row during off-hours or TW T+0 lock; liquidates immediately in RTH or on next open/T+0 unlock).
Json arm_classic_grid_manual_exit(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id,
                                  const std::string& idempotency_key);

// Stage 2.2: Pionex-style intraday Trailing Up (1A steady limit + 2A auto per-grid share step-down + optional cap).
struct TrailingUpOutcome {
    bool shifted{false};
    bool wait_cancel{false};
    std::vector<EngineEvent> events;
};
TrailingUpOutcome step_classic_grid_trailing_up(EngineContext& ctx, storage::BotConfig& bot, Px eval_px,
                                                const storage::AppSettings& s,
                                                const std::vector<storage::OrderRecord>& open_orders,
                                                bool closing_auction);

}  // namespace gt::engine
