// GridTrader route C - M4-C2 live request pipeline (see app_router.hpp).
#include "api/app_router.hpp"

#include "api/routes_accounts.hpp"
#include "api/routes_auth.hpp"
#include "api/routes_bots.hpp"
#include "api/routes_dashboard.hpp"
#include "api/routes_etf.hpp"
#include "api/routes_orders.hpp"
#include "api/routes_pools_settings.hpp"
#include "api/routes_protections.hpp"
#include "api/routes_screener.hpp"
#include "api/routes_workspace.hpp"
#include "core/log.hpp"
#include "core/text.hpp"
#include "engine/engine_types.hpp"

namespace gt::api {

bool is_direct_loopback_request(const HttpRequest& req) {
    const std::string& peer = req.peer_ip;
    if (peer != "127.0.0.1" && peer != "::1" && peer != "localhost") return false;
    for (const char* h : {"cf-connecting-ip", "x-real-ip", "x-forwarded-for", "forwarded"}) {
        // D07-P2: presence of ANY proxy forwarding header (even empty first value) disqualifies direct loopback.
        if (req.has_header(h)) return false;
    }
    return true;
}

namespace {

void add_security_headers(HttpResponse& r, bool is_api) {
    r.set("X-Content-Type-Options", "nosniff");
    r.set("X-Frame-Options", "DENY");
    if (!r.get("content-security-policy")) r.set("Content-Security-Policy", "frame-ancestors 'none'");
    if (is_api && !r.get("cache-control")) r.set("Cache-Control", "no-store");
}

}  // namespace

bool is_emergency_kill_route(std::string_view method, std::string_view path) noexcept {
    return method == "POST" && (path == "/api/kill-switch" || path == "/api/accounts/kill-all");
}

AppRouter::AppRouter(AppContext& ctx) : ctx_(ctx) {
    register_auth_routes(table_);
    register_accounts_routes(table_);
    register_dashboard_routes(table_);
    register_bots_routes(table_);
    register_orders_routes(table_);
    register_etf_routes(table_);
    register_pools_settings_routes(table_);
    register_protections_routes(table_);
    register_screener_routes(table_);
    register_workspace_routes(table_);
}

HttpResponse AppRouter::dispatch(const HttpRequest& req) {
    const auto m = table_.match(req.method, req.path);
    if (m.handler == nullptr) {
        if (m.path_matched) return HttpResponse::detail(405, "Method Not Allowed");
        // the SPA catch-all GET /{full_path:path} answers unknown /api/* GETs; other methods hit its 405
        if (ctx_.statics.enabled()) {
            if (req.method == "GET") return HttpResponse::detail(404, "API endpoint not found");
            return HttpResponse::detail(405, "Method Not Allowed");
        }
        return HttpResponse::detail(404, "Not Found");
    }
    try {
        return (*m.handler)(ctx_, req, m.params);
    } catch (const std::exception& e) {
        HttpResponse r = error_response(e);
        if (r.status >= 500) {
            engine::log_event(core::LogLevel::Error, "http_route_failed",
                              {{"method", req.method}, {"path", req.path}, {"error", std::string(e.what())}});
        }
        return r;
    }
}

HttpResponse AppRouter::handle(const HttpRequest& req) {
    if (req.path.rfind("/api/", 0) != 0) {
        HttpResponse r;
        if (req.path == "/api") {
            r = ctx_.statics.enabled() ? (req.method == "GET" ? HttpResponse::detail(404, "API endpoint not found")
                                                              : HttpResponse::detail(405, "Method Not Allowed"))
                                       : HttpResponse::detail(404, "Not Found");
        } else {
            r = ctx_.statics.serve(req);
        }
        add_cors_headers(req, r);
        add_security_headers(r, false);
        return r;
    }
    if (auto blocked = check_host_and_csrf(req, ctx_.extra_hosts)) {
        add_security_headers(*blocked, true);
        return *blocked;
    }
    if (req.method == "OPTIONS" && is_cors_preflight(req)) {
        HttpResponse r = cors_preflight(req);
        add_security_headers(r, true);
        return r;
    }
    GuardResult g;
    if (req.path == "/api/internal/tunnel-status") {
        if (!is_direct_loopback_request(req)) {
            HttpResponse r = HttpResponse::detail(403, "僅限本機直接查詢通道狀態");
            add_security_headers(r, true);
            return r;
        }
    } else if (req.path != "/api/health" && req.path != "/api/auth/verify" && req.method != "OPTIONS") {
        g = ctx_.auth.guard(req);
        if (g.reject) {
            add_cors_headers(req, *g.reject);
            add_security_headers(*g.reject, true);
            return *g.reject;
        }
    }
    HttpResponse r = dispatch(req);
    if (g.session_invalid) r.set("X-Session-Invalid", "1");
    add_cors_headers(req, r);
    add_security_headers(r, true);
    return r;
}

WsDecision AppRouter::ws_open(const HttpRequest& req) { return ctx_.auth.ws_open(req, ctx_.extra_hosts); }

std::optional<std::string> AppRouter::ws_text(std::string_view text) {
    if (core::text::py_strip(text) == "ping") return std::string(R"({"type":"pong"})");
    return std::nullopt;
}

ServerHandlers AppRouter::handlers() {
    ServerHandlers h;
    h.http = [this](const HttpRequest& req) { return handle(req); };
    h.ws_open = [this](const HttpRequest& req) { return ws_open(req); };
    h.ws_text = [](std::string_view t) { return ws_text(t); };
    h.priority = [](std::string_view method, std::string_view path) { return is_emergency_kill_route(method, path); };
    h.priority_req = [this](const HttpRequest& req) { return ctx_.auth.allow_kill_priority_dispatch(req); };
    h.on_error = [](std::string_view event, std::string_view detail) {
        engine::log_event(core::LogLevel::Warn, "http_server_" + std::string(event), {{"detail", std::string(detail)}});
    };
    return h;
}

}  // namespace gt::api
