// GridTrader route C - M4-C2 health & auth routes (backend/main.py 2456-2623):
//   GET  /api/health                  unauthenticated probe (status, has_pin, active account, monitor tasks)
//   GET  /api/internal/tunnel-status  direct loopback only (the router refuses proxied callers with 403)
//   POST /api/auth/verify             PIN -> 30-day device session token
//   POST /api/auth/session            issue / renew the session token (authenticated)
//   POST /api/auth/ws-ticket          single-use 45 s WebSocket ticket (authenticated)
#include "api/routes_auth.hpp"

#include "api/dto.hpp"
#include "core/text.hpp"
#include "notify/telegram_notifier.hpp"
#include "storage/codec_common.hpp"
#include "storage/kill_marker.hpp"

#include <algorithm>
#include <chrono>
#include <map>

namespace gt::api {
namespace {

// main.py is_account_monitored, computed WITHOUT touching the account strand (M4-Fix-2 P1-18): the published
// immutable AccountSnapshot (rebuilt after every mutating command and every monitor cycle) carries the ledger
// predicates + broker connectivity; the kill-latch marker file (written the instant a kill is latched, cleared
// once the DB flag is confirmed) is the lock-free "latched but not persisted" signal.  A snapshot that was never
// published (recovery still running) answers like main.py's 1.5 s timeout fallback: foreground or not paper.
bool monitored_lock_free(AppContext& ctx, core::BrokerType a, core::BrokerType active) {
    if (a == active) return true;
    try {
        if (storage::kill_marker_present(ctx.store.data_dir(), a)) return true;
        const auto snap = ctx.actor(a).snapshot();
        if (!snap) return !core::is_paper(a);
        if (snap->kill_latched && !snap->kill_flag_persisted) return true;
        if (snap->version == 0) return !core::is_paper(a);
        if (core::is_paper(a)) return false;
        if (snap->background_monitored || !snap->recovery_complete) return true;
        if (!snap->bots.empty() || !snap->open_orders.empty() || !snap->needs_review.empty()) return true;
        for (const auto& m : snap->manual_positions) {
            if (m.shares.is_positive()) return true;
        }
        return snap->queued_compensations > 0 || snap->broker_connected;
    } catch (const std::exception&) {
        return !core::is_paper(a);
    }
}

// M4 P1-5 (C++ only; tools/parity/api_diff.py CPP_ONLY_PTR_RES): Telegram worker health + delivery counters.
Json notifier_health(AppContext& ctx) {
    Json n = Json::object();
    const bool present = ctx.notifier != nullptr;
    n["alive"] = present && ctx.notifier->running();
    const notify::NotifierStats st = present ? ctx.notifier->stats() : notify::NotifierStats{};
    n["queue"] = present ? ctx.notifier->pending() : std::size_t{0};
    n["enqueued"] = st.enqueued;
    n["sent"] = st.sent;
    n["dropped"] = st.dropped_full + st.dropped_unconfigured + st.dropped_stopped + st.expired;
    n["dropped_full"] = st.dropped_full;
    n["dropped_unconfigured"] = st.dropped_unconfigured;
    n["dropped_stopped"] = st.dropped_stopped;
    n["deduped"] = st.deduped;
    n["failed"] = st.failed;
    n["requeued"] = st.requeued;
    n["expired"] = st.expired;
    n["errors"] = st.failed + st.expired;
    n["last_error"] = st.last_error.empty() ? Json() : Json(st.last_error);
    return n;
}

HttpResponse health(AppContext& ctx, const HttpRequest&, const RouteParams&) {
    Json h = dto::health(ctx.store);
    const core::BrokerType active = ctx.manager.active_account();
    const bool running = ctx.monitor_running && ctx.monitor_running();
    // Monitor records last_dispatch_ms / last_done_ms with real system wall clock (unix_ms_now()); compare on the same clock.
    const std::int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::system_clock::now().time_since_epoch())
                                    .count();
    const std::int64_t monitor_started_ms = ctx.monitor_started_utc_ms ? ctx.monitor_started_utc_ms() : 0;
    std::map<core::BrokerType, engine::AccountTickInfo> tick_map;
    if (running && ctx.monitor_ticks) {
        for (const auto& ti : ctx.monitor_ticks()) tick_map[ti.account] = ti;
    }
    constexpr std::int64_t kMonitorStaleMs = 90'000;  // matches main.py _MONITOR_STALE_SEC = 90.0

    h["broker_type"] = std::string(core::to_string(active));
    h["active_account_id"] = std::string(core::to_string(active));
    h["telegram_worker_alive"] = ctx.notifier != nullptr && ctx.notifier->running();
    h["notifier"] = notifier_health(ctx);
    h["watchdog_alive"] = running;
    bool healthy = true;
    for (const auto a : storage::kAccountIds) {
        if (!ctx.manager.has(a)) continue;
        Json& t = h["monitor_tasks"][std::string(core::to_string(a))];
        const bool mon = monitored_lock_free(ctx, a, active);
        t["monitored"] = mon;
        t["alive"] = running && mon;
        if (mon) {
            if (!running) {
                t["status"] = "starting";
                t["last_tick_age_sec"] = storage::codec::raw_to_json(0, 1);
            } else {
                const auto it = tick_map.find(a);
                if (it != tick_map.end() && it->second.cycles_done > 0) {
                    const std::int64_t age_ms = std::max<std::int64_t>(0, now_ms - it->second.last_done_ms);
                    t["last_tick_age_sec"] = storage::codec::raw_to_json(age_ms / 100, 1);
                    if (age_ms > kMonitorStaleMs) {
                        t["status"] = "stale";
                        healthy = false;
                    } else {
                        t["status"] = "ok";
                    }
                } else {
                    const std::int64_t ref_ms =
                        (it != tick_map.end() && it->second.last_dispatch_ms > 0) ? it->second.last_dispatch_ms : monitor_started_ms;
                    const std::int64_t age_ms = ref_ms > 0 ? std::max<std::int64_t>(0, now_ms - ref_ms) : 0;
                    t["last_tick_age_sec"] = storage::codec::raw_to_json(age_ms / 100, 1);
                    if (ref_ms > 0 && age_ms > kMonitorStaleMs) {
                        t["status"] = "stale";
                        healthy = false;
                    } else {
                        t["status"] = "starting";
                    }
                }
            }
        }
    }
    // Audit P1-4 (C++ only; allow-listed in tools/parity/api_diff.py): lock-free, secret-free live broker state
    // so cutover_to_cpp.sh verifies actual Shioaji connectivity before disarming auto-rollback.
    Json lb = Json::object();
    for (const auto a : {core::BrokerType::ShioajiLive, core::BrokerType::ShioajiTwLive}) {
        if (!ctx.manager.has(a)) continue;
        const auto snap = ctx.actor(a).snapshot();
        Json row = Json::object();
        row["configured"] = ctx.is_live_configured(a);
        row["connected"] = snap ? snap->broker_live_connected : false;
        row["healthy"] = snap ? snap->broker_healthy : false;
        lb[std::string(core::to_string(a))] = std::move(row);
    }
    h["live_brokers"] = std::move(lb);
    Json deg_accts = Json::array();
    Json corrupt_prot_accts = Json::array();
    for (const auto a : ctx.manager.accounts()) {
        const auto snap = ctx.actor(a).snapshot();
        if (!snap) continue;
        if (snap->snapshot_degraded) deg_accts.push_back(std::string(core::to_string(a)));
        if (!snap->corrupt_protection_plans.empty()) {
            corrupt_prot_accts.push_back(Json{{"account", std::string(core::to_string(a))},
                                              {"count", snap->corrupt_protection_plans.size()}});
        }
    }
    if (!deg_accts.empty()) {
        h["snapshot_degraded_accounts"] = std::move(deg_accts);
        healthy = false;
    }
    if (!corrupt_prot_accts.empty()) {
        h["corrupt_protection_accounts"] = std::move(corrupt_prot_accts);
        healthy = false;
    }
    const bool secrets_decrypt_failed = !ctx.store.secrets().verify_integrity();
    h["secrets_decrypt_failed"] = secrets_decrypt_failed;
    if (secrets_decrypt_failed) healthy = false;
    h["monitor_healthy"] = healthy;
    h["status"] = healthy ? "ok" : "degraded";
    return ok_json(h);
}

HttpResponse tunnel_status(AppContext& ctx, const HttpRequest&, const RouteParams&) {
    Json out = Json::object();
    const auto raw = storage::process_env()("GRIDTRADER_TRUST_CF_HEADER");
    const std::string trust = core::text::ascii_lower(core::text::py_strip(raw.value_or("")));
    out["trust_cf_header"] = trust == "1" || trust == "true" || trust == "yes";
    try {
        const auto s = ctx.auth.settings();
        out["has_pin"] = AuthService::has_pin_enabled(s);
        out["pin_len"] = ctx.store.config().access_pin_len();
    } catch (const std::exception&) {
        throw HttpError(503, "系統驗證／組態讀取逾時，請稍後重試");
    }
    return ok_json(out);
}

}  // namespace

void register_auth_routes(RouteTable& t) {
    t.add("GET", "/api/health", health);
    t.add("GET", "/api/internal/tunnel-status", tunnel_status);
    t.add("POST", "/api/auth/verify", [](AppContext& c, const HttpRequest& r, const RouteParams&) { return c.auth.verify_endpoint(r); });
    t.add("POST", "/api/auth/session", [](AppContext& c, const HttpRequest&, const RouteParams&) { return c.auth.session_endpoint(); });
    t.add("POST", "/api/auth/ws-ticket", [](AppContext& c, const HttpRequest&, const RouteParams&) { return c.auth.ws_ticket_endpoint(); });
}

}  // namespace gt::api
