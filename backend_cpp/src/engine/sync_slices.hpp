#pragma once

#include "engine/order_updates.hpp"

#include "engine/us_fee_timeline.hpp"

namespace gt::engine {

// Direct updates and batched polling share the same validated deal prefixes.
bool apply_timed_update(EngineContext& ctx, const broker::BrokerTradeStatus& report,
                        std::optional<Money> fee, std::optional<EngineEvent>& result,
                        const CaptureDeltas* target = nullptr);
bool complete_timed_confirmation(broker::BrokerTradeStatus& report);
bool all_dated(const std::vector<broker::BrokerDeal>& deals);
bool needs_fill_time_correction(EngineContext& ctx, const storage::OrderRecord& order,
                                const broker::BrokerTradeStatus& report);
bool timing_changed(const std::vector<storage::OrderFill>& rows, const std::vector<broker::BrokerDeal>& deals);
bool reslice_booked_fills(EngineContext& ctx, storage::OrderRecord& order,
                          std::vector<storage::OrderFill>& rows, const std::vector<broker::BrokerDeal>& deals,
                          UsFeeHistory& before);

// Reports have already been filtered for broker ID reuse across trading dates.
// Isolate settlement errors per order and return false if any operation threw.
bool apply_sync_batch(EngineContext& ctx, const std::vector<const broker::BrokerTradeStatus*>& reports,
                      std::vector<EngineEvent>& events);

}  // namespace gt::engine
