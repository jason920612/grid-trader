// GridTrader route C - M4-A periodic broker order sync (strategy_engine.py sync_broker_orders):
//   deferred unsent rollbacks -> paper resting-order rehydration -> unknown-order matching (list_all_trades) ->
//   sync_open_orders for every reserved / tentative / recent terminal order -> session close-out -> background
//   cancel retries -> vanished / cross-day orders to needs_review -> stale tentative prices finalised.
// A corrupt / failing row is isolated (logged) so every healthy order keeps settling.
#pragma once

#include "engine/engine_context.hpp"

#include <vector>

namespace gt::engine {

std::vector<EngineEvent> sync_broker_orders(EngineContext& ctx, bool periodic = false, bool throw_on_sync_error = false,
                                            bool* out_had_errors = nullptr, bool sweep_dup_cancels = true);

}  // namespace gt::engine
