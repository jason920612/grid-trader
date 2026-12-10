// GridTrader route C - PIN / device-session authentication, a port of backend/main.py (lines 83-432, 2397-2449,
// 2556-2623):
//
//   * PIN enabled  <=> (access_pin_hash or access_pin).strip() non-empty (global settings)
//   * X-Session-Token: 30-day HMAC token bound to the PIN hash (a PIN change revokes every session); checked FIRST
//   * X-Access-Pin: process-local cache (HMAC(cache key, pin) -> 30 min sliding TTL) of already verified PINs;
//     missing PIN -> 401 WITHOUT consuming quota (429 if the IP is already limited); otherwise a rate-limit slot is
//     RESERVED FIRST - before the cache lookup AND before PBKDF2 (M2 red-team P1-2: a limited IP gets 429 even for
//     the correct cached PIN, so the cache is never a guessing oracle) - per IP 8 / 5 min, global 30 / 5 min,
//     global 60 / 1 h, and refunded on success only (never wiping other callers' failures).  PBKDF2 runs on the
//     HTTP worker pool, never on the net thread.
//   * WebSocket tickets: single use, 45 s, secrets.token_urlsafe(24).
//   * Client IP: the TCP peer; on loopback CF-Connecting-IP (only with GRIDTRADER_TRUST_CF_HEADER=1/true/yes) then
//     X-Real-IP.
#pragma once

#include "api/http_server.hpp"
#include "api/security.hpp"
#include "core/clock.hpp"
#include "storage/data_store.hpp"
#include "storage/domain_models.hpp"

#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace gt::api {

inline constexpr std::int64_t kPinFailWindowMs = 300'000;
inline constexpr std::size_t kPinMaxFails = 8;
inline constexpr std::size_t kPinGlobalMaxFails = 30;
inline constexpr std::int64_t kPinLongWindowMs = 3'600'000;
inline constexpr std::size_t kPinGlobalLongMaxFails = 60;
inline constexpr std::size_t kPinKillGlobalMaxFails = 16;      // V-P1-20: bounded dedicated kill-switch 5m bucket
inline constexpr std::size_t kPinKillGlobalLongMaxFails = 32;  // V-P1-20: bounded dedicated kill-switch 1h bucket
inline constexpr std::size_t kPinMaxIpBuckets = 4096;          // V-P1-20: hard cap on tracked per-IP buckets
inline constexpr std::int64_t kPinCacheTtlMs = 1'800'000;
inline constexpr std::int64_t kWsTicketTtlMs = 45'000;

class PinRateLimiter {
public:
    struct Token {
        std::int64_t at_ms{0};
        std::uint64_t id{0};
    };
    bool is_limited(const std::string& ip, std::int64_t now_ms, bool bypass_global = false);
    std::optional<Token> reserve(const std::string& ip, std::int64_t now_ms, bool bypass_global = false);
    void refund(const std::string& ip, const Token& token);

private:
    std::mutex mutex_;
    std::map<std::string, std::deque<Token>> per_ip_;
    std::deque<Token> global_5m_;
    std::deque<Token> global_1h_;
    std::deque<Token> kill_global_5m_;
    std::deque<Token> kill_global_1h_;
    std::uint64_t next_id_{1};
};

class PinVerifyCache {
public:
    PinVerifyCache();
    bool valid(const std::string& stored_hash, std::string_view candidate, std::int64_t now_ms);
    void seed(const std::string& stored_hash, std::string_view pin, std::int64_t now_ms);
    void clear();  // main.py _pin_verify_cache.clear() (PIN changed / cleared)

private:
    std::string token_of(std::string_view pin) const;
    std::mutex mutex_;
    std::string key_;
    std::map<std::pair<std::string, std::string>, std::int64_t> entries_;
};

class WsTicketBook {
public:
    std::string issue(std::int64_t now_ms);
    bool consume(std::string_view ticket, std::int64_t now_ms);
    void clear();  // P1-27: revoke all pending single-use WS tickets immediately on PIN change/clear

private:
    std::mutex mutex_;
    std::map<std::string, std::int64_t> tickets_;
};

struct GuardResult {
    std::optional<HttpResponse> reject;
    bool session_invalid{false};  // a presented X-Session-Token was invalid -> X-Session-Invalid: 1
};

class AuthService {
public:
    AuthService(storage::DataStore& store, const core::IClock& clock, storage::EnvLookup env);

    storage::AppSettings settings();  // global settings (throws on storage failure)
    static bool has_pin_enabled(const storage::AppSettings& s) noexcept;
    // V-P1-20: true only for genuine emergency kill-engage requests (prevents 428 Oracle & disables kill-off bypass).
    static bool is_emergency_kill_engage_request(const HttpRequest& req) noexcept;
    // V-P1-20: cheap net-thread priority admission check (keeps unauth PBKDF2 floods from starving priority_workers).
    bool allow_kill_priority_dispatch(const HttpRequest& req);
    bool verify_session(const storage::AppSettings& s, std::string_view token);
    std::optional<std::string> issue_session(const storage::AppSettings& s);
    bool pin_cached_valid(const storage::AppSettings& s, std::string_view candidate);
    bool verify_pin_cached(const storage::AppSettings& s, std::string_view candidate);
    std::string client_ip(const HttpRequest& req) const;

    GuardResult guard(const HttpRequest& req);         // security_and_pin_guard step 4
    HttpResponse verify_endpoint(const HttpRequest& req);  // POST /api/auth/verify
    HttpResponse session_endpoint();                   // POST /api/auth/session
    HttpResponse ws_ticket_endpoint();                 // POST /api/auth/ws-ticket
    WsDecision ws_open(const HttpRequest& req, const ExtraHosts& extra);

    PinRateLimiter& limiter() noexcept { return limiter_; }
    PinVerifyCache& pin_cache() noexcept { return cache_; }
    [[nodiscard]] std::int64_t mono_now_ms() const { return mono_ms(); }
    WsTicketBook& tickets() noexcept { return tickets_; }

private:
    [[nodiscard]] std::int64_t now_s() const { return clock_.now_utc_ms() / 1000; }
    [[nodiscard]] std::int64_t mono_ms() const { return clock_.now_mono_ms(); }
    std::string signing_key();

    storage::DataStore& store_;
    const core::IClock& clock_;
    storage::EnvLookup env_;
    PinRateLimiter limiter_;
    PinVerifyCache cache_;
    WsTicketBook tickets_;
    std::atomic<int> kill_pbkdf2_inflight_{0};
};

}  // namespace gt::api
