// Shared cancel dispatch evidence and operator-facing outcome.
#include "engine/order_cancel.hpp"

#include "core/text.hpp"
#include <set>

namespace gt::engine {
using core::OrderStatus;
using broker::CancelDispatchState;

namespace {
constexpr std::string_view kCyclePending = "cycle_cancel_pending:";

std::set<std::string> pending_ids(const std::string& raw) {
    const auto ids = Json::parse(raw, nullptr, false);
    if (!ids.is_array()) throw EngineError("換輪待撤委託資料損毀，請核對券商委託");
    return ids.get<std::set<std::string>>();
}
}  // namespace

// Called inside the same fill transaction that migrates the order to the new cycle.
void remember_cycle_cancel(EngineContext& ctx, const std::string& bot_id, const std::string& order_id) {
    const auto key = std::string(kCyclePending) + bot_id;
    auto ids = pending_ids(ctx.db().get_kv(key).value_or("[]"));
    if (ids.insert(order_id).second) ctx.db().set_kv(key, Json(ids).dump(), ctx.now_iso());
}

std::vector<EngineEvent> retry_cycle_cancels(EngineContext& ctx, const std::optional<std::string>& bot_id) {
    std::vector<EngineEvent> events;
    for (const auto& [key, raw] : ctx.db().list_kv_prefix(std::string(kCyclePending))) {
        const auto owner = key.substr(kCyclePending.size());
        if (bot_id && owner != *bot_id) continue;
        for (const auto& id : pending_ids(raw)) {
            auto row = ctx.db().get_order_by_id(id);
            if (!row || row->bot_id != owner || row->action != core::Action::Buy) continue;
            if (!core::is_terminal(row->status)) {
                if (row->broker_order_id.empty() || ((row->cancel_attempts || row->status == OrderStatus::CancelPending) &&
                    cancel_cooldown_active(ctx, *row))) continue;
                const auto result = try_cancel_order(ctx, id, "已清倉換輪，自動撤銷舊輪買單剩餘股數");
                if (result) events.insert(events.end(), result->events.begin(), result->events.end());
            }
            // The cancel's own sync can have appended new rows. Remove only confirmed terminals.
            ctx.db().atomic([&] {
                const auto current = ctx.db().get_order_by_id(id);
                if (!current || current->bot_id != owner || !core::is_terminal(current->status)) return;
                auto ids = pending_ids(ctx.db().get_kv(key).value_or("[]"));
                if (!ids.erase(id)) return;
                if (ids.empty()) ctx.db().delete_kv(key);
                else ctx.db().set_kv(key, Json(ids).dump(), ctx.now_iso());
            });
        }
    }
    return events;
}

void add_cancel_dispatch(Json& result, CancelDispatchState state) {
    result["cancel_dispatched"] = state == CancelDispatchState::Dispatched;
    result["cancel_outcome_unknown"] = state == CancelDispatchState::Unknown;
    switch (state) {
        case CancelDispatchState::Unsent: result["cancel_dispatch_state"] = "unsent"; return;
        case CancelDispatchState::Dispatched: result["cancel_dispatch_state"] = "dispatched"; return;
        case CancelDispatchState::Unknown: result["cancel_dispatch_state"] = "unknown"; return;
    }
}

std::string cancel_dispatch_message(CancelDispatchState state) {
    switch (state) {
        case CancelDispatchState::Unsent: return "撤單請求未送出";
        case CancelDispatchState::Dispatched: return "撤單請求已送出";
        case CancelDispatchState::Unknown: return "撤單請求是否送達仍不明";
    }
    throw std::logic_error("unknown cancel dispatch state");
}

std::optional<storage::OrderRecord> find_cancel_order(EngineContext& ctx, const std::string& id) {
    if (auto o = ctx.db().get_order_by_id(id)) return o;
    const auto list = ctx.db().list_orders_by_broker_id(id);
    if (list.size() == 1U) return list.front();
    if (list.size() > 1U) {
        throw EngineError("券商單號「" + id + "」對應多筆跨日委託，為避免誤撤其他委託，請改以本機委託編號操作");
    }
    return std::nullopt;
}

Json cancel_order_by_id(EngineContext& ctx, const std::string& order_id, const std::string& reason) {
    auto order = find_cancel_order(ctx, order_id);
    if (!order) throw EngineError("找不到該筆委託單");
    // Audit P1-2: a cancelled `BestOpen` order still awaiting its replacement is stoppable by user cancel!
    if (order->status == OrderStatus::Cancelled && order->mkt_reprice_requested && !order->mkt_reprice_done) {
        order->user_cancel_requested = true;
        order->mkt_reprice_requested = false;
        order->mkt_reprice_done = true;
        order->updated_at = ctx.now_iso();
        ctx.db().save_order(*order);
        const std::string ref = order->broker_order_id.empty() ? order->id : order->broker_order_id;
        Json out = Json::object();
        out["ok"] = true;
        out["status"] = std::string(core::to_string(order->status));
        out["order"] = order_json(*order);
        add_cancel_dispatch(out, broker::CancelDispatchState::Unsent);
        out["cancelled_confirmed"] = true;
        out["cancel_pending"] = false;
        out["cancel_failed"] = false;
        out["message"] = "委託 " + ref + " 已停止自動追價，不會再送單或更動帳款。請核對先前成交。";
        Json ev = Json::object();
        ev["order"] = order_json(*order);
        ev["confirmed"] = true;
        ev["pending"] = false;
        ev["failed"] = false;
        ctx.emit(make_event("order_cancel_requested", std::move(ev)));
        return out;
    }
    if (order->status == OrderStatus::Filled || order->status == OrderStatus::Cancelled || order->status == OrderStatus::Rejected ||
        order->status == OrderStatus::Expired) {
        throw EngineError("委託已結束（" + core::text::order_status_zh(core::to_string(order->status)) +
                          "），不會再送出撤單或更動帳款。請重新整理並核對成交紀錄。");
    }
    CancelResult c;
    std::optional<std::string> hold;
    try {
        // Persist intent before the read-only sync, independently of evidence that a cancel was sent.
        if (!order->user_cancel_requested || order->mkt_reprice_requested ||
            (!order->next_cancel_retry_at && order->cancel_attempts == 0)) {
            if (!order->next_cancel_retry_at && order->cancel_attempts == 0) order->next_cancel_retry_at = ctx.now_iso();
            order->user_cancel_requested = true;
            order->mkt_reprice_requested = false;
            order->mkt_reprice_done = true;
            order->updated_at = ctx.now_iso();
            ctx.db().save_order(*order);
        }
        hold = hold_bot_leg_after_user_cancel(ctx, *order);
        c = request_cancel_order(ctx, order->id, reason);
    } catch (const storage::SqliteError& e) {
        // request_cancel_order retains any dispatch performed before a later ledger failure.
        log_event(core::LogLevel::Error, "cancel_intent_write_failed", {{"order_id", order->id}, {"error", std::string(e.what())}});
        c.failed = c.pending = c.ledger_update_failed = true;
    }
    auto fresh = *order;
    try {
        fresh = ctx.db().get_order_by_id(order->id).value_or(*order);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "cancel_refresh_failed", {{"order_id", order->id}, {"error", std::string(e.what())}});
        c.ledger_update_failed = c.failed = true;
    }
    ctx.notify(c.events);
    const std::string ref = fresh.broker_order_id.empty() ? fresh.id : fresh.broker_order_id;
    std::string msg;
    if (c.ledger_update_failed) {
        msg = cancel_dispatch_message(c.dispatch) + "。帳本更新失敗，無法確認圈存或自動重試狀態，請立即至券商核對掛單。";
    } else if (c.confirmed) {
        msg = "委託 " + ref + " 已確認結束，剩餘圈存已解除。不會再重試，請核對已成交股數。";
    } else if (c.failed || c.pending) {
        if (fresh.broker_order_id.empty()) {
            msg = "尚無券商單號，已保留圈存。對帳綁定單號後會自動補撤，請至券商確認是否仍有掛單。";
        } else if (fresh.status == OrderStatus::NeedsReview && ctx.db().get_kv("unverified_cancel:" + fresh.id)) {
            msg = cancel_dispatch_message(c.dispatch) + "。成交或撤單紀錄仍待核對，已保留剩餘圈存。系統會繼續對帳，請至券商確認成交與掛單。";
        } else {
            msg = cancel_dispatch_message(c.dispatch) + "，尚未確認撤銷，仍保留圈存。";
            const bool retry = fresh.next_cancel_retry_at && !fresh.manual_fill_reversed && !fresh.last_fractional_qty;
            msg += retry ? "系統會在確認仍有掛單後自動重試，請至券商確認。"
                         : "未確認自動重試排程，請至券商核對後按「重新查詢並撤單」。";
        }
    } else {
        msg = "委託狀態已更新為「" + core::text::order_status_zh(core::to_string(fresh.status)) +
              "」。撤單不會沖銷已成交款項，系統不再補撤，請核對成交及餘額。";
    }
    if (hold && fresh.status != OrderStatus::Filled) msg += "；機器人於 " + *hold + " 交易日結束前不會自動重掛此批（暫停再恢復機器人可立即解除）";
    Json out = Json::object();
    out["ok"] = !c.failed;
    out["status"] = std::string(core::to_string(fresh.status));
    out["order"] = order_json(fresh);
    add_cancel_dispatch(out, c.dispatch);
    out["cancelled_confirmed"] = c.confirmed;
    out["cancel_pending"] = c.pending;
    out["cancel_failed"] = c.failed;
    out["message"] = msg;
    Json ev = Json::object();
    ev["order"] = order_json(fresh);
    add_cancel_dispatch(ev, c.dispatch);
    ev["confirmed"] = c.confirmed;
    ev["pending"] = c.pending;
    ev["failed"] = c.failed;
    ctx.emit(make_event("order_cancel_requested", std::move(ev)));
    return out;
}

}  // namespace gt::engine
