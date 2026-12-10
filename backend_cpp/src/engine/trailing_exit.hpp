// GridTrader route C - M4-B Tier 3 protective exit (p1_intents.py _drive_trailing_exit / _cancel_bot_buys_for_exit /
// _tw_preopen_exit_carryover / _exit_common_price / _stop_line, evaluate_bot's trailing high-water mark).
//
//   high-water  while the bot holds shares the trailing high follows every higher evaluation print (US: regular-session
//               prints only) and Tier 3's target is the stop line = round(high x (1 - stop %), 2).
//   exiting     ONE state.  Armed and eval <= stop line -> `exiting` (exit_active): every working BUY of the bot is
//               pulled (never buy into a liquidation) and the remaining free shares are offered at last x (1 - 0.5 %)
//               (TW: never below today's limit-down).  Chase: only when a REAL trade prints below our lowest exit
//               limit, after the 45 s cooldown (a disposition stock: its matching interval), never inside the 13:25
//               closing auction and never re-hitting an in-flight cancel, the exit orders are cancelled and re-placed
//               lower - no attempt cap, until flat.  T+0-locked shares wait for the next 08:30.
//   rebound     a print back ABOVE the stop line cancels the exit orders and returns Tier 3 to `armed` (keep holding).
//   carryover   TW 08:30 pre-open: an exit that did not complete yesterday (locked limit-down) queues every remaining
//               share (whole + odd lots, 2026/12/07 reform) at TODAY's limit-down for the 09:00 opening auction -
//               unless today's reference price (previous close) is already back ABOVE the stop line (Phase 19 P2-12:
//               the real 09:00 print then decides between holding and exiting).
#pragma once

#include "engine/order_gateway.hpp"
#include "market/feeds/feed_types.hpp"
#include "market/session_info.hpp"

#include <string>
#include <vector>

namespace gt::engine {

// Raises the trailing high (and the Tier 3 stop line) on a higher print; returns true when the bot changed (unsaved).
bool track_high_water_mark(storage::BotConfig& bot, Px eval_price);
// p1_intents._exit_common_price: last x (1 - 0.5 %), TW floored at limit-down, snapped DOWN.
Px exit_common_price(EngineContext& ctx, const std::string& symbol, Px last_price);
std::vector<EngineEvent> cancel_bot_buys_for_exit(EngineContext& ctx, const storage::BotConfig& bot, const std::string& reason);
std::vector<EngineEvent> drive_trailing_exit(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, const feeds::Quote& quote,
                                             const market::MarketSessionInfo& session, Px eval_price, bool rth_ready);
std::vector<EngineEvent> tw_preopen_exit_carryover(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id,
                                                   const market::MarketSessionInfo& session);

}  // namespace gt::engine
