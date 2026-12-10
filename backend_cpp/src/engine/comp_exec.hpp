// GridTrader route C - M4-B compensation queue processor (strategy_engine.py process_compensation_queue, Wave 2 A1 /
// A2-comp / A3 / A4 / A9 rules).
//
//   when      housekeeping always runs (rollover, stuck rows); rows are executed only when the session can execute
//             (TW 08:30 pre-open included), the broker is healthy, no kill switch - strictly FIFO (created_at, id); an
//             earlier row's cash gate ignores LATER queued BUY reservations so deferred rows never deadlock each other.
//   skip      rows for a later trading day / before their retry time; a paused bot (auto cooldown: buys wait, protective
//             SELLs proceed; a user pause cancels the row); sell-only bots cancel queued buys; a bot liquidating Tier 3
//             never buys; pre-open market intents without a user limit wait for 09:00's first real trade.
//   price     BUY: open x (1 + slippage) capped by the user's limit / the leg's target / reference + max chase % - a gap
//             above the cap RESTS at the cap (never cancelled); below today's limit-down it waits for a later day;
//             a budget cap trims the quantity after a gap-up.  SELL: open x (1 - slippage) floored by the user's limit /
//             the take-profit floor (target, never below the round-trip cost) - a gap below RESTS at the floor; a Tier 3
//             trailing-stop row whose open is back above the stop line is released (keep holding).
//   protect   disposition stocks hold buys (intent kept); TW same-day bought shares are never sold today (t1_lock);
//   execute   every leg through OrderGateway (TW whole + odd legs together, FIFO exclusions, comp id excluded from its
//             own reservation, idempotency `comp:{id}`); outcomes finalize atomically (comp_finalize.hpp): executed (+ a
//             TW `-rem` shortfall row), unknown -> failed for the operator (never re-sent), a temporary rejection /
//             pre-submit block re-queues with a retry time, a cash block defers (cash_deferred) and waits.
#pragma once

#include "engine/order_gateway.hpp"

#include <vector>

namespace gt::engine {

std::vector<EngineEvent> process_compensation_queue(EngineContext& ctx, OrderGateway& gw, bool force_simulate_open = false);
// Only the rows of one symbol (event-driven evaluation, M5).
std::vector<EngineEvent> process_compensation_symbol(EngineContext& ctx, OrderGateway& gw, const std::string& symbol);

// Off-hours queued MKT (`CapMode::BestOpen`): tightest marketable protective limit anchored to live opening price + L1 book.
Px best_open_marketable_price(EngineContext& ctx, const std::string& symbol, core::Action action, Shares quantity,
                              Px live_price, std::int64_t attempt = 0, std::optional<Px> anchor_price = std::nullopt);
// Cancel-confirmed-first best-price reprice loop for open `BestOpen` manual MKT orders during RTH.
std::vector<EngineEvent> drive_open_mkt_reprices(EngineContext& ctx, OrderGateway& gw);

}  // namespace gt::engine
