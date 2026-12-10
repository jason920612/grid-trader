// GridTrader route C - M4-A tentative fill price correction (strategy_engine.py _apply_tentative_price_correction).
//
// Shioaji first reports a fill at a TENTATIVE price (order price / last deal) and only later the confirmed average
// from the deal details.  The correction re-prices the whole booked fill exactly: order notional / fees, the
// order_fills chunks (pro rata), cash, and - BUY - the cost basis / average cost of the owner (bot or manual
// position), or - SELL - the realized PnL with the skim rule (a loss never skims principal, a correction never
// claws back more than this order skimmed).  One LedgerDb::atomic() transaction.
#pragma once

#include "engine/engine_context.hpp"

#include <optional>

namespace gt::engine {

// Returns the order_price_corrected event (emitted immediately when emit_now=true; callers composing inside an outer
// LedgerDb::atomic() pass pre-snapshotted settings_in + emit_now=false and emit/touch after outer commit).
std::optional<EngineEvent> apply_tentative_price_correction(EngineContext& ctx, storage::OrderRecord& order,
                                                            Px confirmed_avg_price,
                                                            const storage::AppSettings* settings_in = nullptr,
                                                            bool emit_now = true,
                                                            std::optional<Money> fee_override = std::nullopt,
                                                            bool keep_tentative = false);

}  // namespace gt::engine
