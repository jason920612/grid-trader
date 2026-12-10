// GridTrader route C - M4-B one grid-bot evaluation pass (strategy_engine.py evaluate_bot / evaluate_all_bots).
//
//   gate       a paused bot is skipped - except the exit-only reject cooldown of a bot holding shares (protective exits
//              keep working); custom-ETF bots are out of this engine's scope.
//   TW         resting ROD orders first (needs only today's band, runs before the quote gate), then the quote-driven part.
//   quote      tradable (RTH: today's open seen) or, for a holding bot, exit-tradable (stream alive, contract today):
//              then buys are blocked (exit-only).  A held symbol untradable for >= 5 minutes during RTH raises
//              quote_untradable_alert (15 min throttle) so the trailing stop never goes silently blind.
//   flat       swing_high + flat: the reference high follows new highs and the waiting tranches are re-planned.
//   holding    the trailing high-water mark follows new highs (Tier 3 stop line follows).
//   US         software touch buys / proximity stages, then TP1 / TP2 touch / stages.
//   Tier 3     armed once TP1 / TP2 are done; the single `exiting` state drives the protective exit (both markets).
// Every evaluation is isolated: one bot's failure never stops the others (evaluate_bots collects the error).
#pragma once

#include "engine/order_gateway.hpp"

#include <string>
#include <vector>

namespace gt::engine {

std::vector<EngineEvent> evaluate_bot(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id);
// Every bot (or only the bots of `symbol` when non-empty), each one isolated.  M5: the per-symbol form looks the bots
// up in the watcher index (single-symbol bots + custom-ETF bots holding / listing `symbol` as a constituent, paused
// bots excluded except the exit-only reject cooldown) instead of decoding every bot row.
std::vector<EngineEvent> evaluate_bots(EngineContext& ctx, OrderGateway& gw, const std::string& symbol = {});

}  // namespace gt::engine
