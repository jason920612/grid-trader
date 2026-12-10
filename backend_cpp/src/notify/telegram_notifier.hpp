// GridTrader route C - M4-C1 non-blocking Telegram notifier (main.py _telegram_queue / _enqueue_telegram_nowait /
// _telegram_worker / _requeue_telegram_deferred / enqueue_telegram_events / POST /api/telegram/test).
//
//   * One worker std::thread (started by the constructor, stopped and JOINED by stop() / the destructor - RAII, never
//     detached, no restart) drains a BOUNDED FIFO (default 200 = asyncio.Queue(maxsize=200)).
//   * enqueue_html() never blocks a trading strand: a short mutex section, no I/O.  Dropped (counted) when the
//     credentials provider reports no token / chat id, when the identical HTML was enqueued less than 5 s ago
//     (dedupe on sha256(html)[:12 bytes], the signature is recorded before the capacity check like Python), when the
//     queue is full, or after stop().
//   * Retryable failures are re-queued after max(retry_after, min(5 s * 2^min(round-1, 4), 60 s)) until the alert is
//     900 s old (_TELEGRAM_MAX_RETRY_AGE_SEC); the deferred set is bounded too (deferred_capacity) and never blocks
//     enqueue.  A minimum interval between two sends rate-limits the bot (default 1 s).
//   * Credentials come from a provider called before every send (and on enqueue for the "configured" check): it MUST
//     be cheap and non-blocking (e.g. a cached copy of the global settings) because enqueue runs on trading strands.
//   * Every wait (rate limit, retry back-off inside the client, idle) is a condition-variable wait that stop()
//     interrupts.  An HTTP request already in flight is bounded by the client's 9 s total timeout.
//   * M4-Fix-2 P2-35: an HTTP 429 retry_after (on any alert or test ping) pauses EVERY later send for retry_after
//     (global, not only the retried message); every text is capped at 4096 code points (cap_telegram_html).
//   * Logs (optional core::Logger) carry the redacted status text only - never the URL, the token or the HTML.
// Must not be destroyed from inside its own provider / HTTP client / logger callbacks.
#pragma once

#include "core/enums.hpp"
#include "core/log.hpp"
#include "engine/engine_types.hpp"
#include "notify/telegram.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace gt::notify {

struct NotifierOptions {
    std::size_t queue_capacity{200};
    std::size_t deferred_capacity{200};
    int max_attempts{3};                                      // per delivery round (client retries)
    std::chrono::milliseconds min_send_interval{1'000};       // rate limit between two sends
    std::chrono::milliseconds dedupe_window{5'000};
    std::chrono::milliseconds requeue_base{5'000};            // 5 s * 2^exp
    std::chrono::milliseconds requeue_cap{60'000};
    std::chrono::milliseconds max_retry_age{900'000};         // 15 min outage window
    std::chrono::milliseconds shutdown_critical_drain{2'000}; // bounded shutdown drain for P0 critical alerts
    std::shared_ptr<const core::Logger> logger;               // optional
};

// Returns true for P0 operator-action alerts routed to the priority lane (never dropped behind normal chatter).
[[nodiscard]] bool is_critical_event_kind(std::string_view kind) noexcept;

struct NotifierStats {
    std::uint64_t enqueued{0};              // accepted by enqueue_html
    std::uint64_t sent{0};                  // delivered (HTTP 200)
    std::uint64_t dropped_full{0};          // queue (or deferred set) full
    std::uint64_t dropped_unconfigured{0};  // no token / chat id (on enqueue or at send time)
    std::uint64_t dropped_stopped{0};       // enqueued after stop() or discarded by stop()
    std::uint64_t deduped{0};               // identical HTML within the dedupe window
    std::uint64_t failed{0};                // final non-retryable failure (permanent 4xx, read timeout)
    std::uint64_t requeued{0};              // retryable failure scheduled for a later round
    std::uint64_t expired{0};               // retryable alert older than max_retry_age, dropped
    std::string last_error;                 // M4 P1-5: last failed / retried delivery status text (token redacted)
};

class TelegramNotifier {
public:
    using CredentialsProvider = std::function<TelegramCredentials()>;

    TelegramNotifier(std::shared_ptr<feeds::IHttpClient> http, CredentialsProvider credentials,
                     NotifierOptions options = {});
    ~TelegramNotifier();
    TelegramNotifier(const TelegramNotifier&) = delete;
    TelegramNotifier& operator=(const TelegramNotifier&) = delete;
    TelegramNotifier(TelegramNotifier&&) = delete;
    TelegramNotifier& operator=(TelegramNotifier&&) = delete;

    // Never blocks; true when queued.  `critical = true` routes to the P0 lane (evicting normal chatter if full).
    bool enqueue_html(std::string html, bool critical = false);
    // Formats (format_event_telegram_html with account / label injection) and enqueues; events carrying a truthy
    // "_notified" flag are skipped.  Returns the number of messages queued.
    std::size_t enqueue_events(const std::vector<engine::EngineEvent>& events, core::BrokerType account,
                               std::string_view label);
    // POST /api/telegram/test: synchronous send of format_test_message_html (3 attempts, back-off interruptible by
    // stop()); {ok, "Telegram 通知發送成功"} or the failure text (HTTP 400 detail in main.py).
    // M4-Fix-2 P2-35: at most kMaxConcurrentTests run at once - an extra caller gets kTestBusyMessage at once (never
    // pins an HTTP worker); during a global 429 pause it fails at once with kRateLimitedPrefix + seconds left; a 429
    // it receives itself pauses the alert worker too.
    SendResult send_test(core::BrokerType account, std::string_view label);
    static constexpr int kMaxConcurrentTests = 1;
    static constexpr std::string_view kTestBusyMessage = "Telegram 測試訊息正在發送中，請稍候再試";
    static constexpr std::string_view kRateLimitedPrefix = "Telegram API 限流中（HTTP 429），請於 ";

    // Final: wakes every wait, discards pending / deferred alerts (dropped_stopped) and joins the worker.
    void stop() noexcept;
    [[nodiscard]] bool running() const;
    [[nodiscard]] NotifierStats stats() const;
    [[nodiscard]] std::size_t pending() const;  // queued + deferred
    // Tests: waits until nothing is queued, deferred or in flight (or the notifier stopped).
    bool wait_idle(std::chrono::milliseconds timeout) const;

private:
    using Clock = std::chrono::steady_clock;
    struct Item {
        std::string html;
        Clock::time_point enqueued;
        int round{0};
        bool critical{false};
    };
    struct PromoteSummary {
        std::uint64_t expired{0};
        std::uint64_t expired_critical{0};
        std::uint64_t dropped_full{0};
        std::uint64_t dropped_critical{0};
        std::uint64_t evicted_normal{0};
    };
    enum class Outcome : std::uint8_t { Sent, Unconfigured, Failed, Retry };

    void run();
    Outcome deliver(const Item& item, SendResult& result, int max_attempts_override = 0,
                    const std::atomic<bool>* cancel_flag = nullptr, int total_timeout_ms_override = 0);
    struct LogRecord {
        core::LogLevel level{core::LogLevel::Info};
        std::string event;
        std::vector<core::LogField> fields;
    };
    // Applies a delivery outcome; returns what to log once the lock is released ("" event = nothing).
    LogRecord settle_locked(Item item, Outcome outcome, const SendResult& result, Clock::time_point now);
    PromoteSummary promote_due_locked(Clock::time_point now);
    void log_promote_summary(const PromoteSummary& ps) const;
    bool interruptible_sleep(std::chrono::milliseconds d);
    bool configured_now() const;
    void log(core::LogLevel level, std::string_view event, const std::vector<core::LogField>& fields) const;

    std::shared_ptr<feeds::IHttpClient> http_;
    CredentialsProvider credentials_;
    NotifierOptions opts_;

    mutable std::mutex mu_;
    // M4-Fix-2 P2-34: one condition variable per kind of waiter, so a notify can never be consumed by the wrong one
    // (an enqueue notify_one landing on an HTTP thread's send_test back-off used to leave the worker asleep).
    std::condition_variable work_cv_;          // ONLY the worker waits here: enqueue / stop / 429 pause change
    std::condition_variable sleep_cv_;         // back-off sleeps inside the client (worker + send_test): stop only
    mutable std::condition_variable idle_cv_;  // worker progress (tests)
    std::deque<Item> critical_queue_;  // P0 critical lane: always drained before normal queue_
    std::deque<Item> queue_;
    std::multimap<Clock::time_point, Item> deferred_;
    std::unordered_map<std::string, Clock::time_point> recent_;  // dedupe signatures
    Clock::time_point next_send_at_{};
    Clock::time_point paused_until_{};  // M4-Fix-2 P2-35: global HTTP 429 retry_after pause (every later send waits)
    NotifierStats stats_;
    bool busy_{false};
    bool stopping_{false};
    bool stopped_{false};
    std::atomic<bool> cancel_http_{false};  // cooperatively aborts normal in-flight HTTP calls on stop()
    std::atomic<int> tests_in_flight_{0};  // M4-Fix-2 P2-35: concurrent send_test() bound
    std::mutex join_mu_;  // serialises concurrent stop() calls around join()
    std::thread worker_;  // last member: started after everything above is initialised
};

}  // namespace gt::notify
