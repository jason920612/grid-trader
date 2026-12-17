#pragma once

#include "core/civil_time.hpp"
#include "engine/bot_legs.hpp"
#include "engine/manual_orders.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_updates.hpp"
#include "engine/position_protections.hpp"
#include "engine/tentative_price.hpp"
#include "engine/working_evidence.hpp"

namespace gt::engine {

// An unreadable kill switch counts as active.
inline bool kill_engaged(EngineContext& ctx) {
    try { return ctx.kill().latched() || ctx.kill().is_active(); } catch (const std::exception&) { return true; }
}

// The broker's verdict on the whole order is known, so nothing is left to wait for.
inline void clear_order_locks(EngineContext& ctx, const std::string& id) {
    for (const char* lock : {"unverified_cancel:", "identity_conflict:", "pending_ack:"}) ctx.db().delete_kv(lock + id);
}

inline std::string preserved_cancel_retry_iso(EngineContext& ctx, const storage::OrderRecord& o, const std::string& now) {
    if (o.next_cancel_retry_at) {
        if (const auto t = core::parse_iso8601_utc_ms(*o.next_cancel_retry_at, core::NaiveTz::Utc); t && ctx.now_ms() < *t) {
            return *o.next_cancel_retry_at;
        }
    }
    return now;
}

// A live zero-fill confirmation cannot supply an average. Only retire the
// cancellation-only lock, never a real price dispute or a known execution.
inline void heal_empty_cancel_evidence(EngineContext& ctx, storage::OrderRecord& o,
                                       const broker::BrokerTradeStatus& upd,
                                       const std::optional<std::string>& price_lock) {
    if (o.filled_quantity.is_positive() || upd.filled_qty.is_positive() || o.manual_fill_reversed ||
        o.last_fractional_qty || o.broker_order_id.empty() ||
        (price_lock && *price_lock != "cancel_evidence") ||
        !is_affirmatively_working_trade(upd) || observed_execution_quantity(upd).is_positive() ||
        cancel_fill_floor(ctx, o).is_positive() ||
        (!ctx.profile().paper && !broker_trade_affirmatively_owns_order(ctx, o, upd, true))) return;
    const auto uv = ctx.db().get_kv("unverified_cancel:" + o.id);
    if (!price_lock && (!uv || uv->empty())) return;
    if (uv && !uv->empty() && *uv != "cancel_evidence_conflict" &&
        (o.user_cancel_requested || o.cancel_attempts > 0 || o.status == core::OrderStatus::CancelPending ||
         o.closure_cancel_date || o.mkt_reprice_requested || ctx.kill().is_active())) return;
    ctx.db().atomic([&] {
        o.tentative_fill_price = o.pricing_requires_deals = false;
        ctx.db().delete_kv("price_conflict:" + o.id);
        ctx.db().delete_kv("deals_gross_pending:" + o.id);
        ctx.db().delete_kv("evidence_pending:" + o.id);
        ctx.db().delete_kv("unverified_cancel:" + o.id);
        ctx.db().save_order(o);
    });
}

// The broker still lists an order held for review: resume it, or the cancellation it was waiting for.
inline EngineEvent resume_working_order(EngineContext& ctx, storage::OrderRecord& order, const std::string& now, bool kill_switch) {
    const bool user_or_kill_cancel = order.user_cancel_requested || kill_engaged(ctx);
    const bool must_cancel = user_or_kill_cancel || order.cancel_attempts > 0 || order.closure_cancel_date || order.mkt_reprice_requested;
    const std::string prev_st(core::to_string(order.status));
    ctx.db().atomic([&] {
        set_status(order, must_cancel ? core::OrderStatus::CancelPending
                          : order.filled_quantity.is_positive() ? core::OrderStatus::PartiallyFilled : core::OrderStatus::Submitted);
        clear_order_locks(ctx, order.id);
        if (must_cancel) {
            if (user_or_kill_cancel) order.user_cancel_requested = true;
            order.next_cancel_retry_at = preserved_cancel_retry_iso(ctx, order, now);
            order.note += " | 券商 API 重新確認委託仍在掛單中，已立即切回撤單中自動補撤";
        } else {
            order.note += " | 券商 API 重新確認委託仍在掛單中，已自動恢復狀態";
        }
        ctx.db().save_order(order);
        settle_manual_sale(ctx, order, kill_switch);
        set_bot_leg_status(ctx, order, must_cancel ? LegStatus::CancelPending : LegStatus::Submitted, order.broker_order_id);
    });
    ctx.touch();
    EngineEvent ev = make_event("order_reconciled", Json{{"order", order_json(order)}, {"previous_status", prev_st},
        {"reason", "券商 API 已重新確認委託 " + order.symbol + " (" + order.broker_order_id + ") 仍在掛單中，已自動解除異常鎖定"}});
    ctx.emit(ev);
    if (order.leg_type == storage::LegType::Spot || !order.bot_id) (void)reconcile_position_protections(ctx, order.symbol);
    return ev;
}

}  // namespace gt::engine
