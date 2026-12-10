// GridTrader route C - libcurl HTTPS client (see http_client.hpp).
#include "market/feeds/http_client.hpp"

#include "storage/secrets_store.hpp"

#include <filesystem>
#include <mutex>

#include <curl/curl.h>

namespace gt::feeds {
namespace {

struct CurlGlobalInit {
    CurlGlobalInit() { ok = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK; }
    ~CurlGlobalInit() {
        if (ok) curl_global_cleanup();
    }
    CurlGlobalInit(const CurlGlobalInit&) = delete;
    CurlGlobalInit& operator=(const CurlGlobalInit&) = delete;
    bool ok{false};
};

bool curl_ready() {
    static CurlGlobalInit init;  // thread-safe static init; cleaned up at exit
    return init.ok;
}

struct EasyCloser {
    void operator()(CURL* h) const noexcept { curl_easy_cleanup(h); }
};
struct SlistCloser {
    void operator()(curl_slist* s) const noexcept { curl_slist_free_all(s); }
};

struct Sink {
    std::string body;
    std::size_t cap{0};
    bool overflow{false};
};

struct CookieSink {
    std::vector<std::string> cookies;
};

std::size_t header_cb(char* data, std::size_t size, std::size_t n, void* user) {
    auto* cs = static_cast<CookieSink*>(user);
    const std::size_t len = size * n;
    if (cs->cookies.size() < 64 && len > 12) {
        std::string_view line(data, len);
        // Case-insensitive match for "set-cookie:"
        bool match = true;
        constexpr std::string_view kPrefix = "set-cookie:";
        for (std::size_t i = 0; i < kPrefix.size(); ++i) {
            char c = line[i];
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (c != kPrefix[i]) {
                match = false;
                break;
            }
        }
        if (match) {
            std::string_view val = line.substr(kPrefix.size());
            while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);
            const std::size_t semi = val.find(';');
            if (semi != std::string_view::npos) val = val.substr(0, semi);
            while (!val.empty() && (val.back() == '\r' || val.back() == '\n' || val.back() == ' ')) val.remove_suffix(1);
            if (!val.empty() && val.size() <= 1024 && val.find('=') != std::string_view::npos) {
                cs->cookies.emplace_back(val);
            }
        }
    }
    return len;
}

std::size_t write_cb(char* data, std::size_t size, std::size_t n, void* user) {
    auto* sink = static_cast<Sink*>(user);
    const std::size_t len = size * n;
    if (sink->body.size() + len > sink->cap) {
        sink->overflow = true;
        return 0;  // aborts the transfer (CURLE_WRITE_ERROR)
    }
    sink->body.append(data, len);
    return len;
}

int xferinfo_cb(void* userdata, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto* flag = static_cast<const std::atomic<bool>*>(userdata);
    return (flag != nullptr && flag->load(std::memory_order_acquire)) ? 1 : 0;
}

}  // namespace

std::string default_ca_bundle() {
    if (const auto env = storage::process_env()("GRIDTRADER_CA_BUNDLE"); env && !env->empty()) return *env;
#if defined(__linux__)
    for (const char* candidate : {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt"}) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec)) return candidate;
    }
#endif
    return {};
}

std::string url_quote(std::string_view s, std::string_view safe) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
                                c == '.' || c == '-' || c == '~';
        if (unreserved || (c < 0x80 && safe.find(ch) != std::string_view::npos)) {
            out.push_back(ch);
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string build_query(const std::vector<std::pair<std::string, std::string>>& params) {
    std::string q;
    for (const auto& [k, v] : params) {
        if (!q.empty()) q.push_back('&');
        q += url_quote(k) + "=" + url_quote(v);
    }
    return q;
}

bool url_scheme_allowed(std::string_view url, bool allow_plain_http) noexcept {
    const auto starts = [url](std::string_view prefix) {
        if (url.size() <= prefix.size()) return false;
        for (std::size_t i = 0; i < prefix.size(); ++i) {
            char c = url[i];
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (c != prefix[i]) return false;
        }
        return true;
    };
    return starts("https://") || (allow_plain_http && starts("http://"));
}

CurlHttpClient::CurlHttpClient(CurlOptions options) : options_(std::move(options)) {
    ca_bundle_ = options_.ca_bundle.empty() ? default_ca_bundle() : options_.ca_bundle;
}

HttpResult CurlHttpClient::perform(const HttpRequestSpec& request) {
    HttpResult result;
    if (request.cancel_flag != nullptr && request.cancel_flag->load(std::memory_order_acquire)) {
        result.outcome = HttpOutcome::Transport;
        result.error = "request cancelled";
        return result;
    }
    if (!url_scheme_allowed(request.url, options_.allow_plain_http)) {  // P2-12: refused before any socket exists
        result.outcome = HttpOutcome::Transport;
        result.error = "refused: only https:// URLs are allowed (plain http needs CurlOptions.allow_plain_http)";
        return result;
    }
    if (!curl_ready()) {
        result.error = "curl_global_init failed";
        return result;
    }
    std::unique_ptr<CURL, EasyCloser> easy(curl_easy_init());
    if (!easy) {
        result.error = "curl_easy_init failed";
        return result;
    }
    CURL* h = easy.get();
    Sink sink;
    sink.cap = request.max_body_bytes;
    CookieSink cookie_sink;
    curl_slist* raw_headers = nullptr;
    bool has_ua = false;
    for (const auto& [k, v] : request.headers) {
        if (k.find_first_of("\r\n") != std::string::npos || v.find_first_of("\r\n") != std::string::npos) continue;
        has_ua = has_ua || k == "User-Agent";
        raw_headers = curl_slist_append(raw_headers, (k + ": " + v).c_str());
    }
    const std::unique_ptr<curl_slist, SlistCloser> headers(raw_headers);
    char errbuf[CURL_ERROR_SIZE] = {};
    curl_easy_setopt(h, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, options_.allow_plain_http ? "http,https" : "https");
    curl_easy_setopt(h, CURLOPT_REDIR_PROTOCOLS_STR, "https");
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(request.connect_timeout_ms));
    curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, static_cast<long>(request.total_timeout_ms));
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(h, CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
    curl_easy_setopt(h, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));
    if (!ca_bundle_.empty()) curl_easy_setopt(h, CURLOPT_CAINFO, ca_bundle_.c_str());
    // Environment proxies (http_proxy / HTTPS_PROXY / ALL_PROXY) never silently reroute market data.
    curl_easy_setopt(h, CURLOPT_PROXY, options_.proxy.c_str());
    if (options_.proxy.empty()) curl_easy_setopt(h, CURLOPT_NOPROXY, "*");
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "gzip, deflate");
    if (!has_ua) curl_easy_setopt(h, CURLOPT_USERAGENT, "gridtrader-cpp/0.3");
    if (headers) curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers.get());
    if (request.method == "POST") {
        curl_easy_setopt(h, CURLOPT_POST, 1L);
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, request.body.c_str());
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request.body.size()));
    }
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, &write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, &header_cb);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &cookie_sink);
    if (request.cancel_flag != nullptr) {
        curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, &xferinfo_cb);
        curl_easy_setopt(h, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool>*>(request.cancel_flag));
    }
    curl_easy_setopt(h, CURLOPT_ERRORBUFFER, errbuf);
    const CURLcode rc = curl_easy_perform(h);
    if (sink.overflow) {
        result.outcome = HttpOutcome::TooLarge;
        result.error = "response body exceeds " + std::to_string(request.max_body_bytes) + " bytes";
        return result;
    }
    if (rc != CURLE_OK) {
        result.outcome = rc == CURLE_OPERATION_TIMEDOUT ? HttpOutcome::Timeout : HttpOutcome::Transport;
        result.error = errbuf[0] != '\0' ? std::string(errbuf) : std::string(curl_easy_strerror(rc));
        return result;
    }
    long code = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &code);
    result.outcome = HttpOutcome::Ok;
    result.status = static_cast<int>(code);
    result.body = std::move(sink.body);
    result.set_cookies = std::move(cookie_sink.cookies);
    return result;
}

}  // namespace gt::feeds
