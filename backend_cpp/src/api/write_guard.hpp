// GridTrader route C - M4-C2 write-route guard (backend/main.py _run_account_http_mutation + the HTTP replay cache).
//
//   limiter      at most kMaxInflightPerAccount (4) mutating requests per account are in flight (queued on the
//                account strand or running); the 5th gets 503 + `retry-after: 1` ("寫入佇列忙碌...").  A slot is held
//                until the strand job FINISHES (not when the HTTP caller gave up), like Python's worker finally.
//   in flight    the same (account, X-Idempotency-Key) still executing -> 409 (never a second order).
//   deadline     the HTTP caller waits at most `timeout_ms` (25 s).  A job that has not STARTED when the caller times
//                out is cancelled and never touches the broker / ledger; a job already running finishes and its
//                result is handed to on_late (WebSocket refresh + Telegram) exactly once.  The caller gets 504 with
//                the Python detail; unknown_outcome_on_timeout adds `X-Order-Outcome: unknown`.
//   replay       idempotent writes (orders, bot / ETF creation, withdrawals, manual fills): the first 2xx answer is
//                fingerprinted in the account ledger kv "idem:#http#{key}" = {method, path, request_sha256, status,
//                response}.  The same key + a DIFFERENT request (method, path, query, body) is 409; the same key + the
//                same request is replayed from the LIVE state of what the first request created (the engine's own
//                idempotency "idem:{key}" - main.py semantics: a replay never sends a second order and reports the
//                order's current status, e.g. filled since).  Non-2xx outcomes are never fingerprinted.
#pragma once

#include "api/req_util.hpp"
#include "core/enums.hpp"
#include "engine/account_actor.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>

namespace gt::api {

inline constexpr int kMaxInflightPerAccount = 4;
inline constexpr std::int64_t kMutationTimeoutMs = 25'000;
inline constexpr std::int64_t kReadTimeoutMs = 15'000;

// A strand command of a route: runs on the account strand, returns the JSON body (or throws).
using StrandFn = std::function<Json(engine::EngineContext&, engine::OrderGateway&)>;

struct MutationOptions {
    std::optional<std::string> idempotency_key;  // in-flight 409 + HTTP replay (when replay is true)
    bool replay{false};                          // store / replay the 2xx response under the key
    bool unknown_outcome_on_timeout{true};
    std::int64_t timeout_ms{0};                  // 0 = the guard default (25 s)
    bool local_review{false};
    std::function<void(const Json&)> on_late;    // result of a job that finished after the caller's timeout
};

class WriteGuard {
public:
    explicit WriteGuard(std::int64_t default_timeout_ms = kMutationTimeoutMs) : default_timeout_ms_(default_timeout_ms) {}

    // RAII slot: one in-flight mutation of `account` (+ its idempotency key).
    class Slot {
    public:
        Slot(WriteGuard& g, core::BrokerType account, std::optional<std::string> key);
        ~Slot();
        Slot(const Slot&) = delete;
        Slot& operator=(const Slot&) = delete;

    private:
        WriteGuard& g_;
        core::BrokerType account_;
        std::optional<std::string> key_;
    };
    // 409 (key in flight) / 503 + retry-after (account full) as HttpError; otherwise a held slot.
    [[nodiscard]] std::shared_ptr<Slot> acquire(core::BrokerType account,
                                                const std::optional<std::string>& idempotency_key);

    // Runs fn on the actor strand under a slot with the deadline / cancellation / late-result semantics above.
    Json run(engine::AccountActor& actor, core::BrokerType account, const MutationOptions& opts, StrandFn fn);

    // HTTP replay fingerprint (ledger kv): false = new key; true = the same request was answered 2xx before; throws
    // HttpError(409) for the same key with a different request.
    bool replay_seen(storage::LedgerDb& ledger, const std::string& key, const HttpRequest& req,
                     const std::string& review_digest = {});
    void replay_store(storage::LedgerDb& ledger, const std::string& key, const HttpRequest& req, const HttpResponse& resp,
                      const std::string& now_iso, const std::string& review_digest = {});

    [[nodiscard]] int inflight(core::BrokerType account) const;
    [[nodiscard]] std::int64_t default_timeout_ms() const noexcept { return default_timeout_ms_; }
    void set_default_timeout_ms(std::int64_t ms) noexcept { default_timeout_ms_ = ms; }

private:
    mutable std::mutex mu_;
    std::map<core::BrokerType, int> inflight_;
    std::set<std::pair<core::BrokerType, std::string>> keys_;
    std::int64_t default_timeout_ms_;
};

// Runs a READ on the account strand (previews, list rebuilds): 15 s -> 503 "帳號 X 讀取逾時...".
Json run_read(engine::AccountActor& actor, core::BrokerType account, StrandFn fn, std::int64_t timeout_ms = kReadTimeoutMs);
// H01: non-cancellable urgent dispatch (e.g. single-account Kill Switch emergency cancel sweep): HTTP wait times out
// after timeout_ms, but the posted strand task STILL executes unconditionally once dequeued!
Json run_read_uncancellable(engine::AccountActor& actor, core::BrokerType account, StrandFn fn,
                            std::int64_t timeout_ms = kReadTimeoutMs);

// sha256 hex of "METHOD\nPATH\nQUERY\nBODY" (the replay identity of a request).
std::string request_fingerprint(const HttpRequest& req);

}  // namespace gt::api
