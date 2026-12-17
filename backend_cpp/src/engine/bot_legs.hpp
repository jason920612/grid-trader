// GridTrader route C - M4-A bot leg (tranche / take-profit tier) bookkeeping shared by the gateway, fills, cancels,
// close-out and review resolution (strategy_engine.py _open_buy_orders_for_tranche, _set_bot_leg_status,
// _revert_bot_leg_after_cancel, _idle_tier_status, p1_intents._open_tier_sell_orders / _bot_exit_active).
//
// Ownership rules carried over verbatim:
//   * an old-cycle order or an order that does not own the leg's staged_order_id never rewrites the leg (P1-3);
//   * a tranche never unlocks to `waiting` while a sibling BUY order (whole / odd leg) is still reserved (P0-2);
//   * Tier 3 stays `exiting` until the protective exit is explicitly ended (Wave 2 A2).
// Leg status changes go through core::can_transition (an illegal one is skipped, never forced).
#pragma once

#include "engine/engine_context.hpp"
#include "storage/domain_models.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

enum class LegStatus : std::uint8_t { Submitted, CancelPending, Unknown, Filled };

std::string classic_level_hold_key(const storage::BotConfig& bot, std::int64_t index);

std::vector<storage::OrderRecord> open_buy_orders_for_tranche(EngineContext& ctx, const std::string& bot_id,
                                                              std::int64_t tranche_index,
                                                              std::optional<std::int64_t> cycle_count,
                                                              const std::string& exclude_order_id = {});
std::vector<storage::OrderRecord> open_tier_sell_orders(EngineContext& ctx, const storage::BotConfig& bot,
                                                        std::int64_t tier_index, bool include_unbooked = false);
core::TierStatus idle_tier_status(EngineContext& ctx, const storage::BotConfig& bot,
                                  const storage::TakeProfitTierState& tier, const std::string& exclude_order_id = {});
bool bot_exit_active(const storage::BotConfig& bot) noexcept;
core::BotStatus derive_active_bot_status(const storage::BotConfig& bot) noexcept;

// Recomputes bot.tp_tiers from the bot's own parameters (existing tiers kept unless `reset`).
void refresh_tp_tiers(EngineContext& ctx, storage::BotConfig& bot, bool reset = false);

// After a sibling-aware outcome for a tranche: `unknown` when any reserved sibling is unknown / needs_review,
// `submitted` when one is still working (staged id -> that sibling), else the fallback (waiting / filled).
void relock_or_release_tranche(EngineContext& ctx, const storage::BotConfig& bot, storage::TrancheState& tr,
                               const std::string& exclude_order_id, core::TrancheStatus fallback);

// _set_bot_leg_status: saves the bot when a leg changed.
void set_bot_leg_status(EngineContext& ctx, const storage::OrderRecord& order, LegStatus status,
                        const std::optional<std::string>& staged_order_id = std::nullopt);
// _revert_bot_leg_after_cancel: saves the bot when a leg changed.
void revert_bot_leg_after_cancel(EngineContext& ctx, const storage::OrderRecord& order);

storage::TrancheState* find_tranche(storage::BotConfig& bot, std::int64_t index);
storage::TakeProfitTierState* find_tier(storage::BotConfig& bot, std::int64_t tier);

}  // namespace gt::engine
