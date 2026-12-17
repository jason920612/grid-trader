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

// Resolve inside the order transaction, including linked terminal confirmations.
void settle_manual_sale(EngineContext& ctx, const storage::OrderRecord& order, bool kill_switch, bool session_expired = false);
std::optional<EngineEvent> settle_session_expiry(EngineContext& ctx, storage::OrderRecord& order, bool kill_switch);
void emit_rolled_event(EngineContext& ctx, const std::optional<EngineEvent>& ev);
void recover_deferred_t1_plans(EngineContext& ctx);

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
    std::optional<Shares> expected_immediate_shares{};
    std::optional<Shares> expected_deferred_shares{};
    std::optional<std::string> expected_deferred_trade_date{};
};

struct SpotSellPlan {
    Shares held, reserved, locked, free, immediate, deferred;
    std::string target_date, reason;
    bool sufficient() const { return reason.empty(); }
};

SpotSellPlan plan_spot_sell(EngineContext& ctx, const ManualOrderRequest& req, const std::string& symbol,
                            bool will_queue, storage::TifType tif);
void check_confirmed_split(const ManualOrderRequest& req, const SpotSellPlan& plan);
class SplitPlanChanged : public ConflictError {
public:
    using ConflictError::ConflictError;
};
void validate_confirmed_split(const ManualOrderRequest& req);
bool before_deferred_exit(EngineContext& ctx, const storage::QueuedCompensationOrder& item);
struct LegPlan {
    Shares quantity;
    Px limit_price;
};

// Splits (TW) and submits every leg of `base` through the gateway; returns the per-leg outcomes and a summary json.
Json submit_split_order(EngineContext& ctx, OrderGateway& gw, const storage::OrderRecord& base, const std::vector<LegPlan>& legs,
                        OrderOrigin origin, const std::string& idempotency_key, const std::string& exclude_comp_id = {},
                        bool force_summary = false);
// Python-shaped legs for a quantity (US: one leg; TW: whole-lot chunks + one odd leg; odd leg is book-priced ONLY when
// adjust_odd_lot == true for marketable orders — passive user limit orders keep their exact limit unchanged).
std::vector<LegPlan> plan_legs(EngineContext& ctx, core::Action action, Shares qty, const std::string& symbol, Px limit, Px quote_ref,
                               bool adjust_odd_lot = false);
// Live replay of the legs an idempotency key created (nullopt when the key is new).
// V-P1-08: preserves multi-leg Rejected rows by default (matching single-leg idempotency); only protection crash
// recovery explicitly passes ignore_rejected = true.
std::optional<Json> replay_legs(EngineContext& ctx, const std::string& idempotency_key, Shares requested,
                                bool ignore_rejected = false, const Json& blocked = Json::array());

Money estimated_remaining_settlement(EngineContext& ctx, const storage::OrderRecord& o);
void check_tw_immediate_tif(EngineContext& ctx, const ManualOrderRequest& req, const market::MarketSessionInfo& sess);
Json place_manual_bot_order(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, const ManualOrderRequest& req);
Json manual_order_status(EngineContext& ctx, const std::string& order_id);

}  // namespace gt::engine
