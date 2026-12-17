#include "engine/comp_budget.hpp"
#include "engine/order_updates.hpp"
#include "engine/cash_gate.hpp"
#include "engine/reservations.hpp"
#include "storage/codec_comp.hpp"
#include "storage/ledger_db_engine.hpp"

namespace gt::engine {

// P0-1 + V-P1-03 + V-P1-04: shrink/cancel next-day Queued comps AND detect active/executed rolled comps so in-flight
// duplicate child orders are cancelled post-commit; uses _safe queries so a corrupt comp row NEVER rolls back a fill!
void reconcile_rolled_comps_on_fill(EngineContext& ctx, const storage::OrderRecord& order, Shares delta,
                                    const std::string& now, const storage::AppSettings& s,
                                    std::vector<EngineEvent>& alerts, std::vector<std::string>& cancel_child_oids) {
    if (!delta.is_positive()) return;
    const auto q_safe = ctx.db().list_compensation_orders_safe(std::string("queued"));
    if (!q_safe.corrupt.empty()) {
        log_event(core::LogLevel::Error, "rolled_comp_corrupt_during_fill",
                  {{"order_id", order.id}, {"corrupt_count", std::to_string(q_safe.corrupt.size())}});
    }
    for (auto c : q_safe.valid) {
        if (std::find(c.rolled_order_ids.begin(), c.rolled_order_ids.end(), order.id) == c.rolled_order_ids.end()) continue;
        if (storage::is_legacy_independent_split_link(c, order)) continue;
        const Shares old_qty = c.quantity;
        const Shares new_qty = max_shares(old_qty - delta, Shares{});
        if (!new_qty.is_positive()) {
            if (core::can_transition(c.status, core::CompStatus::CancelledUser)) c.status = core::CompStatus::CancelledUser;
            c.resolved_at = now;
            c.resolution_note = "原委託 " + order.id + " 延遲成交 " + fmt_qty(delta) +
                                " 股，剩餘股數歸零，已自動作廢隔日續掛補償單（防重複下單）";
            ctx.db().save_compensation_order(c, now);
            Json p = Json::object();
            p["item"] = storage::codec::encode_comp(c);
            p["order_id"] = order.id;
            p["symbol"] = order.symbol;
            p["reason"] = c.resolution_note;
            alerts.push_back(make_event("rolled_comp_cancelled_by_late_fill", std::move(p)));
        } else {
            if (c.action == core::Action::Buy && c.budget_cap_usd.is_positive()) {
                c.budget_cap_usd = reduced_comp_budget(ctx, c, new_qty, s);
            }
            c.quantity = new_qty;
            c.reason += "（原委託延遲成交 " + fmt_qty(delta) + " 股，已自動扣減待補數量）";
            ctx.db().save_compensation_order(c, now);
        }
    }
    // V-P1-03 + P1-1: check processing / resting_limit / executed / failed (unknown_reconcile) rolled comps!
    for (const char* st : {"processing", "resting_limit", "executed", "failed"}) {
        const auto safe = ctx.db().list_compensation_orders_safe(std::string(st));
        if (!safe.corrupt.empty()) {
            log_event(core::LogLevel::Error, "rolled_comp_active_corrupt_during_fill",
                      {{"status", std::string(st)}, {"corrupt_count", std::to_string(safe.corrupt.size())}});
        }
        for (const auto& c : safe.valid) {
            if (std::find(c.rolled_order_ids.begin(), c.rolled_order_ids.end(), order.id) == c.rolled_order_ids.end()) {
                continue;
            }
            if (storage::is_legacy_independent_split_link(c, order)) continue;
            Json child_ids = Json::array();
            for (auto co : ctx.db().find_orders_by_comp_id(c.id)) {
                if (co.id == order.id) continue;
                child_ids.push_back(co.id);
                if (!core::is_terminal(co.status)) {
                    // P1-5: atomically persist cancel intent on child order AND durable dup_cancel KV inside the fill
                    // transaction so crash/error/Unknown child orders are guaranteed to be cancelled on sync/recovery!
                    if (!co.user_cancel_requested) {
                        co.user_cancel_requested = true;
                        co.updated_at = now;
                        co.note += " | 原委託 " + order.id + " 延遲成交，自動標記補撤重複衍生單";
                        ctx.db().save_order(co);
                    }
                    ctx.db().set_kv("dup_cancel:" + co.id, order.id, now);
                    if (std::find(cancel_child_oids.begin(), cancel_child_oids.end(), co.id) == cancel_child_oids.end()) {
                        cancel_child_oids.push_back(co.id);
                    }
                }
            }
            Json p = Json::object();
            p["item"] = storage::codec::encode_comp(c);
            p["order_id"] = order.id;
            p["symbol"] = order.symbol;
            p["filled_quantity"] = delta.count();
            p["child_order_ids"] = std::move(child_ids);
            p["reason"] = "原委託 " + order.id + " 延遲成交 " + fmt_qty(delta) + " 股，但續掛補償單 " + c.id +
                          " 已進入 " + std::string(st) + " 狀態；已自動觸發在途衍生單補撤，請立即核對成交與庫存！";
            alerts.push_back(make_event("rolled_comp_duplicate_order_alert", std::move(p)));
        }
    }
}

}  // namespace gt::engine
