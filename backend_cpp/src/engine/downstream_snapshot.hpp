#pragma once

#include "engine/us_fee_timeline.hpp"

namespace gt::engine {

Json related_order_snapshot(EngineContext& ctx, const storage::OrderRecord& order);
std::optional<storage::AppSettings> booked_us_fee_settings(EngineContext& ctx, const std::string& id,
                                                          bool per_fill = false);
bool same_us_fee_settings(const storage::AppSettings& a, const storage::AppSettings& b);

// Capture each affected order and owner once, even when several corrections share it.
void remember_downstream(EngineContext& ctx, const storage::OrderRecord& order, Json& before);
void snapshot_fee_cascade(EngineContext& ctx, const std::string& origin, const UsFeeHistory& history,
                          const storage::AppSettings& settings, Json& snapshot);
void reverse_fee_cascade(EngineContext& ctx, const storage::OrderRecord& origin, Shares pre_filled,
                         const std::vector<storage::OrderFill>& executions, const Json& snapshot);

}  // namespace gt::engine
