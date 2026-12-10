// GridTrader route C - M4-C2 live request pipeline (backend/main.py security_and_pin_guard + CORSMiddleware + the
// FastAPI routing of all 54 REST routes, /ws and the SPA).
//
//   /api/*   Host allow-list -> CSRF (POST/PUT/PATCH/DELETE) -> CORS preflight (OPTIONS) ->
//            /api/internal/tunnel-status: direct loopback only (403), no PIN guard ->
//            PIN / session guard (every path except /api/health and /api/auth/verify) ->
//            route (404 unknown GET "API endpoint not found" / 405 method mismatch) ->
//            X-Session-Invalid + simple CORS headers on the route's answer.
//   other    frontend/dist (static_files) with the SPA fallback; GET /api is the SPA route's 404.
//   /ws      the RFC 6455 handshake (Host / Origin / Sec-Fetch-Site -> 4403, settings unavailable -> 1013, PIN
//            enabled and no valid single-use ticket -> 4401); "ping" -> {"type":"pong"}; every accepted client
//            receives the engine events and the HTTP refresh pushes.
// Route handlers throw HttpError / engine exceptions; the pipeline turns them into FastAPI answers.
#pragma once

#include "api/app_context.hpp"
#include "api/http_server.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace gt::api {

class AppRouter {
public:
    explicit AppRouter(AppContext& ctx);
    HttpResponse handle(const HttpRequest& req);
    WsDecision ws_open(const HttpRequest& req);
    static std::optional<std::string> ws_text(std::string_view text);
    ServerHandlers handlers();
    [[nodiscard]] const RouteTable& routes() const noexcept { return table_; }

private:
    HttpResponse dispatch(const HttpRequest& req);
    AppContext& ctx_;
    RouteTable table_;
};

// main.py _is_direct_loopback_request.
bool is_direct_loopback_request(const HttpRequest& req);

// M4-Fix-2 P1-18: POST /api/kill-switch and POST /api/accounts/kill-all run on HttpServer's reserved priority lane
// (still through handle(): Host / CSRF / PIN guard unchanged).
bool is_emergency_kill_route(std::string_view method, std::string_view path) noexcept;

}  // namespace gt::api
