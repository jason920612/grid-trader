// GridTrader route C - HTTP request / response value helpers (see http_server.hpp): percent decoding, header and
// query lookup, JSON / FastAPI-style error responses, reason phrases.  Split from http_server.cpp (<= 800 lines).
#include "api/http_server.hpp"

#include "core/text.hpp"

namespace gt::api {
namespace {

int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

}  // namespace

std::string percent_decode(std::string_view s, bool plus_is_space) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '%' && i + 2 < s.size()) {
            const int hi = hex_value(s[i + 1]);
            const int lo = hex_value(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(plus_is_space && c == '+' ? ' ' : c);
    }
    return out;
}

std::optional<std::string> HttpRequest::header(std::string_view lower_name) const {
    for (const auto& h : headers) {
        if (h.name == lower_name) return h.value;
    }
    return std::nullopt;
}

bool HttpRequest::has_header(std::string_view lower_name) const { return header(lower_name).has_value(); }

std::optional<std::string> HttpRequest::query_param(std::string_view name) const {
    std::size_t start = 0;
    while (start <= query.size() && !query.empty()) {
        const std::size_t amp = query.find('&', start);
        const std::string_view part =
            std::string_view(query).substr(start, amp == std::string::npos ? std::string::npos : amp - start);
        const std::size_t eq = part.find('=');
        const std::string key = percent_decode(part.substr(0, eq), true);
        if (key == name) return eq == std::string_view::npos ? std::string() : percent_decode(part.substr(eq + 1), true);
        if (amp == std::string::npos) break;
        start = amp + 1;
    }
    return std::nullopt;
}

void HttpResponse::set(std::string name, std::string value) {
    const std::string lower = core::text::ascii_lower(name);
    for (auto& h : headers) {
        if (core::text::ascii_lower(h.name) == lower) {
            h.value = std::move(value);
            return;
        }
    }
    headers.push_back({std::move(name), std::move(value)});
}

std::optional<std::string> HttpResponse::get(std::string_view name) const {
    const std::string lower = core::text::ascii_lower(name);
    for (const auto& h : headers) {
        if (core::text::ascii_lower(h.name) == lower) return h.value;
    }
    return std::nullopt;
}

HttpResponse HttpResponse::json(int status, const nlohmann::ordered_json& body) {
    HttpResponse r;
    r.status = status;
    r.body = body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    r.set("content-type", "application/json");
    return r;
}

HttpResponse HttpResponse::detail(int status, std::string_view message) {
    nlohmann::ordered_json j = nlohmann::ordered_json::object();
    j["detail"] = std::string(message);
    return json(status, j);
}

std::string_view reason_phrase(int status) noexcept {
    switch (status) {
        case 101: return "Switching Protocols";
        case 200: return "OK";
        case 204: return "No Content";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 410: return "Gone";
        case 413: return "Content Too Large";
        case 414: return "URI Too Long";
        case 422: return "Unprocessable Content";
        case 428: return "Precondition Required";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 503: return "Service Unavailable";
        default: return "Unknown";  // gt-allow-default: HTTP status codes are open-ended integers, not an enum
    }
}

bool has_duplicate_security_header(const std::vector<Header>& headers) noexcept {
    // Reject duplicate single-valued security / framing headers (prevents header shadowing & smuggling).
    static constexpr std::string_view kSingle[] = {
        "host",             "origin",          "sec-fetch-site", "content-length", "transfer-encoding",
        "x-account-id",     "x-session-token", "x-access-pin",   "x-idempotency-key",
        "cf-connecting-ip", "x-real-ip",
    };
    for (const std::string_view name : kSingle) {
        std::size_t count = 0;
        for (const auto& h : headers) {
            if (h.name == name && ++count > 1) return true;
        }
    }
    return false;
}

}  // namespace gt::api
