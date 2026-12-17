// GridTrader route C - libcurl HTTP/1.1 client for the standalone native Shioaji 1.8.1 daemon.
//
// Paranoid security & safety invariants:
//   - Linux: connects strictly over verified 0600 UDS socket inside 0700 owner-only dir via CURLOPT_UNIX_SOCKET_PATH.
//   - Windows / sim test seam: connects strictly to numeric IPv4 loopback http://127.0.0.1:<port>.
//   - Proxies and redirects unconditionally disabled; EVERY curl_easy_setopt return code is checked.
//   - Dispatched proof (A05 / P2-01): dispatched = false ONLY when ALL three curl_easy_getinfo counters succeed and
//     return 0 AND CURLcode is strictly pre-connect refusal (COULDNT_CONNECT / COULDNT_RESOLVE_HOST / URL_MALFORMAT).
//   - X-Shioaji-Instance (P1-05): parsed strictly from the FINAL HTTP response header block, rejecting duplicate
//     conflicting headers.
//   - Zero binary floats & strict integers (P1-14): JSON decoded via feeds::parse_feed_json; strict_json_int64 parses
//     only exact integers or pure-digit strings via std::from_chars (never strtod/trunc).
#pragma once

#include "broker/sidecar_rpc.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace gt::broker::native {

struct NativeEndpoint {
    std::string uds_path;     // Linux UDS path (non-empty when use_uds == true)
    std::string base_url;     // "http://localhost" (UDS) or "http://127.0.0.1:<port>" (loopback TCP)
    std::string auth_header;  // "Bearer <api_key>:<secret_key>" (never logged; wiped on teardown)
    bool use_uds{false};
};

struct NativeHttpRequest {
    std::string method{"GET"};
    std::string path;  // "/api/v1/..."
    std::string body;
    int timeout_ms{15'000};
    int connect_timeout_ms{5'000};
    bool is_mutation{false};
    bool require_auth{true};
    const std::atomic<bool>* cancel_flag{nullptr};
    const std::atomic<bool>* kill_flag{nullptr};  // P1-01: pre-connect abort ONLY (never hides dispatched order_id)
    std::size_t max_body_bytes{std::size_t{16} << 20U};
};

struct NativeHttpResponse {
    bool transport_ok{false};
    int http_status{0};
    std::string body;
    std::string instance_id;       // X-Shioaji-Instance from final HTTP response header block
    int instance_header_count{0};  // >1 indicates ambiguous duplicate instance headers
    std::string content_type;
    bool dispatched{false};
    bool kill_aborted{false};
    bool timed_out{false};
    bool transport_error{false};
    bool body_overflow{false};
    std::string error;
};

// Validates that loopback TCP base_url targets strictly numeric http://127.0.0.1:<port>.
[[nodiscard]] bool is_loopback_http_url(std::string_view url) noexcept;

// Verifies on POSIX that uds_path is exact 0600 socket owned by current UID inside exact 0700 owner-only directory.
[[nodiscard]] std::optional<std::string> verify_uds_permissions(const std::string& uds_path);

// Performs a single HTTP/1.1 request against the local native Shioaji daemon.
[[nodiscard]] NativeHttpResponse perform_native_http(const NativeEndpoint& ep, const NativeHttpRequest& req);

// Parses JSON body strictly without binary floats via feeds::parse_feed_json.
[[nodiscard]] tl::expected<FeedJson, std::string> parse_native_json(std::string_view body);

// Strict checked int64 parser: accepts ONLY exact JSON integers (within int64_t range) or pure ASCII integer strings.
// Rejects decimals ("1000.5"), scientific notation, booleans, overflow, and whitespace garbage (zero strtod!).
[[nodiscard]] std::optional<std::int64_t> strict_json_int64(const FeedJson& v) noexcept;

// Maps HTTP / transport / X-Shioaji-Instance errors into GridTrader RpcError with paranoid fail-closed classification.
[[nodiscard]] RpcError map_native_http_error(const std::string& rpc_method, bool is_mutation,
                                             const NativeHttpResponse& resp,
                                             std::string_view expected_instance_id);

// Builds an explicit definitely-unsent pre-dispatch RpcError (outcome_unknown: false).
[[nodiscard]] RpcError make_unsent_error(const std::string& rpc_method, int code, std::string message,
                                         std::string exc_type = {}, int status_code = 0);

// URL-encodes one path segment or query parameter (RFC 3986 unreserved characters only).
[[nodiscard]] std::string url_encode(std::string_view raw);

// Scrubs sensitive query values (e.g. person_id=...) from diagnostic strings.
[[nodiscard]] std::string redact_url_diagnostics(std::string_view raw);

}  // namespace gt::broker::native
