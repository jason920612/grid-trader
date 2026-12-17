// GridTrader route C - M4-A startup crash recovery (see recovery.hpp).
#include "engine/recovery.hpp"

#include "core/text.hpp"
#include "engine/bot_legs.hpp"
#include "engine/bot_rules.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_gateway.hpp"
#include "engine/order_sync.hpp"
#include "engine/position_protections.hpp"
#include "engine/unknown_orders.hpp"

namespace gt::engine {

RecoveryReport run_startup_recovery(EngineContext& ctx) {
    RecoveryReport rep;
    ctx.set_recovery_complete(false);
    rep.kill_marker_restored = ctx.kill().restore_from_marker();
    // P1-07: restore in-memory kill latch from persisted SQLite flag (fail-closed on DB read error) so
    // lock-free EventDispatcher filtering and all entry guards stay active immediately after restart.
    if (!ctx.kill().latched()) {
        try {
            if (ctx.db().kill_switch_flag()) ctx.kill().restore_persisted_latch();
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Error, "startup_kill_flag_read_failed", {{"error", std::string(e.what())}});
            ctx.kill().engage();
        }
    }
    flush_unsent_rollbacks(ctx);
    // P1-21 + V-P1-17: for configured non-paper Shioaji accounts whose broker is not healthy yet, keep
    // recovery_complete=false (blocking OrderGateway, Monitor strategy stages, and EventDispatcher) and defer
    // PendingSubmit -> Unknown conversion until broker login & trade sync genuinely succeed.
    bool broker_healthy = true;
    bool has_creds = false;
    if (!ctx.profile().paper) {
        try {
            // REG-P1-01: allow entering startup recovery when session is live & non-degraded even if resync_pending_=true;
            // the exit gate below still strictly requires ctx.broker().is_healthy() AFTER complete_strand_resync(sync_gen).
            broker_healthy = ctx.broker().session_connected_for_recovery();
        } catch (const std::exception&) {
            broker_healthy = false;
        }
        try {
            const auto s = ctx.settings();
            has_creds = !core::text::py_strip(s.shioaji_api_key).empty() && !core::text::py_strip(s.shioaji_secret_key).empty();
        } catch (const std::exception& e) {
            // V-P1-12: Fail-Closed when settings/config cannot be read — NEVER open recovery or mutate orders!
            log_event(core::LogLevel::Error, "startup_settings_read_failed", {{"error", std::string(e.what())}});
            ctx.touch();
            return rep;
        }
        if (ctx.secrets_decrypt_failed()) {
            // V-P1-12: unreadable/corrupt secrets file -> treat as configured & Fail-Closed until resolved.
            log_event(core::LogLevel::Error, "startup_secrets_decrypt_failed", {});
            has_creds = true;
            if (!broker_healthy) {
                ctx.touch();
                return rep;
            }
        }
        if (!broker_healthy && has_creds) {
            ctx.touch();
            return rep;
        }
        // V-P1-12 defense-in-depth: never mark recovery_complete or convert PendingSubmit/Processing while a non-paper
        // broker is unhealthy if ANY open order or Processing comp exists in the ledger!
        if (!broker_healthy) {
            const auto open_chk = ctx.db().list_open_orders_safe();
            const auto proc_chk = ctx.db().list_compensation_orders_safe(std::string("processing"));
            if (!open_chk.valid.empty() || !open_chk.corrupt.empty() || !proc_chk.valid.empty() || !proc_chk.corrupt.empty()) {
                log_event(core::LogLevel::Warn, "startup_recovery_deferred_inflight_unhealthy", {});
                ctx.touch();
                return rep;
            }
        }
    }
    const bool strict_broker_sync = !ctx.profile().paper && (has_creds || broker_healthy);
    bool recovery_had_err = false;
    std::vector<std::string> pending_ids;
    // D06-P1-6 + V-12: isolate corrupt rows so healthy orders/protections still recover, while keeping
    // recovery_complete = false (Fail-Closed) at the gate when strict_broker_sync is active!
    const auto open_safe = ctx.db().list_open_orders_safe();
    for (const auto& c : open_safe.corrupt) {
        log_event(core::LogLevel::Error, "startup_corrupt_open_order",
                  {{"order_id", c.id}, {"symbol", c.label}, {"status", c.status}, {"error", c.error}});
    }
    if (!open_safe.corrupt.empty()) {
        recovery_had_err = true;
        if (strict_broker_sync) {
            Json p = Json::object();
            p["corrupt_count"] = open_safe.corrupt.size();
            p["reason"] = "啟動復原偵測到 " + std::to_string(open_safe.corrupt.size()) + " 筆在途委託資料損毀，圈存狀態尚待確認。已暫停交易，無法自動修復，請核對券商掛單與帳本。";
            rep.events.push_back(make_event("startup_recovery_corrupt_orders", std::move(p)));
            ctx.emit_and_notify(rep.events.back());
        }
    }
    for (const auto& o : open_safe.valid) {
        if (o.status == core::OrderStatus::PendingSubmit) pending_ids.push_back(o.id);
    }
    rep.pending_found = static_cast<std::int64_t>(pending_ids.size());
    if (!pending_ids.empty()) {
        bool unk_had_err = false;
        try {
            auto evs = reconcile_unknown_orders(ctx, strict_broker_sync, &unk_had_err);  // V-P1-17 + V-12
            rep.events.insert(rep.events.end(), evs.begin(), evs.end());
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Error, "startup_unknown_reconcile_failed", {{"error", std::string(e.what())}});
            ctx.touch();
            return rep;  // keep recovery_complete = false for deferred_recovery retry
        }
        if (unk_had_err) {
            recovery_had_err = true;
            log_event(core::LogLevel::Error, "startup_unknown_settle_had_errors", {});
        }
    }
    for (const auto& id : pending_ids) {
        auto o = ctx.db().get_order_by_id(id);
        if (!o) continue;
        if (o->status != core::OrderStatus::PendingSubmit) {
            ++rep.pending_bound;
            continue;
        }
        ctx.db().atomic([&] {
            set_status(*o, core::OrderStatus::Unknown);
            o->updated_at = ctx.now_iso();
            o->note += " | 重啟後無法確認委託是否送達，仍保留圈存。系統會自動對帳，不會重送。請至" +
                       std::string(ctx.profile().broker_check_hint()) + "核對掛單與成交，確認前請勿重複下單。";
            ctx.db().save_order(*o);
            set_bot_leg_status(ctx, *o, LegStatus::Unknown, o->id);
        });
        ++rep.pending_to_unknown;
        Json p = Json::object();
        p["order"] = order_json(*o);
        p["reason"] = "重啟後無法確認委託是否送達，仍保留圈存。系統會自動對帳，不會重送。請至" +
                      std::string(ctx.profile().broker_check_hint()) + "核對委託及成交紀錄，確認前請勿重複下單。";
        rep.events.push_back(make_event("order_unknown", std::move(p)));
        ctx.emit_and_notify(rep.events.back());
    }
    bool sync_had_err = false;
    const std::int64_t sync_gen = ctx.broker().session_generation();
    try {
        auto evs = sync_broker_orders(ctx, false, strict_broker_sync, &sync_had_err);
        rep.events.insert(rep.events.end(), evs.begin(), evs.end());
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "startup_sync_failed", {{"error", std::string(e.what())}});
        if (strict_broker_sync) {
            ctx.touch();
            return rep;  // V-P1-17: NEVER Fail-Open recovery_complete when broker order sync failed
        }
    }
    if (sync_had_err) {
        recovery_had_err = true;
        log_event(core::LogLevel::Error, "startup_sync_had_errors", {});
    } else if (!recovery_had_err) {
        ctx.broker().complete_strand_resync(sync_gen);  // P1-04 + REG-P1-01: release broker resync lock once SQLite settled cleanly
    }
    // D06-P2-1 + V-P0-01: recover stuck Processing comps FIRST so crashed comp-pprot-* transitions to Failed/Executed
    // BEFORE reconcile_position_protections attaches any Unknown/Submitted child orders (eliminating WatcherSet blind window!).
    bool proc_had_err = false;
    try {
        auto cevs = recover_stuck_processing(ctx, &proc_had_err);
        rep.events.insert(rep.events.end(), cevs.begin(), cevs.end());
        auto mevs = migrate_legacy_resting(ctx);
        rep.events.insert(rep.events.end(), mevs.begin(), mevs.end());
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "startup_comp_recovery_failed", {{"error", std::string(e.what())}});
        if (strict_broker_sync) recovery_had_err = true;
    }
    if (proc_had_err) {
        recovery_had_err = true;
        log_event(core::LogLevel::Error, "startup_comp_recovery_had_errors", {});
    }
    try {
        auto pevs = reconcile_position_protections(ctx);
        rep.events.insert(rep.events.end(), pevs.begin(), pevs.end());
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "startup_pprot_reconcile_failed", {{"error", std::string(e.what())}});
        if (strict_broker_sync) recovery_had_err = true;
    }
    // D06-P2-1 + P2-25: sweep stale-cycle open bot orders (cycle_count is 1-indexed -> > 1, skip cooling CancelPending)
    try {
        const auto migrated = retry_cycle_cancels(ctx);
        rep.events.insert(rep.events.end(), migrated.begin(), migrated.end());
        std::map<std::string, std::int64_t> bot_cycles;
        for (const auto& b : ctx.db().list_bots_safe().valid) bot_cycles[b.id] = b.cycle_count;
        for (const auto& o : ctx.db().list_open_orders_safe().valid) {
            if (!o.bot_id) continue;
            if (o.status == core::OrderStatus::CancelPending && cancel_cooldown_active(ctx, o)) continue;
            const auto it = bot_cycles.find(*o.bot_id);
            const bool stale_cycle = it != bot_cycles.end() &&
                                     ((o.cycle_count && *o.cycle_count < it->second) ||
                                      (!o.cycle_count && it->second > 1 && o.leg_type.has_value()));
            if (stale_cycle) {
                try {
                    auto cevs = request_cancel_order(ctx, o.id, "啟動復原時撤銷上一輪策略遺留的委託").events;
                    rep.events.insert(rep.events.end(), cevs.begin(), cevs.end());
                } catch (const std::exception& ce) {
                    log_event(core::LogLevel::Error, "startup_stale_cycle_cancel_failed",
                              {{"order_id", o.id}, {"error", std::string(ce.what())}});
                }
            }
        }
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "startup_stale_cycle_sweep_failed", {{"error", std::string(e.what())}});
    }
    // P1-5: sweep durable dup_cancel:* markers on startup so crashed/pending duplicate rolled children are cancelled at once.
    try {
        for (const auto& [k, parent_oid] : ctx.db().list_kv_prefix("dup_cancel:")) {
            const std::string cid_oid = k.substr(11);
            const auto co = ctx.db().get_order_by_id(cid_oid);
            if (!co || core::is_terminal(co->status)) {
                ctx.db().delete_kv(k);
                continue;
            }
            if (co->broker_order_id.empty()) continue;
            try {
                auto cevs = request_cancel_order(ctx, cid_oid, "啟動復原：補撤原委託 " + parent_oid + " 之重複衍生委託").events;
                rep.events.insert(rep.events.end(), cevs.begin(), cevs.end());
            } catch (const std::exception& ce) {
                log_event(core::LogLevel::Error, "startup_dup_cancel_failed", {{"order_id", cid_oid}, {"error", std::string(ce.what())}});
            }
        }
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "startup_dup_cancel_sweep_failed", {{"error", std::string(e.what())}});
    }
    // V-P1-21 + V-12: NEVER open the gateway on strict live/sim startup recovery while broker is unhealthy or ANY error occurred!
    if (strict_broker_sync && (recovery_had_err || !ctx.broker().is_healthy())) {
        if (!ctx.broker().is_healthy()) log_event(core::LogLevel::Error, "startup_recovery_broker_unhealthy", {});
        ctx.touch();
        return rep;
    }
    // P1-2: on live/sim TW intraday restart, synchronously run corporate-action check BEFORE opening recovery_complete
    // so EventDispatcher's very first tick can never trigger unscaled bot/protection lines on an ex-dividend day!
    if (ctx.market() == core::Market::TW && !ctx.profile().paper && ctx.broker().is_healthy()) {
        try {
            auto ca_evs = check_tw_corporate_actions(ctx);
            rep.events.insert(rep.events.end(), ca_evs.begin(), ca_evs.end());
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Error, "startup_corp_action_check_failed", {{"error", std::string(e.what())}});
        }
    }
    ctx.touch();
    ctx.set_recovery_complete(true);
    return rep;
}

}  // namespace gt::engine
