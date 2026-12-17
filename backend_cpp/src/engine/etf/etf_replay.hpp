// GridTrader route C - M4-C1 custom-ETF trade receipts / idempotent replay (strategy_engine.py
// _format_etf_basket_message, _build_custom_etf_trade_replay, _build_custom_etf_queued_replay).
//
// A replay is rebuilt strictly from the LIVE order rows (and, for a queued basket, the live compensation rows) plus
// the saved plan: never a stale cached "queued" after a cancel / fill / failure.  Every planned leg (including a
// missing whole / odd-lot TW sub-leg) that never produced an order is re-attached as skipped_*; a basket whose
// every recorded leg was rejected refuses the replay (the client must retry with a new key).
#pragma once

#include "engine/etf/etf_trade.hpp"

#include <string>
#include <vector>

namespace gt::engine::etf {

bool has_unclear_orders(EngineContext& ctx, const std::string& etf_id, const std::vector<storage::OrderRecord>& reserved);
void put_working_quantities(Json& receipt);
void record_paper_working_leg(EngineContext& ctx, const SubmitOutcome& outcome);
bool failed_rebalance_sale(std::string_view action, const storage::OrderRecord& order, bool blocked = false);
void cancel_rebalance_buys(EngineContext& ctx, const storage::QueuedCompensationOrder& sale, core::CompStatus terminal);
void cancel_receipt(Json& result, const std::string& reason);
bool stop_failed_rebalance(EngineContext& ctx, const storage::OrderRecord& order);
bool retire_pending_resume(EngineContext& ctx, const std::string& etf_id);
std::string basket_fingerprint(EngineContext& ctx, const storage::CustomEtf& etf, const Json& legs,
                               const storage::AppSettings& settings, const std::string& tif);
std::string basket_request_digest(const TradeRequest& request);
bool confirmed_working_leg(EngineContext& ctx, const storage::OrderRecord& order);
bool confirmed_basket_leg(EngineContext& ctx, const storage::OrderRecord& order);
std::size_t resume_pending_baskets(EngineContext& ctx, OrderGateway& gw);
std::size_t resume_basket(EngineContext& ctx, OrderGateway& gw, const std::string& etf_id, const std::string& key,
                          const TradeRequest* retry = nullptr);

std::string format_basket_message(EngineContext& ctx, const std::string& ticker, std::int64_t planned, std::int64_t unknown,
                                  std::int64_t skipped, const std::string& aborted_reason);
// planned_meta / cached_legs: JSON arrays (or null) of {symbol, action, sub_leg_idx, quantity, limit_price[, status, message]}.
Json build_trade_replay(EngineContext& ctx, const storage::CustomEtf& etf, const std::vector<storage::OrderRecord>& orders,
                        const std::string& action, std::string aborted_reason, const Json& planned_meta, const Json& cached_legs,
                        bool is_completed, const QuoteMap* quotes, bool reject_empty = true);
Json build_queued_replay(EngineContext& ctx, const storage::CustomEtf& etf, const Json& cached_result, const QuoteMap* quotes);

}  // namespace gt::engine::etf
