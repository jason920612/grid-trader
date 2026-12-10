// GridTrader route C - M4-A manual orders: one-tap manual BUY / SELL for a bot (strategy_engine.py
// place_manual_bot_order, leg_type `manual_bot`) and the shared TW leg-splitting submitter used by spot orders.
//
// Every leg goes through OrderGateway (kill switch, guards, cash gate / free shares, PendingSubmit pre-write).
// TW quantities follow the ONE split rule (whole lots in <= 499-lot Common orders + the remainder as ONE
// IntradayOdd order, sent together); an odd-lot limit is priced from the odd-lot book (live brokers).
// Idempotency: a replayed key returns the live state of the legs it created (`{key}|twleg|{i}` per leg), never a
// second order.
#pragma once

#include "engine/order_gateway.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

struct ManualOrderRequest {
    std::string symbol;
    core::Action action{core::Action::Buy};
    Shares quantity;
    storage::OrderKind order_type{storage::OrderKind::Lmt};
    std::optional<Px> limit_price;
    storage::TifType tif{storage::TifType::Day};
    std::string note;
    std::string idempotency_key;
    bool queue_for_open{false};
};

struct LegPlan {
    Shares quantity;
    Px limit_price;
};

// Splits (TW) and submits every leg of `base` through the gateway; returns the per-leg outcomes and a summary json.
Json submit_split_order(EngineContext& ctx, OrderGateway& gw, const storage::OrderRecord& base, const std::vector<LegPlan>& legs,
                        OrderOrigin origin, const std::string& idempotency_key, const std::string& exclude_comp_id = {});
// Python-shaped legs for a quantity (US: one leg; TW: whole-lot chunks + one odd leg; odd leg is book-priced ONLY when
// adjust_odd_lot == true for marketable orders — passive user limit orders keep their exact limit unchanged).
std::vector<LegPlan> plan_legs(EngineContext& ctx, core::Action action, Shares qty, const std::string& symbol, Px limit, Px quote_ref,
                               bool adjust_odd_lot = false);
// Live replay of the legs an idempotency key created (nullopt when the key is new).
// V-P1-08: preserves multi-leg Rejected rows by default (matching single-leg idempotency); only protection crash
// recovery explicitly passes ignore_rejected = true.
std::optional<Json> replay_legs(EngineContext& ctx, const std::string& idempotency_key, Shares requested,
                                bool ignore_rejected = false);

Json place_manual_bot_order(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, const ManualOrderRequest& req);
Json manual_order_status(EngineContext& ctx, const std::string& order_id);

}  // namespace gt::engine
