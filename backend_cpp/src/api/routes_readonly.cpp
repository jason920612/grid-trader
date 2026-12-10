// GridTrader route C - M2 read-only + auth routes (see routes_readonly.hpp).
#include "api/routes_readonly.hpp"

#include "api/dto.hpp"
#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "storage/codec_comp.hpp"
#include "storage/codec_order.hpp"

namespace gt::api {
namespace {

std::string valid_ids() {
    std::string out;
    for (const auto aid : storage::kAccountIds) out += (out.empty() ? "" : ", ") + std::string(core::to_string(aid));
    return out;
}

std::string py_repr(const std::string& s) {  // repr(str) for the quoting the detail messages show
    const char q = s.find('\'') != std::string::npos && s.find('"') == std::string::npos ? '"' : '\'';
    std::string out(1, q);
    for (const char c : s) {
        if (c == q || c == '\\') out.push_back('\\');
        out.push_back(c);
    }
    out.push_back(q);
    return out;
}

HttpResponse list_json(const dto::Json& j) { return HttpResponse::json(200, j); }

}  // namespace

std::variant<core::BrokerType, HttpResponse> resolve_account(ApiContext& ctx, const HttpRequest& req) {
    const auto raw = req.header("x-account-id");
    if (raw) {
        const auto id = core::parse_enum<core::BrokerType>(core::text::py_strip(*raw));
        if (!id) {
            return HttpResponse::detail(400, "未知或空白的帳號標頭 X-Account-Id (" + py_repr(*raw) + ")，有效帳號：" + valid_ids());
        }
        return *id;
    }
    if (is_mutating_method(req.method)) {
        return HttpResponse::detail(428, "多帳號寫入請求必須攜帶有效的 X-Account-Id 標頭（請重新整理頁面載入最新前端）");
    }
    return ctx.store.active_account();
}

HttpResponse handle_api_route(ApiContext& ctx, const HttpRequest& req) {
    const std::string& p = req.path;
    const std::string& m = req.method;
    const std::int64_t now_ms = ctx.clock.now_utc_ms();
    const std::string now_iso = core::format_iso_utc(now_ms);
    if (p == "/api/health" && m == "GET") return HttpResponse::json(200, dto::health(ctx.store));
    if (p == "/api/auth/verify" && m == "POST") return ctx.auth.verify_endpoint(req);
    if (p == "/api/auth/session" && m == "POST") return ctx.auth.session_endpoint();
    if (p == "/api/auth/ws-ticket" && m == "POST") return ctx.auth.ws_ticket_endpoint();
    if (p == "/api/accounts" && m == "GET") return HttpResponse::json(200, dto::accounts_body(ctx.store, now_iso));

    const bool scoped_get = m == "GET" && (p == "/api/dashboard" || p == "/api/orders" || p == "/api/ledger" ||
                                           p == "/api/ledger/export.csv" || p == "/api/compensation" ||
                                           p == "/api/signals" || p == "/api/custom-etfs" || p == "/api/watchlist");
    if (scoped_get) {
        auto acct = resolve_account(ctx, req);
        if (auto* err = std::get_if<HttpResponse>(&acct)) return *err;
        const core::BrokerType aid = std::get<core::BrokerType>(acct);
        storage::LedgerDb& ledger = ctx.store.ledger(aid);
        if (p == "/api/dashboard") return HttpResponse::json(200, dto::dashboard(ctx.store, aid, now_ms, now_iso));
        if (p == "/api/orders") {
            dto::Json out = dto::Json::array();
            for (const auto& o : ledger.list_orders(200)) out.push_back(storage::codec::encode_order(o));
            return list_json(out);
        }
        if (p == "/api/ledger") {
            dto::Json out = dto::Json::array();
            for (const auto& e : ledger.list_ledger(200)) out.push_back(storage::codec::encode_cashflow(e));
            return list_json(out);
        }
        if (p == "/api/ledger/export.csv") {
            HttpResponse r;
            r.status = 200;
            r.body = dto::ledger_csv(ledger.list_ledger(1000), aid);
            r.set("content-type", "text/csv; charset=utf-8");
            r.set("content-disposition", "attachment; filename=grid_cashflow_ledger_" + std::string(core::to_string(aid)) + ".csv");
            return r;
        }
        if (p == "/api/compensation") {
            const auto status = req.query_param("status");
            dto::Json out = dto::Json::array();
            for (const auto& c : ledger.list_compensation_orders_safe(status).valid) out.push_back(storage::codec::encode_comp(c));
            return list_json(out);
        }
        if (p == "/api/signals") return list_json(dto::Json::array());
        if (p == "/api/custom-etfs") return list_json(dto::custom_etfs(ctx.store, aid));
        return list_json(dto::watchlist(ctx.store, aid));
    }
    if (is_mutating_method(m)) {
        auto acct = resolve_account(ctx, req);
        if (auto* err = std::get_if<HttpResponse>(&acct)) return *err;
        return HttpResponse::detail(501, "GridTrader C++ M2 唯讀伺服器：此寫入端點尚未開放");
    }
    if (m == "OPTIONS") return HttpResponse::detail(405, "Method Not Allowed");
    return HttpResponse::detail(404, "API endpoint not found");
}

}  // namespace gt::api
