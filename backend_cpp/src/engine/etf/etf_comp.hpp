// GridTrader route C - M4-C1 custom-ETF compensation queue (strategy_engine.py cancel_custom_etf_compensations,
// _execute_custom_etf_comp_leg, _has_etf_basket_unclear_order, _abort_remaining_etf_basket_comps and the
// source == "custom_etf" branch of the open-time queue flush).
//
//   cancel    queued / legacy resting rows of the ETF -> cancelled_user (in-flight `processing` rows are NEVER
//             cancelled); works even for a corrupt ETF row so reservations are never trapped
//             (POST /api/custom-etfs/{etf_id}/compensations/cancel).
//   execute   at the open each queued leg is re-priced from the real opening price, capped at the fire-time
//             reference +/- the gap tolerance (it rests there instead of chasing / dumping), BUY quantities re-fitted
//             to the leg's budget cap with exact fees, then sent through OrderGateway (TW whole / odd split, each
//             sub-order `comp:{id}[|twleg|i]`); kill switch / broker outage / cash shortfall keep the row queued;
//             an unknown outcome fails the row AND every remaining leg of the same basket (no chained sends during
//             a broker fault); partial TW splits finalize with a deterministic remainder row.
#pragma once

#include "engine/order_gateway.hpp"

#include <set>
#include <string>
#include <vector>

namespace gt::engine::etf {

Json cancel_custom_etf_compensations(EngineContext& ctx, const std::string& etf_id);
bool has_basket_unclear_order(EngineContext& ctx, const std::string& etf_id, const std::string& basket_id, const std::string& exclude_comp_id);
std::int64_t pause_remaining_basket_comps(EngineContext& ctx, const std::string& basket_id, const std::string& exclude_comp_id,
                                          const std::string& trigger_symbol);
// Queued source=custom_etf rows due now (the caller already checked the session); `force` = simulated open.
std::vector<EngineEvent> process_custom_etf_compensations(EngineContext& ctx, OrderGateway& gw, bool force);

}  // namespace gt::engine::etf
