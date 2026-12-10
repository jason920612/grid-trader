// GridTrader route C - outbound HTTPS for the free market-data feeds.
//
//   IHttpClient     the seam every feed talks to: unit tests inject a scripted MockHttpClient (zero network).
//   CurlHttpClient  RAII libcurl easy handle per request over the vendored curl 8.23 + Mbed TLS 3.6.8 + zlib:
//                   HTTPS ONLY by default (M3 P2-12: plain http:// is refused before any socket is opened and libcurl
//                   is restricted to "https"; CurlOptions.allow_plain_http is an explicit opt-in for local test
//                   servers only), TLS 1.2+, peer AND host verification always on (CA bundle: CurlOptions.ca_bundle,
//                   else GRIDTRADER_CA_BUNDLE, else /etc/ssl/certs/ca-certificates.crt on Linux), environment proxies
//                   are IGNORED (CURLOPT_PROXY "" + NOPROXY "*") unless CurlOptions.proxy is set explicitly,
//                   redirects are NOT followed (Python httpx default), gzip / deflate accepted, connect + total
//                   timeouts per request, response bodies capped (max_body_bytes: 4 MiB by default for the 969 MiB
//                   VPS, raised per feed where a full-market dump needs it) so a hostile peer cannot exhaust RAM.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gt::feeds {

inline constexpr std::string_view kLongUserAgent = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36";
inline constexpr std::size_t kDefaultMaxBodyBytes = std::size_t{4} << 20U;  // 4 MiB

struct HttpRequestSpec {
    std::string method = "GET";  // GET | POST
    std::string url;             // absolute https:// URL incl. the query string
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;            // POST body
    int connect_timeout_ms = 2000;
    int total_timeout_ms = 5000;
    std::size_t max_body_bytes = kDefaultMaxBodyBytes;  // per feed
    const std::atomic<bool>* cancel_flag = nullptr;     // optional cooperative abort flag (checked via curl xferinfo)
};

// True for an absolute https:// URL (scheme compared case-insensitively); http:// only with allow_plain_http.
bool url_scheme_allowed(std::string_view url, bool allow_plain_http) noexcept;

enum class HttpOutcome : std::uint8_t { Ok, Timeout, Transport, TooLarge };

struct HttpResult {
    HttpOutcome outcome{HttpOutcome::Transport};
    int status{0};       // HTTP status when outcome == Ok
    std::string body;
    std::string error;   // transport error text
    std::vector<std::string> set_cookies;  // parsed "name=value" tokens from Set-Cookie headers
    [[nodiscard]] bool ok_200() const noexcept { return outcome == HttpOutcome::Ok && status == 200; }
};

class IHttpClient {
public:
    virtual ~IHttpClient() = default;
    virtual HttpResult perform(const HttpRequestSpec& request) = 0;

protected:
    IHttpClient() = default;
    IHttpClient(const IHttpClient&) = default;
    IHttpClient& operator=(const IHttpClient&) = default;
};

struct CurlOptions {
    std::string ca_bundle;  // empty: GRIDTRADER_CA_BUNDLE env, else the Linux system bundle
    std::string proxy;      // empty: no proxy at all (environment proxies ignored)
    bool allow_plain_http = false;  // explicit opt-in for LOCAL TEST servers only; production is HTTPS-only
};

class CurlHttpClient final : public IHttpClient {
public:
    explicit CurlHttpClient(CurlOptions options = {});
    HttpResult perform(const HttpRequestSpec& request) override;
    [[nodiscard]] const std::string& ca_bundle() const noexcept { return ca_bundle_; }

private:
    CurlOptions options_;
    std::string ca_bundle_;
};

// Python urllib.parse.quote(s, safe): unreserved A-Za-z0-9_.-~ plus `safe` kept, everything else %XX (UTF-8).
std::string url_quote(std::string_view s, std::string_view safe = "");
// "k=v&k2=v2" with url_quote(v, "") (httpx param encoding for the ASCII values the feeds send).
std::string build_query(const std::vector<std::pair<std::string, std::string>>& params);
std::string default_ca_bundle();

}  // namespace gt::feeds
