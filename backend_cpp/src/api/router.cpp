// GridTrader route C - request pipeline (see router.hpp).
#include "api/router.hpp"

#include "core/text.hpp"

namespace gt::api {

HttpResponse Router::handle(const HttpRequest& req) {
    if (req.path.rfind("/api/", 0) != 0) {
        HttpResponse r = ctx_.statics.serve(req);
        add_cors_headers(req, r);
        return r;
    }
    if (auto blocked = check_host_and_csrf(req, ctx_.extra_hosts)) return *blocked;
    if (req.method == "OPTIONS" && is_cors_preflight(req)) return cors_preflight(req);
    GuardResult g;
    if (req.path != "/api/health" && req.path != "/api/auth/verify" && req.method != "OPTIONS") {
        g = ctx_.auth.guard(req);
        if (g.reject) return *g.reject;
    }
    HttpResponse r = handle_api_route(ctx_, req);
    if (g.session_invalid) r.set("X-Session-Invalid", "1");
    add_cors_headers(req, r);
    return r;
}

WsDecision Router::ws_open(const HttpRequest& req) { return ctx_.auth.ws_open(req, ctx_.extra_hosts); }

std::optional<std::string> Router::ws_text(std::string_view text) {
    if (core::text::py_strip(text) == "ping") return std::string(R"({"type":"pong"})");
    return std::nullopt;
}

ServerHandlers Router::handlers() {
    ServerHandlers h;
    h.http = [this](const HttpRequest& req) { return handle(req); };
    h.ws_open = [this](const HttpRequest& req) { return ws_open(req); };
    h.ws_text = [](std::string_view t) { return ws_text(t); };
    return h;
}

}  // namespace gt::api
