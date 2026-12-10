// GridTrader route C - request security checks, in backend/main.py order (security_and_pin_guard + CORSMiddleware):
//
//   1. /api/* Host allow-list (anti DNS-rebinding): localhost, 127.0.0.1, ::1, [::1], *.trycloudflare.com,
//      GRIDTRADER_ALLOWED_HOSTS (comma list) -> else 403.  An absent Host passes (Python parity).  Python's extra
//      "testserver" (Starlette TestClient only) is not allowed here.
//   2. POST/PUT/PATCH/DELETE: Sec-Fetch-Site "cross-site" -> 403 unless Origin is capacitor://localhost; an Origin
//      that is neither the request's own host nor _ALLOWED_ORIGIN_RE -> 403.
//   3. OPTIONS + Access-Control-Request-Method + Origin = CORS preflight (Starlette semantics: allowed origin regex,
//      methods GET/POST/PUT/PATCH/DELETE/OPTIONS, the four custom headers, credentials, max-age 600).
//   Responses of the app (not the middleware's own rejections) get the simple CORS headers incl.
//   Access-Control-Expose-Headers: X-Session-Invalid, X-Order-Outcome.
#pragma once

#include "api/http_server.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gt::api {

using ExtraHosts = std::vector<std::string>;

ExtraHosts parse_allowed_hosts(const std::optional<std::string>& env_value);
bool is_allowed_host(std::string_view host_header, const ExtraHosts& extra);
bool is_allowed_origin(std::string_view origin);  // _ALLOWED_ORIGIN_RE (case-insensitive)
bool is_mutating_method(std::string_view method) noexcept;

// Steps 1-2 for an /api/* request; nullopt = pass.
std::optional<HttpResponse> check_host_and_csrf(const HttpRequest& req, const ExtraHosts& extra);
// The same Host / Sec-Fetch-Site / Origin rules on the WebSocket handshake (any method): false -> close 4403.
bool websocket_origin_allowed(const HttpRequest& req, const ExtraHosts& extra);

bool is_cors_preflight(const HttpRequest& req);
HttpResponse cors_preflight(const HttpRequest& req);
void add_cors_headers(const HttpRequest& req, HttpResponse& resp);

}  // namespace gt::api
