// GridTrader route C - M4-C1 custom-ETF basket trade execution (strategy_engine.py trade_custom_etf).
//
//   idempotency  a client key K becomes one order key per leg "K|etf|SYM|ACT[|sub]" (the '|' delimiter can never
//                collide with a client key: keys containing '|' are refused); a replay is rebuilt from the live order
//                rows + the saved plan (etf_replay.hpp); a plan is persisted with the FIRST pre-written leg.
//   gates        kill switch (refused), broker health, no REBALANCE / SELL while orders or queued rows are in flight,
//                no BUY while an order is unclear; every constituent quote must be tradable (live accounts); the
//                anti-default cash gate must allow the basket (sufficient_funds).
//   queue        off-hours (or queue_for_open): one compensation row per executable leg written atomically with the
//                idempotency result, strictly FIFO (SELL legs before BUY legs on REBALANCE).
//   execution    TW legs expanded into the minimum-cost whole / odd-lot orders; legs sent SEQUENTIALLY through
//                OrderGateway (kill switch, guards, cash gate, free-share gate, PendingSubmit pre-write); a cash
//                shortfall skips that leg, an unverifiable balance / cash mismatch / kill switch / broker outage aborts
//                the rest, an unknown outcome aborts the rest (never blindly re-sent); paper fills settle atomically.
#pragma once

#include "engine/etf/etf_plan.hpp"
#include "engine/order_gateway.hpp"

#include <string>

namespace gt::engine::etf {

Json trade_custom_etf(EngineContext& ctx, OrderGateway& gw, const std::string& etf_id, const TradeRequest& req);

}  // namespace gt::engine::etf
