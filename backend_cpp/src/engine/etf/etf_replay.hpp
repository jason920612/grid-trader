// GridTrader route C - M4-C1 custom-ETF trade receipts / idempotent replay (strategy_engine.py
// _format_etf_basket_message, _build_custom_etf_trade_replay, _build_custom_etf_queued_replay).
//
// A replay is rebuilt strictly from the LIVE order rows (and, for a queued basket, the live compensation rows) plus
// the saved plan: never a stale cached "queued" after a cancel / fill / failure.  Every planned leg (including a
// missing whole / odd-lot TW sub-leg) that never produced an order is re-attached as skipped_*; a basket whose
// every recorded leg was rejected refuses the replay (the client must retry with a new key).
#pragma once

#include "engine/etf/etf_common.hpp"

#include <string>
#include <vector>

namespace gt::engine::etf {

std::string format_basket_message(EngineContext& ctx, const std::string& ticker, std::int64_t planned, std::int64_t unknown,
                                  std::int64_t skipped, const std::string& aborted_reason);
// planned_meta / cached_legs: JSON arrays (or null) of {symbol, action, sub_leg_idx, quantity, limit_price[, status, message]}.
Json build_trade_replay(EngineContext& ctx, const storage::CustomEtf& etf, const std::vector<storage::OrderRecord>& orders,
                        const std::string& action, std::string aborted_reason, const Json& planned_meta, const Json& cached_legs,
                        bool is_completed, const QuoteMap* quotes);
Json build_queued_replay(EngineContext& ctx, const storage::CustomEtf& etf, const Json& cached_result, const QuoteMap* quotes);

}  // namespace gt::engine::etf
