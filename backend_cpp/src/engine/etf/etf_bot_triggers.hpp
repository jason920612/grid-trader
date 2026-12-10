// GridTrader route C - M4-C1 custom-ETF grid bots: NAV triggers (backend/engine/etf_bot.py _evaluate_etf_bot,
// _evaluate_etf_buys, _evaluate_etf_exits, _fire_etf_tranche, _fire_etf_tier, _send_fired_basket,
// _stop_etf_buys_for_exit, _revert_etf_trailing_exit, _reprice_etf_stop_orders, _arm_etf_trailing_past_halted,
// _etf_tier_blocked_only_by_halted, _alert_etf_blind, _create_etf_bot).
//
//   buys      NAV <= a waiting tranche's trigger fires the whole basket (deep_dip: T2+ only after T1 is locked);
//             every leg re-planned at trigger time so each constituent still gets >= 1 share, the whole basket is
//             cash-gated first, then every leg goes through OrderGateway (or is queued for the open).
//   exits     TP1 / TP2 fire on the basket's REAL return ((market value - cost) / cost) and sell the over-weight
//             constituents first (allocate_rebalancing_sell, 33.3 % of the original position per tier); after both
//             tiers the trailing stop arms on the NAV; NAV <= high x (1 - stop %) sells everything; NAV back above
//             the line while exiting pulls the working orders and re-arms (Wave 2 A2); a stop limit the market fell
//             through is cancelled and refilled at the new price.  Buys are halted while selling.
//   blind     a held basket without a verified NAV for 5 minutes in regular hours alerts (then every 15).
#pragma once

#include "engine/bot_lifecycle.hpp"
#include "engine/etf/etf_bot_basket.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gt::engine::etf {

std::vector<EngineEvent> fire_etf_tranche(EngineContext& ctx, OrderGateway& gw, const storage::BotConfig& bot, std::int64_t tranche_index,
                                          const EtfMarket& m, const std::string& reason, bool planned_offhours = false,
                                          const std::string& idempotency_key = {}, bool raise_on_cash = false);
std::vector<EngineEvent> fire_etf_tier(EngineContext& ctx, OrderGateway& gw, const storage::BotConfig& bot, std::int64_t tier,
                                       const EtfMarket& m, const std::string& reason);
// One evaluation pass of a custom-ETF bot (wired into evaluate_bot).
std::vector<EngineEvent> evaluate_etf_bot(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id);
// create_bot with custom_etf_id.
CreateBotResult create_etf_bot(EngineContext& ctx, OrderGateway& gw, const CreateBotRequest& req);

}  // namespace gt::engine::etf
