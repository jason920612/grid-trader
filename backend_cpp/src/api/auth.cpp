// GridTrader route C - PIN / session authentication (see auth.hpp).
#include "api/auth.hpp"

#include "core/civil_time.hpp"
#include "core/crypto.hpp"
#include "core/enums.hpp"
#include "core/text.hpp"
#include "storage/codec_common.hpp"

#include <algorithm>
#include <charconv>

namespace gt::api {
namespace crypto = core::crypto;
using core::text::py_strip;

namespace {

void prune(std::deque<PinRateLimiter::Token>& dq, std::int64_t now_ms, std::int64_t window_ms) {
    while (!dq.empty() && now_ms - dq.front().at_ms > window_ms) dq.pop_front();
}

void erase_token(std::deque<PinRateLimiter::Token>& dq, std::uint64_t id) {
    const auto it = std::find_if(dq.begin(), dq.end(), [id](const PinRateLimiter::Token& t) { return t.id == id; });
    if (it != dq.end()) dq.erase(it);
}

// V-P1-09: reject malformed or expired tokens BEFORE touching SecretsStore.
bool looks_like_live_session_token(std::string_view token, std::int64_t now_s) noexcept {
    const std::string_view tok = py_strip(token);
    if (tok.empty()) return false;
    const auto d1 = tok.find('.');
    if (d1 == std::string_view::npos) return false;
    const auto d2 = tok.find('.', d1 + 1);
    if (d2 == std::string_view::npos || tok.find('.', d2 + 1) != std::string_view::npos) return false;
    const std::string_view exp_s = tok.substr(0, d1);
    const std::string_view nonce = tok.substr(d1 + 1, d2 - d1 - 1);
    const std::string_view sig = tok.substr(d2 + 1);
    if (exp_s.empty() || nonce.empty() || sig.empty()) return false;
    std::int64_t exp = 0;
    const char* first = exp_s.data();
    if (exp_s.front() == '+') ++first;
    const auto [ptr, ec] = std::from_chars(first, exp_s.data() + exp_s.size(), exp);
    if (ec != std::errc() || ptr != exp_s.data() + exp_s.size() || first == exp_s.data() + exp_s.size()) return false;
    if (exp <= now_s || (now_s >= 0 && (exp - now_s) > (crypto::kSessionTtlSeconds + 60))) return false;
    return true;
}

HttpResponse unprocessable(std::string_view type, std::string_view msg) {
    nlohmann::ordered_json err = nlohmann::ordered_json::object();
    err["type"] = std::string(type);
    err["loc"] = nlohmann::ordered_json::array({"body", "pin"});
    err["msg"] = std::string(msg);
    nlohmann::ordered_json body = nlohmann::ordered_json::object();
    body["detail"] = nlohmann::ordered_json::array({err});
    return HttpResponse::json(422, body);
}

}  // namespace

// ------------------------------------------------------------------------------------------- PinRateLimiter
bool PinRateLimiter::is_limited(const std::string& ip, std::int64_t now_ms, bool bypass_global) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (const auto it = per_ip_.find(ip); it != per_ip_.end()) {
        prune(it->second, now_ms, kPinFailWindowMs);
        if (it->second.size() >= kPinMaxFails) return true;
    }
    if (bypass_global) {
        // V-P1-20: bounded dedicated global bucket for emergency kill-engage (survives normal brute-force, blocks kill brute-force).
        prune(kill_global_5m_, now_ms, kPinFailWindowMs);
        if (kill_global_5m_.size() >= kPinKillGlobalMaxFails) return true;
        prune(kill_global_1h_, now_ms, kPinLongWindowMs);
        return kill_global_1h_.size() >= kPinKillGlobalLongMaxFails;
    }
    prune(global_5m_, now_ms, kPinFailWindowMs);
    if (global_5m_.size() >= kPinGlobalMaxFails) return true;
    prune(global_1h_, now_ms, kPinLongWindowMs);
    return global_1h_.size() >= kPinGlobalLongMaxFails;
}

std::optional<PinRateLimiter::Token> PinRateLimiter::reserve(const std::string& ip, std::int64_t now_ms, bool bypass_global) {
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto existing = per_ip_.find(ip);
    if (existing != per_ip_.end()) {
        prune(existing->second, now_ms, kPinFailWindowMs);
        if (existing->second.size() >= kPinMaxFails) return std::nullopt;
    }
    if (bypass_global) {
        prune(kill_global_5m_, now_ms, kPinFailWindowMs);
        if (kill_global_5m_.size() >= kPinKillGlobalMaxFails) return std::nullopt;
        prune(kill_global_1h_, now_ms, kPinLongWindowMs);
        if (kill_global_1h_.size() >= kPinKillGlobalLongMaxFails) return std::nullopt;
    } else {
        prune(global_5m_, now_ms, kPinFailWindowMs);
        if (global_5m_.size() >= kPinGlobalMaxFails) return std::nullopt;
        prune(global_1h_, now_ms, kPinLongWindowMs);
        if (global_1h_.size() >= kPinGlobalLongMaxFails) return std::nullopt;
    }
    if (per_ip_.size() > 1000 || (existing == per_ip_.end() && per_ip_.size() >= kPinMaxIpBuckets)) {  // drop stale IP buckets
        for (auto it = per_ip_.begin(); it != per_ip_.end();) {
            if (it->second.empty() || now_ms - it->second.back().at_ms > kPinFailWindowMs) it = per_ip_.erase(it);
            else ++it;
        }
    }
    // V-P1-20: hard cap on per-IP map to prevent distributed unique-IP memory amplification.
    if (per_ip_.find(ip) == per_ip_.end() && per_ip_.size() >= kPinMaxIpBuckets) return std::nullopt;
    const Token t{now_ms, next_id_++};
    auto& dq = per_ip_[ip];
    prune(dq, now_ms, kPinFailWindowMs);
    dq.push_back(t);
    if (bypass_global) {
        kill_global_5m_.push_back(t);
        kill_global_1h_.push_back(t);
    } else {
        global_5m_.push_back(t);
        global_1h_.push_back(t);
    }
    return t;
}

void PinRateLimiter::refund(const std::string& ip, const Token& token) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (const auto it = per_ip_.find(ip); it != per_ip_.end()) erase_token(it->second, token.id);
    erase_token(global_5m_, token.id);
    erase_token(global_1h_, token.id);
    erase_token(kill_global_5m_, token.id);
    erase_token(kill_global_1h_, token.id);
}

// ------------------------------------------------------------------------------------------- PinVerifyCache
PinVerifyCache::PinVerifyCache() {
    auto k = crypto::random_bytes(32);
    key_.assign(k.begin(), k.end());
    crypto::secure_zero(k);
}

std::string PinVerifyCache::token_of(std::string_view pin) const {
    return crypto::hex_encode(crypto::hmac_sha256(crypto::bytes_of(key_), crypto::bytes_of(pin)));
}

bool PinVerifyCache::valid(const std::string& stored_hash, std::string_view candidate, std::int64_t now_ms) {
    const std::string_view cand = py_strip(candidate);
    if (cand.empty() || stored_hash.empty()) return false;
    const auto key = std::make_pair(stored_hash, token_of(cand));
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(key);
    if (it != entries_.end() && it->second > now_ms) {
        it->second = now_ms + kPinCacheTtlMs;
        return true;
    }
    return false;
}

void PinVerifyCache::clear() {
    const std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
}

void PinVerifyCache::seed(const std::string& stored_hash, std::string_view pin, std::int64_t now_ms) {
    if (stored_hash.empty() || pin.empty()) return;
    const auto key = std::make_pair(stored_hash, token_of(pin));
    const std::lock_guard<std::mutex> lock(mutex_);
    if (entries_.size() > 64) entries_.clear();
    entries_[key] = now_ms + kPinCacheTtlMs;
}

// --------------------------------------------------------------------------------------------- WsTicketBook
std::string WsTicketBook::issue(std::int64_t now_ms) {
    const std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = tickets_.begin(); it != tickets_.end();) {
        if (it->second < now_ms) it = tickets_.erase(it);
        else ++it;
    }
    // P3-6: bound pending WS ticket book to 256 entries so repeated calls cannot grow memory unboundedly
    while (tickets_.size() >= 256) {
        auto oldest = std::min_element(tickets_.begin(), tickets_.end(),
                                       [](const auto& a, const auto& b) { return a.second < b.second; });
        tickets_.erase(oldest);
    }
    const std::string ticket = crypto::urlsafe_base64_encode(crypto::random_bytes(24), false);
    tickets_[ticket] = now_ms + kWsTicketTtlMs;
    return ticket;
}

bool WsTicketBook::consume(std::string_view ticket, std::int64_t now_ms) {
    if (ticket.empty()) return false;
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = tickets_.find(std::string(ticket));
    if (it == tickets_.end()) return false;
    const bool ok = it->second >= now_ms;
    tickets_.erase(it);  // single use even when expired
    return ok;
}

void WsTicketBook::clear() {
    const std::lock_guard<std::mutex> lock(mutex_);
    tickets_.clear();
}

// ---------------------------------------------------------------------------------------------- AuthService
AuthService::AuthService(storage::DataStore& store, const core::IClock& clock, storage::EnvLookup env)
    : store_(store), clock_(clock), env_(std::move(env)) {}

storage::AppSettings AuthService::settings() { return store_.pin_auth_settings(); }

bool AuthService::has_pin_enabled(const storage::AppSettings& s) noexcept {
    return !py_strip(s.access_pin_hash).empty() || !py_strip(s.access_pin).empty();
}

bool AuthService::is_emergency_kill_engage_request(const HttpRequest& req) noexcept {
    if (req.method != "POST") return false;
    if (req.path == "/api/accounts/kill-all") return req.body.size() <= 4096;
    if (req.path != "/api/kill-switch") return false;
    // V-P1-20: require a valid X-Account-Id AND explicit {"enabled": true} so missing-header 428 Oracles
    // and kill-switch disable requests NEVER receive emergency kill rate-limit or priority-lane privileges.
    const auto aid = req.header("x-account-id");
    if (!aid || !core::parse_enum<core::BrokerType>(py_strip(*aid))) return false;
    if (req.body.empty() || req.body.size() > 4096) return false;
    try {
        const auto body = storage::codec::parse_json(req.body, 8);
        return body.is_object() && body.contains("enabled") && body["enabled"].is_boolean() && body["enabled"].get<bool>();
    } catch (...) {
        return false;
    }
}

bool AuthService::allow_kill_priority_dispatch(const HttpRequest& req) {
    if (!is_emergency_kill_engage_request(req)) return false;
    // D07-P2-1: check X-Access-Pin rate-limit / PBKDF2 cap even if a fake X-Session-Token is also attached.
    std::string pin(py_strip(req.header("x-access-pin").value_or("")));
    crypto::WipeOnExit<std::string> wipe(pin);
    if (req.path == "/api/accounts/kill-all") {
        // A first PIN verification stays on the normal worker pool. Never run
        // PBKDF2 here, and still require the full guard on the dispatch worker.
        try {
            const auto s = settings();
            if (!has_pin_enabled(s)) return true;
            const std::string token(py_strip(req.header("x-session-token").value_or("")));
            if (!token.empty() && verify_session(s, token)) return true;
            return !pin.empty() && !limiter_.is_limited(client_ip(req), mono_ms(), true) && pin_cached_valid(s, pin);
        } catch (const std::exception&) {
            return false;
        }
    }
    if (!pin.empty()) {
        if (limiter_.is_limited(client_ip(req), mono_ms(), true)) return false;
        if (kill_pbkdf2_inflight_.load(std::memory_order_acquire) >= 1) return false;
    }
    return true;
}

std::string AuthService::signing_key() {
    // Wave 0 P0-5: derive HMAC session key from the 0600 SecretsStore master key, never plaintext grid_trader.db
    return store_.secrets().session_signing_key(!store_.read_only());
}

bool AuthService::verify_session(const storage::AppSettings& s, std::string_view token) {
    const std::string binding = crypto::session_binding(s.access_pin_hash, s.access_pin);
    const std::int64_t now = now_s();
    if (binding.empty() || !looks_like_live_session_token(token, now)) return false;
    auto key = store_.secrets().try_session_signing_key();
    if (!key || key->empty()) return false;
    crypto::WipeOnExit<std::string> wipe(*key);
    return crypto::verify_session_token(crypto::bytes_of(*key), binding, token, now);
}

std::optional<std::string> AuthService::issue_session(const storage::AppSettings& s) {
    const std::string binding = crypto::session_binding(s.access_pin_hash, s.access_pin);
    if (binding.empty()) return std::nullopt;
    std::string key = signing_key();
    crypto::WipeOnExit<std::string> wipe(key);
    return crypto::issue_session_token(crypto::bytes_of(key), binding, now_s());
}

bool AuthService::pin_cached_valid(const storage::AppSettings& s, std::string_view candidate) {
    return cache_.valid(std::string(py_strip(s.access_pin_hash)), candidate, mono_ms());
}

bool AuthService::verify_pin_cached(const storage::AppSettings& s, std::string_view candidate) {
    const std::string stored(py_strip(s.access_pin_hash));
    const std::string_view cand = py_strip(candidate);
    if (stored.empty()) return crypto::verify_pin(s.access_pin_hash, s.access_pin, cand);
    if (cache_.valid(stored, cand, mono_ms())) return true;
    const bool ok = crypto::verify_pin(s.access_pin_hash, s.access_pin, cand);
    if (ok) cache_.seed(stored, cand, mono_ms());
    return ok;
}

std::string AuthService::client_ip(const HttpRequest& req) const {
    const std::string& peer = req.peer_ip;
    if (peer == "127.0.0.1" || peer == "::1" || peer == "localhost") {
        const auto trusted = [&](const char* key) {
            const auto value = core::text::ascii_lower(py_strip(env_(key).value_or("")));
            return value == "1" || value == "true" || value == "yes";
        };
        if (trusted("GRIDTRADER_TRUST_CF_HEADER")) {
            const std::string cf(py_strip(req.header("cf-connecting-ip").value_or("")));
            if (!cf.empty()) return cf;
        }
        if (trusted("GRIDTRADER_TRUST_REVERSE_PROXY")) {
            const std::string real(py_strip(req.header("x-real-ip").value_or("")));
            if (!real.empty()) return real;
        }
    }
    return peer.empty() ? std::string("unknown") : peer;
}

GuardResult AuthService::guard(const HttpRequest& req) {
    GuardResult g;
    if (req.method == "POST" && req.path == "/api/accounts/kill-all" && req.body.size() > 4096) {
        g.reject = HttpResponse::detail(413, "請求內容過大");
        return g;
    }
    storage::AppSettings s;
    try {
        s = settings();
    } catch (const std::exception&) {
        g.reject = HttpResponse::detail(503, "系統驗證／組態讀取逾時，請稍後重試");
        return g;
    }
    if (!has_pin_enabled(s)) return g;
    const std::string token(py_strip(req.header("x-session-token").value_or("")));
    if (!token.empty()) {
        try {
            if (verify_session(s, token)) return g;
        } catch (const std::exception&) {
            // V-P1-09: never throw HTTP 500 on session check so X-Access-Pin / emergency kill-switch stays reachable.
        }
    }
    g.session_invalid = !token.empty();
    const std::string ip = client_ip(req);
    std::string provided(py_strip(req.header("x-access-pin").value_or("")));
    crypto::WipeOnExit<std::string> wipe(provided);
    const bool emergency_kill = is_emergency_kill_engage_request(req);
    if (provided.empty()) {
        g.reject = limiter_.is_limited(ip, mono_ms(), emergency_kill) ? HttpResponse::detail(429, "PIN 碼嘗試次數過多，請稍後再試")
                                                                      : HttpResponse::detail(401, "需要輸入存取 PIN 碼");
        return g;
    }
    // M2 red-team P1-2 + V-P1-20: consult rate limiter BEFORE verified-PIN cache; emergency kill-engage routes use
    // a dedicated bounded global bucket (16/5m, 32/1h) so normal brute-force cannot lock out Kill Switch AND
    // distributed attackers cannot brute-force Kill Switch unboundedly.
    const auto slot = limiter_.reserve(ip, mono_ms(), emergency_kill);
    if (!slot) {
        g.reject = HttpResponse::detail(429, "PIN 碼嘗試次數過多，請稍後再試");
        return g;
    }
    bool verified = pin_cached_valid(s, provided);
    if (!verified) {
        struct ScopedKillPbkdf2 {
            std::atomic<int>* ctr{nullptr};
            ~ScopedKillPbkdf2() {
                if (ctr != nullptr) ctr->fetch_sub(1, std::memory_order_release);
            }
        } guard_slot;
        if (emergency_kill) {
            int cur = kill_pbkdf2_inflight_.load(std::memory_order_acquire);
            while (cur < 2 && !kill_pbkdf2_inflight_.compare_exchange_weak(cur, cur + 1, std::memory_order_acq_rel)) {
            }
            if (cur >= 2) {
                limiter_.refund(ip, *slot);
                g.reject = HttpResponse::detail(429, "系統正忙於驗證急停憑證，請使用裝置 Session 或稍後重試");
                return g;
            }
            guard_slot.ctr = &kill_pbkdf2_inflight_;
        }
        verified = verify_pin_cached(s, provided);
    }
    if (!verified) {
        g.reject = HttpResponse::detail(401, "需要輸入存取 PIN 碼");
        return g;
    }
    limiter_.refund(ip, *slot);
    return g;
}

HttpResponse AuthService::verify_endpoint(const HttpRequest& req) {
    // D07-P1-1: enforce strict 4 KiB body cap & IP rate limit BEFORE JSON parsing (prevents unauth DOM OOM)
    if (req.body.size() > 4096) return HttpResponse::detail(413, "請求內容過大");
    const std::string ip = client_ip(req);
    if (limiter_.is_limited(ip, mono_ms())) return HttpResponse::detail(429, "PIN 碼錯誤次數過多，請稍後再試");
    std::string pin;
    try {
        const auto body = storage::codec::parse_json(req.body, 32);
        if (!body.is_object() || !body.contains("pin")) return unprocessable("missing", "Field required");
        if (!body["pin"].is_string()) return unprocessable("string_type", "Input should be a valid string");
        pin = body["pin"].get<std::string>();
    } catch (const storage::codec::CodecError&) {
        return unprocessable("json_invalid", "JSON decode error");
    }
    crypto::WipeOnExit<std::string> wipe(pin);
    storage::AppSettings s;
    try {
        s = settings();
    } catch (const std::exception&) {
        return HttpResponse::detail(503, "系統驗證／組態讀取逾時，請稍後重試");
    }
    nlohmann::ordered_json ok = nlohmann::ordered_json::object();
    ok["ok"] = true;
    if (!has_pin_enabled(s)) return HttpResponse::json(200, ok);
    std::string cand(py_strip(pin));
    crypto::WipeOnExit<std::string> wipe_cand(cand);
    if (cand.empty()) {
        return limiter_.is_limited(ip, mono_ms()) ? HttpResponse::detail(429, "PIN 碼錯誤次數過多，請稍後再試")
                                                  : HttpResponse::detail(401, "PIN 碼錯誤");
    }
    // P1-2: limiter first (a cached PIN is no oracle), refund on success only.
    const auto slot = limiter_.reserve(ip, mono_ms());
    if (!slot) return HttpResponse::detail(429, "PIN 碼錯誤次數過多，請稍後再試");
    if (!verify_pin_cached(s, cand)) return HttpResponse::detail(401, "PIN 碼錯誤");
    limiter_.refund(ip, *slot);
    const auto tok = issue_session(s);
    ok["session_token"] = tok ? nlohmann::ordered_json(*tok) : nlohmann::ordered_json(nullptr);
    return HttpResponse::json(200, ok);
}

HttpResponse AuthService::session_endpoint() {
    storage::AppSettings s;
    try {
        s = settings();
    } catch (const std::exception&) {
        return HttpResponse::detail(503, "系統驗證／組態讀取逾時，請稍後重試");
    }
    nlohmann::ordered_json out = nlohmann::ordered_json::object();
    out["ok"] = true;
    if (!has_pin_enabled(s)) {
        out["session_token"] = "";
        out["expires_at"] = 0;
        return HttpResponse::json(200, out);
    }
    const std::string tok = issue_session(s).value_or("");
    std::int64_t exp = 0;
    if (const auto dot = tok.find('.'); dot != std::string::npos) exp = std::stoll(tok.substr(0, dot));
    out["session_token"] = tok;
    out["expires_at"] = exp;
    return HttpResponse::json(200, out);
}

HttpResponse AuthService::ws_ticket_endpoint() {
    nlohmann::ordered_json out = nlohmann::ordered_json::object();
    out["ticket"] = tickets_.issue(mono_ms());
    return HttpResponse::json(200, out);
}

WsDecision AuthService::ws_open(const HttpRequest& req, const ExtraHosts& extra) {
    if (!websocket_origin_allowed(req, extra)) return WsDecision{false, 4403};
    storage::AppSettings s;
    try {
        s = settings();
    } catch (const std::exception&) {
        return WsDecision{false, 1013};
    }
    if (has_pin_enabled(s)) {
        const std::string ticket(py_strip(req.query_param("ticket").value_or("")));
        if (!tickets_.consume(ticket, mono_ms())) return WsDecision{false, 4401};
    }
    return WsDecision{true, 1000};
}

}  // namespace gt::api
