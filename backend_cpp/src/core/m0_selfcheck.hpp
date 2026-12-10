// GridTrader route C - M0 self-checks and runtime probes.
//
// Every check exercises the *real* vendored library through its public API (no mocks):
//   SQLite (WAL, BEGIN IMMEDIATE writer exclusion, snapshot isolation, FK, JSON1, FTS5), Mbed TLS (SHA-256,
//   HMAC-SHA256 RFC 4231, PBKDF2-HMAC-SHA256 RFC 7914/6070-style vectors), standalone Asio (io_context +
//   strand + steady_timer on a thread pool), llhttp (request parsing, fragmentation, smuggling rejection),
//   nlohmann::json (NDJSON-RPC shapes, exact integers, decimal-as-string), tl::expected, zlib, libcurl build.
//
// No floating point anywhere in this module: durations are integer microseconds and decimal values are
// fixed-point int64 scaled by 1e4 (enforced by cmake/check_no_double_in_engine.py).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <tl/expected.hpp>

namespace gt::m0 {

// Success carries a short human-readable detail, failure an error message.
using Status = tl::expected<std::string, std::string>;

struct CheckResult {
    std::string name;
    bool ok{false};
    std::string detail;
    std::int64_t elapsed_us{0};
};

// ---------------------------------------------------------------------------------------------------------
// Bytes / hex / crypto (Mbed TLS)
// ---------------------------------------------------------------------------------------------------------
using Sha256Digest = std::array<std::uint8_t, 32>;

std::span<const std::uint8_t> as_bytes(std::string_view text) noexcept;
std::string to_hex(std::span<const std::uint8_t> bytes);
tl::expected<std::vector<std::uint8_t>, std::string> from_hex(std::string_view hex);
// Constant-time comparison (mbedtls_ct_memcmp); different lengths compare unequal.
bool constant_time_equal(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept;

tl::expected<Sha256Digest, std::string> sha256(std::span<const std::uint8_t> data);
tl::expected<Sha256Digest, std::string> hmac_sha256(std::span<const std::uint8_t> key,
                                                    std::span<const std::uint8_t> message);
// Incremental HMAC over `message` split into `chunk` sized pieces (must equal the one-shot result).
tl::expected<Sha256Digest, std::string> hmac_sha256_chunked(std::span<const std::uint8_t> key,
                                                            std::span<const std::uint8_t> message,
                                                            std::size_t chunk);
tl::expected<std::vector<std::uint8_t>, std::string> pbkdf2_sha256(std::span<const std::uint8_t> password,
                                                                   std::span<const std::uint8_t> salt,
                                                                   std::uint32_t iterations,
                                                                   std::size_t derived_key_len);

// ---------------------------------------------------------------------------------------------------------
// Fixed-point decimal (1e-4 resolution): the wire carries decimals as strings, the engine as int64.
// ---------------------------------------------------------------------------------------------------------
inline constexpr std::int64_t kDecimalScale = 10'000;
// "612.5" -> 6125000.  Rejects empty / exponent / whitespace / >4 significant fractional digits / overflow.
tl::expected<std::int64_t, std::string> parse_decimal_e4(std::string_view text);
// 6125000 -> "612.5" (minimal fractional digits, exact inverse of parse_decimal_e4).
std::string format_decimal_e4(std::int64_t value_e4);

// True if any JSON number in `j` is a binary float (the sidecar wire contract forbids them).
bool json_contains_float(const nlohmann::json& j);

// ---------------------------------------------------------------------------------------------------------
// HTTP/1.1 request parsing (llhttp)
// ---------------------------------------------------------------------------------------------------------
struct HttpRequest {
    std::string method;
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    bool keep_alive{false};
    int http_major{0};
    int http_minor{0};
};
// Parses every complete request in `raw`.  chunk_size > 0 feeds the parser in pieces of that size (simulating
// TCP segmentation); 0 feeds everything at once.  Errors carry llhttp's errno name and reason.
tl::expected<std::vector<HttpRequest>, std::string> parse_http_requests(std::string_view raw,
                                                                        std::size_t chunk_size = 0);

// ---------------------------------------------------------------------------------------------------------
// Individual self-checks
// ---------------------------------------------------------------------------------------------------------
Status check_sqlite_wal(const std::filesystem::path& work_dir);
Status check_sha256_hmac();
Status check_pbkdf2();
Status check_asio_strand_timer();
Status check_llhttp();
Status check_json();
Status check_expected();
Status check_zlib();
Status check_curl_build();

struct SelfTestOptions {
    std::filesystem::path work_dir;  // SQLite scratch directory (must support mmap/WAL: not a 9P mount)
};
std::vector<CheckResult> run_self_test(const SelfTestOptions& options);

// ---------------------------------------------------------------------------------------------------------
// Live HTTPS probes (libcurl + Mbed TLS + zlib)
// ---------------------------------------------------------------------------------------------------------
enum class ContentCheck { kNone, kYahooChart, kTwseMis, kJsonArray };

struct HttpsTarget {
    std::string name;
    std::string url;
    std::vector<long> accepted_status;  // HTTP codes that count as success
    ContentCheck content{ContentCheck::kNone};
};

struct HttpsResult {
    std::string name;
    std::string url;
    bool ok{false};
    long http_status{0};
    std::int64_t dns_us{0};
    std::int64_t connect_us{0};
    std::int64_t tls_us{0};
    std::int64_t first_byte_us{0};
    std::int64_t total_us{0};
    std::int64_t wire_bytes{0};  // body bytes as received (possibly compressed)
    std::int64_t body_bytes{0};  // body bytes after content decoding
    std::string content_encoding;
    std::string tls_version;
    std::string tls_cipher;
    std::string detail;
    std::string error;
};

struct LiveHttpOptions {
    std::string ca_bundle;  // PEM bundle passed as CURLOPT_CAINFO; empty -> libcurl default (none compiled in)
    long connect_timeout_ms{10'000};
    long total_timeout_ms{20'000};
};

std::vector<HttpsTarget> default_https_targets();
HttpsResult probe_https(const HttpsTarget& target, const LiveHttpOptions& options);
std::string default_ca_bundle_path();  // Linux: /etc/ssl/certs/ca-certificates.crt ; elsewhere: ""

// RAII curl_global_init / curl_global_cleanup (one per process, before any thread uses libcurl).
class CurlGlobal {
public:
    CurlGlobal();
    ~CurlGlobal();
    CurlGlobal(const CurlGlobal&) = delete;
    CurlGlobal& operator=(const CurlGlobal&) = delete;
    [[nodiscard]] bool ok() const noexcept { return ok_; }

private:
    bool ok_{false};
};

// ---------------------------------------------------------------------------------------------------------
// Process / build introspection
// ---------------------------------------------------------------------------------------------------------
struct ProcessStats {
    bool available{false};
    std::int64_t rss_kb{-1};
    std::int64_t peak_rss_kb{-1};
    std::int64_t threads{-1};
    std::string source;  // "/proc/self/status" or "win32"
};
ProcessStats read_process_stats();

// (component, version) of every linked dependency, read from the libraries at runtime where possible.
std::vector<std::pair<std::string, std::string>> dependency_versions();

// "12.345 ms" from integer microseconds.
std::string format_us(std::int64_t microseconds);

}  // namespace gt::m0
