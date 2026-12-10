// GridTrader route C - M4-B US software touch triggers + proximity staging (strategy_engine.py evaluate_bot step 3 and
// _eval_tp_tier, _cancel_staged_order_safe, the US half of _withdraw_bot_staged_orders).
//
//   RTH only   a US trigger / stage fires only on a regular-session print the account can execute now:
//              us_rth_trigger_ok (session RTH + can execute, quote rth_session_ready, fresh, never an extended-hours /
//              overnight / stale / override tick).  Off-hours nothing fires and nothing is queued from extended prints.
//   buys       per tranche (deep_dip: T2+ only after T1 is locked): eval <= trigger -> touch trigger (handle_buy_trigger,
//              quote x (1 + slippage) limit); an immediate first tranche re-places itself at its daily cap; within the
//              proximity band 0 < distance <= proximity_stage_pct the buy is PRE-STAGED at the trigger: paper = a
//              software stage (STG-..., cash reserved, no order), broker = a real resting LMT at the trigger through
//              OrderGateway; a stage is WITHDRAWN (cancel confirmed by the broker, reservation released) when the price
//              runs away beyond proximity_withdraw_pct (>= stage + 0.5), on a kill switch or outside RTH.
//   sells      TP1 then TP2 (TP2 only after TP1 is done): eval >= target -> touch take-profit; the same proximity band
//              below the target pre-stages a resting SELL at the target (snapped UP), withdrawn the same way.
//   M5-Fix     P1-A: a buy tranche the cash gate refused < 10 s ago is not re-attempted (cash_gate.hpp back-off; the
//              paper software stage records it too).  P2-2: a print at / through a live stage forces the broker order
//              sync at most once per 2 s per account (a throttled print returns exactly as after the sync).
#pragma once

#include "engine/order_gateway.hpp"
#include "market/feeds/feed_types.hpp"
#include "market/session_info.hpp"

#include <string>
#include <vector>

namespace gt::engine {

inline constexpr std::string_view kStageNotePrefix = "逼近預掛";

struct ProximityBands {
    Ratio stage_pct;     // max(proximity_stage_pct, 0)
    Ratio withdraw_pct;  // max(proximity_withdraw_pct, stage + 0.5)
};
ProximityBands proximity_bands(const storage::AppSettings& s);

// A live (broker) proximity stage of the leg: the working orders placed by the staging step.
std::vector<storage::OrderRecord> live_stage_orders(EngineContext& ctx, const storage::BotConfig& bot, storage::LegType leg,
                                                    std::int64_t index);

std::vector<EngineEvent> evaluate_us_buys(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, const feeds::Quote& quote,
                                          const market::MarketSessionInfo& session, Px eval_price, bool block_buy);
// TP1 / TP2 software take-profits; returns the events of the FIRST tier that acted (Python returns early).
std::vector<EngineEvent> evaluate_us_take_profits(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id,
                                                  const feeds::Quote& quote, const market::MarketSessionInfo& session, Px eval_price);

}  // namespace gt::engine
