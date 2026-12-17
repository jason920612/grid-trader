// GridTrader route C - M4-Fix-2 P1-23 custom-ETF bot user exits (backend/engine/etf_bot.py
// _place_manual_etf_bot_order / _manual_etf_buy / _manual_etf_sell / _transfer_etf_bot_shares_to_manual and the
// strategy_engine.delete_bot ETF branches).
//
//   manual order  POST /api/bots/{id}/manual-order on an ETF bot: an earlier send under the same key replays its
//                 constituent orders (key|SYMBOL|n); the basket must be priceable (market_blocker); a live broker that
//                 is down returns broker_unhealthy_alert / _suppressed (503 at the route).
//     BUY         paused / buy-paused refused; no share count; no budget = the next unfired waiting batch
//                 (fire_etf_tranche, cash gate raises); budget = plan_basket_buy at today's prices (every constituent
//                 >= 1 share, else the suggested minimum), the whole basket cash-gated first.
//     SELL        quantity <= held; ratio = sell_ratio_pct | quantity / held | 100 %.  100 % first goes sell-only
//                 (halt_bot_buys, every queued row cancelled, every basket halted, every open order of the bot
//                 cancelled); allocate_rebalancing_sell over each constituent's FREE shares (in-flight sells and the
//                 TW T+0 lock excluded) -> send_etf_basket (manual_bot legs through OrderGateway: kill switch,
//                 disposition reserve, odd-lot pricing, idempotency key|SYMBOL|n).
//     result      the etf_bot_basket_sent payload; nothing sent at all -> EngineError; saved under the key as
//                 kind "manual_bot".
//   close         close_bot of an ETF bot (C++ command): the same full sell-all basket after the bot is paused.
//   delete        delete_bot ?transfer_shares_to_manual=true moves every held constituent into the manual position
//                 (shares, avg cost 2 dp, cost basis, realized PnL kept) inside the caller's transaction.
#pragma once

#include "engine/etf/etf_bot_basket.hpp"

#include <optional>
#include <string>

namespace gt::engine::etf {

void refresh_manual_basket_queue(EngineContext& ctx, const std::string& key, Json& receipt);
std::optional<Json> replay_manual_etf_trigger(EngineContext& ctx, const std::string& bot_id,
                                              core::Action action, const std::string& key);

// _place_manual_etf_bot_order (the caller already checked the kill switch, regular hours and the idempotency cache).
Json place_manual_etf_bot_order(EngineContext& ctx, OrderGateway& gw, const storage::BotConfig& bot, core::Action action,
                                std::optional<std::int64_t> quantity, std::optional<Ratio> sell_ratio_pct,
                                std::optional<Money> budget, const std::string& idempotency_key);

// close_bot pre-check (before anything is paused): the regular-hours refusal of a one-tap ETF order and the basket
// market blocker.  Throws EngineError.
void assert_etf_exit_sendable(EngineContext& ctx, const storage::BotConfig& bot);
// Sell every free constituent share (after the caller paused the bot).  nullopt when nothing is sellable now.
std::optional<EngineEvent> sell_all_etf_bot(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, const std::string& label,
                                            const std::string& idempotency_key);

// delete_bot refusal text: "NVDA 3 股、AVGO 2 股".
std::string etf_held_text(const storage::BotConfig& bot);
// _transfer_etf_bot_shares_to_manual: must run inside the caller's LedgerDb::atomic().
void transfer_etf_bot_shares_to_manual(EngineContext& ctx, const storage::BotConfig& bot);

}  // namespace gt::engine::etf
