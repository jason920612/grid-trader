// GridTrader Stage 2 - Pionex-style Classic Spot Grid Bot execution engine, fill settlement, and cancel cleanup.
#pragma once

#include "engine/engine_context.hpp"
#include "engine/fills.hpp"
#include "engine/order_gateway.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

// Evaluate a Classic Spot Grid bot on a price tick or poll cycle:
//   - Checks recovery_complete, kill switch, pause, corporate-action freeze, quote tradability
//   - Evaluates optional trigger_price activation
//   - Evaluates Auto Take-Profit / Auto Stop-Loss full exit
//   - Executes initial base inventory buy (when initial_buy_enabled && !initial_buy_done)
//   - Maintains an active window of nearest 3 resting BUY limits below price & nearest 3 resting SELL limits above price
//   - Optionally trails range upward when trailing_up_enabled
std::vector<EngineEvent> evaluate_classic_grid_bot(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id,
                                                   bool exit_only = false);

// Fill settlement hooks called inside LedgerDb::atomic() by apply_buy_fill / apply_sell_fill.
FillResult apply_classic_grid_buy_fill(EngineContext& ctx, storage::BotConfig& bot,
                                       std::optional<std::int64_t> level_index, const FillDelta& d,
                                       storage::OrderRecord& order, const storage::AppSettings& s);

FillResult apply_classic_grid_sell_fill(EngineContext& ctx, storage::BotConfig& bot,
                                        std::optional<std::int64_t> level_index, const FillDelta& d,
                                        storage::OrderRecord& order, const storage::AppSettings& s);

// Called inside LedgerDb::atomic() by revert_bot_leg_after_cancel when a Classic Grid order cancels/rejects.
bool revert_classic_grid_leg_after_cancel(storage::BotConfig& bot, const storage::OrderRecord& order);

}  // namespace gt::engine
