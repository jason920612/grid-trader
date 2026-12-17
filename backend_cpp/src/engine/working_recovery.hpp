#pragma once

#include "core/civil_time.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_updates.hpp"
#include "engine/tentative_price.hpp"
#include "engine/working_evidence.hpp"

namespace gt::engine {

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
    if (ctx.db().get_kv("evidence_pending:" + o.id) == kUsFillTimestamps) return;
    ctx.db().atomic([&] {
        o.tentative_fill_price = o.pricing_requires_deals = false;
        ctx.db().delete_kv("price_conflict:" + o.id);
        ctx.db().delete_kv("deals_gross_pending:" + o.id);
        ctx.db().delete_kv("evidence_pending:" + o.id);
        ctx.db().delete_kv("unverified_cancel:" + o.id);
        ctx.db().save_order(o);
    });
}

}  // namespace gt::engine
