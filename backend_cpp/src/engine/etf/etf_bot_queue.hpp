// GridTrader route C - M4-C1 custom-ETF grid bots: queue (backend/engine/etf_bot.py _new_etf_comp, _etf_retry_at,
// _queue_etf_basket, _queue_etf_gaps, _process_etf_bot_compensations, _check_etf_open_basket, _run_etf_comp,
// _etf_preopen_refs_ready, _etf_reference_nav_above_line).
//
//   next-open   an off-hours basket is queued as one row per constituent (source bot, custom_etf_id set) and judged
//               ONCE, as one instrument, at the open: a BUY basket is re-sized at opening prices (never more than
//               reserved, never above the batch budget) and cash-gated as a whole; a trailing-stop basket whose NAV
//               opened back above the stop line is released (keep holding); a take-profit basket is never cancelled
//               by a gap - each leg rests at its own cap / floor (Wave 2 A8).
//   gap refill  a fired constituent that is simply missing (rejected, expired, cancelled outside GridTrader,
//               interrupted) gets a same-day refill row with exponential back-off; halted, user-held and unclear
//               constituents are left alone; nothing is queued while the market cannot execute (A8 carry-over).
//   execution   every leg goes through execute_etf_bot_leg -> OrderGateway; the row is reused across attempts and
//               real progress always comes from the orders (a retry only ever sends what is still missing).
#pragma once

#include "engine/etf/etf_bot_basket.hpp"

#include <optional>
#include <set>
#include <string>
#include <vector>

namespace gt::engine::etf {

storage::QueuedCompensationOrder new_etf_comp(EngineContext& ctx, const storage::BotConfig& bot, const BasketRef& b,
                                              core::Action action, const storage::EtfBasketLeg& leg, Shares qty,
                                              const market::MarketSessionInfo& session, const std::string& reason, bool gap,
                                              const storage::AppSettings* s_in = nullptr);
EngineEvent queue_etf_basket(EngineContext& ctx, const storage::BotConfig& bot, storage::LegType kind, std::int64_t index,
                             core::Action action, const std::vector<std::pair<std::string, Shares>>& qtys, const EtfMarket& m,
                             const std::string& reason, const storage::AppSettings* s_in = nullptr);
std::vector<EngineEvent> queue_etf_gaps(EngineContext& ctx, const std::string& bot_id, const std::string& only_basket = {});
// Queued ETF-bot rows (custom_etf_id set) due now; `force` ignores retry times (simulated open).
std::vector<EngineEvent> process_etf_bot_compensations(EngineContext& ctx, OrderGateway& gw, bool force);

bool etf_preopen_refs_ready(EngineContext& ctx, const EtfMarket& m);
// Synthetic NAV at TODAY's contract references vs the trailing stop line (unknown -> false: never blocks an exit).
bool etf_reference_nav_above_line(EngineContext& ctx, const storage::BotConfig& bot, const EtfMarket* m);

}  // namespace gt::engine::etf
