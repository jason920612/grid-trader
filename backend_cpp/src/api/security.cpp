// GridTrader route C - Host / CSRF / CORS checks (see security.hpp).
#include "api/security.hpp"

#include "core/text.hpp"

#include <array>

namespace gt::api {
namespace {

using core::text::ascii_lower;
using core::text::py_strip;

constexpr std::array<std::string_view, 5> kDefaultHosts{"localhost", "127.0.0.1", "::1", "[::1]", ""};
constexpr std::array<std::string_view, 6> kAllowMethods{"GET", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"};
// sorted(SAFELISTED_HEADERS | allow_headers) exactly as Starlette renders it
constexpr std::array<std::string_view, 8> kAllowHeaders{"Accept",          "Accept-Language", "Content-Language",
                                                        "Content-Type",    "X-Access-Pin",    "X-Account-Id",
                                                        "X-Idempotency-Key", "X-Session-Token"};

bool all_digits(std::string_view s) { return !s.empty() && core::text::all_ascii_digits(s); }

std::string hostname_of(std::string_view raw) {
    if (!raw.empty() && raw.front() == '[') {
        const auto end = raw.find(']');
        return std::string(end == std::string_view::npos ? raw : raw.substr(0, end + 1));
    }
    return std::string(raw.substr(0, raw.find(':')));
}

std::string header_lower_stripped(const HttpRequest& req, std::string_view name) {
    return ascii_lower(py_strip(req.header(name).value_or("")));
}

}  // namespace

ExtraHosts parse_allowed_hosts(const std::optional<std::string>& env_value) {
    ExtraHosts out;
    if (!env_value) return out;
    const std::string v(py_strip(*env_value));
    std::size_t start = 0;
    while (start <= v.size()) {
        const auto comma = v.find(',', start);
        const std::string h = ascii_lower(py_strip(std::string_view(v).substr(start, comma == std::string::npos ? std::string::npos : comma - start)));
        if (!h.empty()) out.push_back(h);
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

bool is_allowed_host(std::string_view host_header, const ExtraHosts& extra) {
    const std::string raw = ascii_lower(py_strip(host_header));
    if (raw.empty()) return true;  // internal calls without Host
    const std::string host = hostname_of(raw);
    for (const auto d : kDefaultHosts) {
        if (!d.empty() && host == d) return true;
    }
    constexpr std::string_view kTunnel = ".trycloudflare.com";
    if (host.size() > kTunnel.size() && host.compare(host.size() - kTunnel.size(), kTunnel.size(), kTunnel) == 0) return true;
    for (const auto& e : extra) {
        if (host == e) return true;
    }
    return false;
}

bool is_allowed_origin(std::string_view origin) {
    const std::string o = ascii_lower(origin);
    if (o == "capacitor://localhost") return true;
    std::string_view rest;
    if (o.rfind("http://", 0) == 0) rest = std::string_view(o).substr(7);
    else if (o.rfind("https://", 0) == 0) rest = std::string_view(o).substr(8);
    else return false;
    for (const std::string_view h : {std::string_view("localhost"), std::string_view("127.0.0.1")}) {
        if (rest.rfind(h, 0) == 0) {
            const std::string_view tail = rest.substr(h.size());
            if (tail.empty()) return true;
            if (tail.front() == ':' && all_digits(tail.substr(1))) return true;
        }
    }
    return false;
}

bool is_mutating_method(std::string_view m) noexcept { return m == "POST" || m == "PUT" || m == "PATCH" || m == "DELETE"; }

std::optional<HttpResponse> check_host_and_csrf(const HttpRequest& req, const ExtraHosts& extra) {
    const std::string host = header_lower_stripped(req, "host");
    if (!host.empty() && !is_allowed_host(host, extra)) {
        return HttpResponse::detail(403, "拒絕未授權的 Host 標頭 (" + host + ")");
    }
    if (is_mutating_method(req.method)) {
        const std::string origin(py_strip(req.header("origin").value_or("")));
        const std::string lo = ascii_lower(origin);
        const bool same_host = !host.empty() && (lo == "http://" + host || lo == "https://" + host);
        const bool capacitor = lo == "capacitor://localhost";
        if (header_lower_stripped(req, "sec-fetch-site") == "cross-site" && !capacitor) {
            return HttpResponse::detail(403, "禁止跨站寫入請求 (CSRF blocked)");
        }
        if (!origin.empty() && !same_host && !is_allowed_origin(origin)) {
            return HttpResponse::detail(403, "拒絕未授權來源 (" + origin + ") 的寫入請求");
        }
    }
    return std::nullopt;
}

bool websocket_origin_allowed(const HttpRequest& req, const ExtraHosts& extra) {
    const std::string host = header_lower_stripped(req, "host");
    if (!host.empty() && !is_allowed_host(host, extra)) return false;
    const std::string origin(py_strip(req.header("origin").value_or("")));
    const std::string lo = ascii_lower(origin);
    if (header_lower_stripped(req, "sec-fetch-site") == "cross-site" && lo != "capacitor://localhost") return false;
    if (!origin.empty()) {
        const bool same_host = !host.empty() && (lo == "http://" + host || lo == "https://" + host);
        if (!same_host && !is_allowed_origin(origin)) return false;
    }
    return true;
}

bool is_cors_preflight(const HttpRequest& req) {
    return req.method == "OPTIONS" && req.has_header("origin") && req.has_header("access-control-request-method");
}

HttpResponse cors_preflight(const HttpRequest& req) {
    const std::string origin = req.header("origin").value_or("");
    const std::string method = req.header("access-control-request-method").value_or("");
    std::vector<std::string> failures;
    if (!is_allowed_origin(origin)) failures.emplace_back("origin");
    bool method_ok = false;
    for (const auto m : kAllowMethods) method_ok = method_ok || m == method;
    if (!method_ok) failures.emplace_back("method");
    if (const auto requested = req.header("access-control-request-headers")) {
        std::size_t start = 0;
        while (start <= requested->size()) {
            const auto comma = requested->find(',', start);
            const std::string h = ascii_lower(py_strip(std::string_view(*requested).substr(
                start, comma == std::string::npos ? std::string::npos : comma - start)));
            bool ok = false;
            for (const auto a : kAllowHeaders) ok = ok || ascii_lower(a) == h;
            if (!ok) {
                failures.emplace_back("headers");
                break;
            }
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    }
    HttpResponse r;
    std::string methods;
    for (const auto m : kAllowMethods) methods += (methods.empty() ? "" : ", ") + std::string(m);
    std::string headers;
    for (const auto h : kAllowHeaders) headers += (headers.empty() ? "" : ", ") + std::string(h);
    r.set("vary", "Origin");
    r.set("access-control-allow-methods", methods);
    r.set("access-control-max-age", "600");
    r.set("access-control-allow-credentials", "true");
    r.set("access-control-allow-headers", headers);
    if (is_allowed_origin(origin)) r.set("access-control-allow-origin", origin);
    r.set("content-type", "text/plain; charset=utf-8");
    if (failures.empty()) {
        r.status = 200;
        r.body = "OK";
    } else {
        r.status = 400;
        r.body = "Disallowed CORS ";
        for (std::size_t i = 0; i < failures.size(); ++i) r.body += (i == 0 ? "" : ", ") + failures[i];
    }
    return r;
}

void add_cors_headers(const HttpRequest& req, HttpResponse& resp) {
    const auto origin = req.header("origin");
    if (!origin || !is_allowed_origin(*origin)) return;
    resp.set("access-control-allow-origin", *origin);
    resp.set("access-control-allow-credentials", "true");
    resp.set("access-control-expose-headers", "X-Session-Invalid, X-Order-Outcome");
    resp.set("vary", "Origin");
}

}  // namespace gt::api
