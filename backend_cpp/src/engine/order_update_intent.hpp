#pragma once

#include "engine/close_out.hpp"
#include "engine/intents.hpp"
#include "engine/order_updates.hpp"
#include "engine/typhoon.hpp"

namespace gt::engine {

// strategy_engine.py:7117-7120 / 7237-7244: a broker-reported cancel rolls the manual intent ONLY when the session was
// already closed when it arrived (natural expiry) or the engine pulled it for an observed closure (typhoon day).
inline std::optional<EngineEvent> roll_cancelled_intent(EngineContext& ctx, storage::OrderRecord& order, bool session_over) {
    try {
        if (ctx.kill().latched() || ctx.kill().is_active()) return std::nullopt;  // V-P1-03: no roll during kill switch
        if (session_over) return on_order_session_expired(ctx, order);
        if (order.closure_cancel_date) return roll_closure_cancelled_order(ctx, order);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "intent_rollover_failed", {{"order_id", order.id}, {"error", std::string(e.what())}});
    }
    return std::nullopt;
}

// M5-Fix P1-C: how an intent ends when the broker's cancel is not proven to be the close's natural expiry.
inline constexpr const char* kUnprovenCancelNote = "券商端已撤銷且最後確認有效時間距收盤超過 60 秒，為避免誤重掛已終止意圖，請確認";

// M5-Fix P1-C: may the broker's "cancelled" that arrived after the close roll this order's intent?  A typhoon-closure
// cancel, a paper order and an order the roll never touches keep the old rules; an intent order needs proof that it
// lived up to the close.  BrokerTradeStatus carries no broker status / cancel time (the slim sidecar trade only has
// status.order_datetime and deals[].ts), so rule (a) has nothing to read yet and the persisted stamp decides.
inline bool cancel_roll_proven(EngineContext& ctx, const storage::OrderRecord& order) {
    if (order.closure_cancel_date || !intent_seen_tracked(ctx, order)) return true;
    return intent_alive_at_close(ctx, order, std::nullopt);
}

// Ends the intent for good, like an operator close-out: user_cancel_requested is never rolled by any path.
inline void end_unproven_intent(storage::OrderRecord& order) {
    log_event(core::LogLevel::Warn, "intent_roll_unproven", {{"order_id", order.id}, {"broker_order_id", order.broker_order_id}});
    order.user_cancel_requested = true;
    order.note += std::string(" | ") + kUnprovenCancelNote;
}

inline void unproven_cancel_alert(EngineContext& ctx, const storage::OrderRecord& order) {
    Json p = Json::object();
    p["order"] = order_json(order);
    p["reason"] = kUnprovenCancelNote;
    ctx.emit_and_notify(make_event("order_cancelled", std::move(p)));
}

}  // namespace gt::engine
