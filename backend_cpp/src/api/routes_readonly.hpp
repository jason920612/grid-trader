// GridTrader route C - M2 routes (after the security middleware):
//   no auth:       GET /api/health, POST /api/auth/verify
//   auth:          POST /api/auth/session, POST /api/auth/ws-ticket
//   read-only:     GET /api/accounts, /api/dashboard, /api/orders, /api/ledger, /api/ledger/export.csv,
//                  /api/compensation[?status=], /api/signals, /api/custom-etfs, /api/watchlist
// Account-scoped routes resolve X-Account-Id like main.py _resolve_account: present but blank / unknown -> 400; absent
// -> the active account for GET, 428 for POST/PUT/PATCH/DELETE.  Every other mutating /api/* request is resolved the
// same way and then answered 501 (the M2 server has no write endpoints).
#pragma once

#include "api/auth.hpp"
#include "api/http_server.hpp"
#include "api/security.hpp"
#include "api/static_files.hpp"
#include "core/clock.hpp"
#include "storage/data_store.hpp"

#include <variant>

namespace gt::api {

struct ApiContext {
    storage::DataStore& store;
    AuthService& auth;
    const StaticFiles& statics;
    ExtraHosts extra_hosts;
    const core::IClock& clock;
};

std::variant<core::BrokerType, HttpResponse> resolve_account(ApiContext& ctx, const HttpRequest& req);
HttpResponse handle_api_route(ApiContext& ctx, const HttpRequest& req);

}  // namespace gt::api
