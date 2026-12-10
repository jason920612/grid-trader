// GridTrader route C - request pipeline in backend/main.py middleware order:
//   /api/*:  Host allow-list -> CSRF (mutating) -> CORS preflight (OPTIONS) -> PIN / session guard (except
//            /api/health and /api/auth/verify) -> route -> X-Session-Invalid + simple CORS headers.
//   other:   frontend/dist (static_files) with SPA fallback.
//   /ws:     WebSocket handshake (Host / Origin / Sec-Fetch-Site -> 4403, settings unavailable -> 1013, PIN enabled
//            and no valid single-use ticket -> 4401); text "ping" -> {"type":"pong"}.
#pragma once

#include "api/routes_readonly.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace gt::api {

class Router {
public:
    explicit Router(ApiContext ctx) : ctx_(std::move(ctx)) {}
    HttpResponse handle(const HttpRequest& req);
    WsDecision ws_open(const HttpRequest& req);
    static std::optional<std::string> ws_text(std::string_view text);
    ServerHandlers handlers();

private:
    ApiContext ctx_;
};

}  // namespace gt::api
