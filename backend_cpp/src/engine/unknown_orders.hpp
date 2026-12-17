// GridTrader route C - M4-A unknown-order probing & resolution (strategy_engine.py _reconcile_unknown_orders,
// _unknown_group_key, _get_manual_unknown_freeze_keys / _record_manual_unknown_freeze_key).
//
// An order whose submission outcome is unknown has NO broker id.  It is matched against the broker's full trade
// list (list_all_trades) on symbol + side + exact quantity + limit price within max(1 %, 0.05) - globally closest
// first; an ambiguous tie (another candidate within 0.01) is NEVER auto-bound and stays for the operator.  A group
// (symbol:side:qty:session date) an operator already resolved by hand is frozen, so a manually booked fill can never
// be auto-booked a second time.  Unresolved unknown orders are never deleted.
#pragma once

#include "engine/engine_context.hpp"

#include <map>
#include <set>
#include <string>
#include <vector>

namespace gt::engine {

std::string unknown_group_key(const storage::OrderRecord& o);
std::set<std::string> manual_unknown_freeze_keys(EngineContext& ctx);
void record_manual_unknown_freeze_key(EngineContext& ctx, const storage::OrderRecord& o);
using RecoveredReports = std::map<std::string, broker::BrokerTradeStatus>;  // keyed by local order ID
void finish_recovered_orders(EngineContext& ctx, const RecoveredReports& bound, std::vector<EngineEvent>& events,
                             bool* out_had_errors);
std::vector<EngineEvent> reconcile_unknown_orders(EngineContext& ctx, bool throw_on_trade_error = false,
                                                  bool* out_had_errors = nullptr, RecoveredReports* deferred = nullptr);

}  // namespace gt::engine
