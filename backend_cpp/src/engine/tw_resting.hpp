// GridTrader route C - M4-B Taiwan resting ROD orders (p1_intents.py _place_tw_resting_orders / _place_tw_resting_buys
// / _place_tw_resting_tps / _tw_resting_price, Wave 2 A5 + the Phase 19 2026/12/07 TWSE intraday odd-lot reform).
//
//   when       from 08:30 (pre-open call auction) through the session, whenever the account may execute: every valid
//              buy tranche and TP1 / TP2 keeps a REAL ROD limit resting at the exchange AT its own price (deep_dip:
//              T2+ only after T1 is locked).  Since 2026/12/07 intraday odd-lot orders are accepted from 08:30 like
//              whole lots, so the whole lots (<= 499 lots per order) and the odd remainder are submitted TOGETHER
//              (A5 whole / odd split, market::split_tw_common_odd); an unfilled ROD expires at the close and is re-placed
//              at the next 08:30 (the intent never dies).
//   price      _tw_resting_price: BUY snapped DOWN, SELL snapped UP, then clamped into today's verified band
//              [limit-down, limit-up]: a BUY above limit-up rests AT limit-up (never above its cap), a BUY below
//              limit-down cannot fill today (wait); a SELL below limit-down rests AT limit-down (never below its floor),
//              a SELL above limit-up waits.  A broker account never sends without a verified band (paper has none).
//              A resting leg sits exactly at its target: the odd-lot book (market::odd_lot_pricing) only re-prices
//              marketable odd legs - a resting limit already fills at the better odd-lot book price.
//   drift      when the target moved (average cost changed after another tranche filled, a re-plan, an ex-dividend
//              scale) by >= half a tick, the working orders of that leg are cancelled and re-placed at the new target
//              (never during the 13:25-13:30 closing auction).
//   guards     never while the bot is paused / sell-only / exiting / in BUY back-off (buys), in SELL back-off (TPs), on a
//              user hold, with a queued intent for the leg, with an unclear sibling order, or for a disposition stock that
//              needs prepayment (buys held, intent kept).  The pre-open run also carries over an unfinished Tier 3 exit.
//              M5-Fix P1-A: a buy leg the cash gate refused < 10 s ago is skipped silently (cash_gate.hpp back-off).
#pragma once

#include "engine/order_gateway.hpp"
#include "market/session_info.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

// Reachable resting price inside today's band; nullopt = not reachable today (do not send, wait).
std::optional<Px> tw_resting_price(EngineContext& ctx, const std::string& symbol, Px price, core::Action action);

std::vector<EngineEvent> place_tw_resting_orders(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id,
                                                 const market::MarketSessionInfo& session, bool exit_only);
std::vector<EngineEvent> place_tw_resting_buys(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id,
                                               const market::MarketSessionInfo& session);
std::vector<EngineEvent> place_tw_resting_tps(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id,
                                              const market::MarketSessionInfo& session);

}  // namespace gt::engine
