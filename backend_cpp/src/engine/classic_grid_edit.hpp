// GridTrader Stage 2.1 - Mid-run Classic Spot Grid parameter editing & live preview.
// Zero binary floats: all price, budget, fee, share-remapping, and PnL-basis arithmetic uses exact fixed-point types.
#pragma once

#include "engine/engine_context.hpp"
#include "engine/order_gateway.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

struct ClassicGridEditParams {
    std::optional<std::string> name;
    // Structural fields (omit to keep current bot's values)
    std::optional<Px> lower_price;
    std::optional<Px> upper_price;
    std::optional<std::int64_t> grid_count;
    std::optional<storage::ClassicGridMode> grid_mode;
    std::optional<Money> budget_usd;
    // Option A (default false): keep existing shares without auto market buy/sell; true = buy shortfall for upper grids
    bool top_up_initial_buy{false};
    // Control / risk fields (tri-state has_* allows explicit null to clear TP / SL / trigger)
    bool has_trigger_price{false};
    std::optional<Px> trigger_price;
    bool has_take_profit_price{false};
    std::optional<Px> take_profit_price;
    bool has_stop_loss_price{false};
    std::optional<Px> stop_loss_price;
    std::optional<Ratio> slippage_limit_pct;
    std::optional<bool> trailing_up_enabled;
    bool has_trailing_up_cap_price{false};
    std::optional<Px> trailing_up_cap_price;
    // Paper-only optional reference price hint (strictly ignored on non-paper accounts)
    std::optional<Px> current_price;
    std::string idempotency_key;
};

struct ClassicGridEditPreview {
    bool is_structural{false};
    bool will_immediately_activate{false};
    Shares activate_buy_shares;
    Money activate_buy_cost_usd;
    Px reference_price;
    Px old_lower_price;
    Px old_upper_price;
    std::int64_t old_grid_count{0};
    Px lower_price;
    Px upper_price;
    std::int64_t grid_count{0};
    storage::ClassicGridMode grid_mode{storage::ClassicGridMode::Arithmetic};
    Money old_budget_usd;
    Money new_budget_usd;
    Money budget_delta_usd;
    Money existing_cost_basis_usd;
    Shares existing_shares;
    Shares old_per_grid_shares;
    Shares new_per_grid_shares;
    std::int64_t buy_grid_count{0};
    std::int64_t sell_grid_count{0};
    std::int64_t mapped_holding_grids{0};
    Shares overflow_shares;
    Shares top_up_shares;
    Money top_up_cost_usd;
    Money reserve_buy_cost_usd;
    Money required_cash_usd;
    Money required_total_budget_usd;
    Money available_cash_usd;
    Money own_open_buy_reserved_usd;
    std::int64_t open_orders_to_cancel{0};
    Ratio min_profit_pct;
    Ratio max_profit_pct;
    bool can_apply{false};
    std::vector<Px> grid_prices;
    std::vector<std::string> warnings;
};

// Pure read-only preview of editing an existing Classic Spot Grid bot.
Json preview_edit_classic_grid_bot(EngineContext& ctx, const std::string& bot_id, const ClassicGridEditParams& req);

// Apply parameter edit to an existing Classic Spot Grid bot (idempotent, fail-closed, zero-orphan share remapping).
Json edit_classic_grid_bot(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id,
                           const ClassicGridEditParams& req);

}  // namespace gt::engine
