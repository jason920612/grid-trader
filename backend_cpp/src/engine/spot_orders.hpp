// GridTrader route C - M4-A spot (manual 現股) orders (strategy_engine.py place_spot_order / cancel_compensation_order
// and the spot half of process_compensation_queue).
//
//   place     symbol / TIF / lot rules for the account's market, 25 % fat-finger collar on the RAW user limit,
//             tick snap (BUY down / SELL up) without silent band clamping; a limit outside today's TW band, an
//             explicit queue_for_open or a session that cannot execute queues the intent (compensation row,
//             source `spot`) instead of sending; otherwise every TW leg goes through OrderGateway.
//   trigger   execute_queued_spot(): a queued spot intent whose trading day has come is claimed
//             (queued -> processing), priced (LMT: the user's cap / floor; MKT: open x (1 +/- max gap %)), sent
//             through OrderGateway and closed `executed`; a definitely-unsent block re-queues it with a retry time; a
//             counting broker rejection fails it, a temporary one re-queues it.
//   cancel    a queued / processing / resting intent -> cancelled_user.
// TW market orders with an odd remainder or inside a call auction are refused (use a limit ROD): they are never
// sent unprotected.
#pragma once

#include "engine/manual_orders.hpp"

namespace gt::engine {

Json place_spot_order(EngineContext& ctx, OrderGateway& gw, const ManualOrderRequest& req);
Json execute_queued_spot(EngineContext& ctx, OrderGateway& gw, const std::string& comp_id);
// Every due queued spot intent (target date <= today, retry time passed).
std::vector<Json> execute_due_spot_intents(EngineContext& ctx, OrderGateway& gw);
storage::QueuedCompensationOrder cancel_compensation_order(EngineContext& ctx, const std::string& comp_id);

}  // namespace gt::engine
