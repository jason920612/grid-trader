// GridTrader route C - M4 audit fix 1: monitor broker health + critical alert routing (see broker_health.hpp).
#include "engine/broker_health.hpp"

#include "engine/position_protections.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/session_tw.hpp"

#include <algorithm>
#include <array>

namespace gt::engine {
namespace {

constexpr std::int64_t kUnhealthyRepeatMs = 600'000;  // 10 min between two "still down" pushes

std::string account_id(const EngineContext& ctx) { return std::string(core::to_string(ctx.account())); }

}  // namespace

bool has_broker_credentials(EngineContext& ctx) {
    if (ctx.profile().paper) return true;
    if (!ctx.profile().shioaji) return false;
    const storage::AppSettings s = ctx.settings();
    return !core::text::py_strip(s.shioaji_api_key).empty() && !core::text::py_strip(s.shioaji_secret_key).empty();
}

std::optional<EngineEvent> report_broker_health_transition(EngineContext& ctx) {
    if (ctx.profile().paper) return std::nullopt;
    auto& rt = ctx.runtime();
    broker::IBroker& b = ctx.broker();
    if (b.is_healthy()) {
        if (!rt.broker_was_unhealthy) return std::nullopt;
        rt.broker_was_unhealthy = false;
        const auto st = b.get_status();
        Json p = Json::object();
        p["event"] = "broker_recovered_alert";
        p["broker_type"] = account_id(ctx);
        const std::string safe_acct = st.account_id.empty() ? account_id(ctx)
                                                            : core::text::sanitize_sensitive_text(st.account_id);
        p["message"] = "券商連線已恢復正常（" + safe_acct + "），自動交易與對帳恢復執行";
        EngineEvent ev = make_event("broker_recovered_alert", std::move(p));
        ctx.emit_and_notify(ev);
        return ev;
    }
    const auto st = b.get_status();
    if (b.applies_sinopac_maintenance_silence() && market::is_sinopac_maintenance_window(ctx.now_ms())) {
        return std::nullopt;  // broker_unhealthy_suppressed: silent back-off reconnect, no emergency alert
    }
    const std::int64_t now = ctx.mono_ms();
    const bool notify = !rt.broker_was_unhealthy || !rt.last_broker_unhealthy_alert_mono ||
                        now - *rt.last_broker_unhealthy_alert_mono >= kUnhealthyRepeatMs;
    rt.broker_was_unhealthy = true;
    if (!notify) return std::nullopt;
    rt.last_broker_unhealthy_alert_mono = now;
    Json p = Json::object();
    p["event"] = "broker_unhealthy_alert";
    p["broker_type"] = account_id(ctx);
    p["message"] = "券商連線異常或降級（" + core::text::sanitize_sensitive_text(st.message) +
                   "），暫停自動送單與同步且不累進機器人拒單次數";
    EngineEvent ev = make_event("broker_unhealthy_alert", std::move(p));
    ctx.emit_and_notify(ev);
    return ev;
}

std::optional<EngineEvent> maybe_emit_ca_expiry_warning(EngineContext& ctx) {
    if (ctx.profile().paper) return std::nullopt;
    broker::BrokerConnectionStatus st;
    try {
        st = ctx.broker().get_status();
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (!st.ca_expiry_warning) return std::nullopt;
    const bool expired = st.ca_expired;
    const auto tw = core::to_taipei(ctx.now_ms());
    const std::string key = std::string(expired ? "exp" : "warn") + ":" + core::to_iso(tw.local.date) + ":" +
                            std::to_string(expired ? tw.local.time.hour / 6 : 0);
    auto& rt = ctx.runtime();
    if (key == rt.ca_warn_last_key) return std::nullopt;
    rt.ca_warn_last_key = key;
    const std::string exp_at = st.ca_expire_at.value_or("未知");
    const std::string days = st.ca_days_left ? std::to_string(*st.ca_days_left) : std::string("None");
    Json p = Json::object();
    const char* kind = expired ? "ca_expired_alert" : "ca_expiry_warning";
    p["event"] = kind;
    p["ca_expire_at"] = exp_at;
    p["ca_days_left"] = st.ca_days_left ? Json(*st.ca_days_left) : Json();
    p["reason"] = expired ? "永豐 CA 憑證已過期（" + exp_at + "），所有委託（含停利出場）都無法送出，請立即至永豐更新憑證並重新連線！"
                          : "永豐 CA 憑證將於 " + exp_at + " 到期（剩 " + days + " 天），請於 30 天內至永豐更新，避免自動交易中斷";
    EngineEvent ev = make_event(kind, std::move(p));
    ctx.emit_and_notify(ev);
    return ev;
}

BrokerHealthReport monitor_broker_health(EngineContext& ctx) {
    BrokerHealthReport r;
    if (ctx.profile().paper) return r;
    broker::IBroker& b = ctx.broker();
    bool connected = false;
    try {
        connected = b.get_status().connected;
    } catch (const std::exception&) {
        connected = false;
    }
    if (!has_broker_credentials(ctx) && !connected) return r;  // nothing to connect (no keys, never logged in)
    r.probed = true;
    bool unhealthy = !b.is_healthy();
    if (!unhealthy && !b.check_session_health()) unhealthy = true;
    if (unhealthy || !b.is_healthy()) {
        r.reconnect_attempted = true;
        r.reconnected = b.ensure_connected_nonblocking();
        if (r.reconnected) ctx.runtime().last_reconcile_mono.reset();  // re-verify positions & cash right away
    }
    if (auto ev = report_broker_health_transition(ctx)) r.events.push_back(*ev);
    if (auto ev = maybe_emit_ca_expiry_warning(ctx)) r.events.push_back(*ev);
    return r;
}

std::vector<EngineEvent> route_reconcile_alerts(EngineContext& ctx, const Json& recon) {
    std::vector<EngineEvent> out;
    if (ctx.profile().paper || !recon.is_object()) return out;  // main.py reconciles non-paper accounts only
    auto& rt = ctx.runtime();
    const std::string status = recon.value("status", std::string());
    const Json cash = recon.contains("cash") && recon["cash"].is_object() ? recon["cash"] : Json::object();
    const std::string cash_status = cash.value("status", std::string());
    if (status == "mismatch") {
        std::string cash_sig;
        if (cash_status == "unverified") {
            cash_sig = rt.last_mismatch_cash_sig.empty() ? std::string("unverified") : rt.last_mismatch_cash_sig;
        } else {
            const Json adj = cash.value("adjusted_diff_usd", Json());
            cash_sig = (adj.is_null() ? cash.value("diff_usd", Json()) : adj).dump();
            rt.last_mismatch_cash_sig = cash_sig;
        }
        const std::string sig = recon.value("mismatches", Json::array()).dump() + "|" + cash_sig;
        if (sig != rt.last_mismatch_sig) {
            rt.last_mismatch_sig = sig;
            out.push_back(make_event("reconcile_mismatch_alert", recon));
        }
    } else if (status == "matched" || status == "ok") {
        if (cash_status != "unverified") {
            const bool had = !rt.last_mismatch_sig.empty();
            rt.last_mismatch_sig.clear();
            rt.last_mismatch_cash_sig.clear();
            if (had) out.push_back(make_event("reconcile_recovered_alert", recon));
        }
        if (cash.value("auto_synced", false) && !cash.value("fee_rebate_adjusted", false)) {
            Json p = Json::object();
            p["event"] = "cash_reconciled";
            p["message"] = cash.value("message", std::string());
            out.push_back(make_event("cash_reconciled", std::move(p)));
        }
    }
    if (!out.empty()) ctx.notify(out);  // Telegram only (enqueue_telegram_html); the WS already has account_mismatch
    return out;
}

std::vector<EngineEvent> report_corrupt_rows(EngineContext& ctx) {
    std::vector<EngineEvent> out;
    auto& seen = ctx.runtime().alerted_corrupt_rows;
    const auto push = [&](const std::string& key, EngineEvent ev) {
        if (!seen.insert(key).second) return;
        ctx.emit_and_notify(ev);
        out.push_back(std::move(ev));
    };
    for (const auto& row : ctx.db().list_bots_safe().corrupt) {
        Json p = Json::object();
        p["event"] = "corrupt_bot_row_detected";
        p["bot_id"] = row.id;
        p["symbol"] = row.label;
        p["status"] = row.status;
        p["error"] = row.error;
        push("bot:" + row.id, make_event("corrupt_bot_row_detected", std::move(p)));
    }
    for (const auto& row : ctx.db().list_custom_etfs_safe().corrupt) {
        Json p = Json::object();
        p["event"] = "corrupt_custom_etf_row_detected";
        p["etf_id"] = row.id;
        p["ticker"] = row.label;
        p["error"] = row.error;
        push("etf:" + row.id, make_event("corrupt_custom_etf_row_detected", std::move(p)));
    }
    for (const auto& row : ctx.db().list_manual_positions_safe().corrupt) {
        const std::string sym = row.label.empty() ? row.id : row.label;
        Json p = Json::object();
        p["event"] = "corrupt_manual_position_row_detected";
        p["symbol"] = sym;
        p["error"] = row.error;
        push("manual:" + sym, make_event("corrupt_manual_position_row_detected", std::move(p)));
    }
    for (const auto& row : ctx.db().list_reserved_orders_safe().corrupt) {
        Json p = Json::object();
        p["event"] = "corrupt_order_row_detected";
        p["order_id"] = row.id;
        p["symbol"] = row.label;
        p["status"] = row.status;
        p["error"] = row.error;
        push("order:" + row.id, make_event("corrupt_order_row_detected", std::move(p)));
    }
    // P1-23: surface corrupt compensation_queue rows via Telegram critical alert
    for (const auto& row : ctx.db().list_compensation_orders_safe().corrupt) {
        Json p = Json::object();
        p["event"] = "corrupt_comp_row_detected";
        p["comp_id"] = row.id;
        p["symbol"] = row.label;
        p["status"] = row.status;
        p["error"] = row.error;
        push("comp:" + row.id, make_event("corrupt_comp_row_detected", std::move(p)));
    }
    // P1-24: surface corrupt pos_prot:* stop-loss protection plans via Telegram critical alert
    for (const auto& row : list_corrupt_position_protections(ctx)) {
        Json p = Json::object();
        p["event"] = "corrupt_protection_row_detected";
        p["key"] = row.id;
        p["symbol"] = row.label;
        p["error"] = row.error;
        push("pprot:" + row.id, make_event("corrupt_protection_row_detected", std::move(p)));
    }
    return out;
}

bool is_telegram_critical_kind(std::string_view kind) noexcept {
    static constexpr std::array<std::string_view, 21> kKinds{
        "broker_unhealthy_alert", "broker_recovered_alert", "ca_expired_alert", "ca_expiry_warning",
        "bot_eval_error", "bot_eval_recovered", "corrupt_row_quarantined", "corrupt_bot_row_detected",
        "corrupt_custom_etf_row_detected", "corrupt_manual_position_row_detected", "corrupt_order_row_detected",
        "corrupt_comp_row_detected", "corrupt_protection_row_detected",
        "cash_overdraft_alert", "compensation_expired", "trailing_stop_unfilled_alert", "order_needs_review",
        "unknown_order_bound", "late_fill_recovered", "position_protection_blocked", "position_protection_failed"};
    return std::find(kKinds.begin(), kKinds.end(), kind) != kKinds.end();
}

}  // namespace gt::engine
