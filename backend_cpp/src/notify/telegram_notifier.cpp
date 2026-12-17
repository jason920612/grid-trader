// GridTrader route C - M4-C1 non-blocking Telegram notifier (see telegram_notifier.hpp).
#include "notify/telegram_notifier.hpp"

#include "core/clock.hpp"
#include "core/crypto.hpp"
#include "core/text.hpp"
#include "notify/format.hpp"
#include "notify/py_format.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>

namespace gt::notify {
namespace {

constexpr std::size_t kDedupePruneAbove = 256;   // main.py: prune when > 256 signatures
constexpr std::size_t kDedupeHardCap = 4'096;    // C++ memory bound on top of the 15 s prune

std::string signature(std::string_view html) {
    const auto digest = core::crypto::sha256(core::crypto::bytes_of(html));
    return core::crypto::hex_encode(core::crypto::ByteView(digest.data(), 12));  // sha256(...).hexdigest()[:24]
}

std::int64_t ms_between(std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
}

}  // namespace

bool is_critical_event_kind(std::string_view kind) noexcept {
    static constexpr std::array<std::string_view, 32> kCritical{
        "kill_switch_engaged",
        "cancel_failed_alert",
        "cash_overdraft_alert",
        "sell_overfill_alert",
        "order_unknown",
        "order_needs_review",
        "late_fill_recovered",
        "reconcile_mismatch_alert",
        "position_protection_failed",
        "position_protection_blocked",
        "corrupt_bot_row_detected",
        "corrupt_custom_etf_row_detected",
        "corrupt_manual_position_row_detected",
        "corrupt_order_row_detected",
        "corrupt_comp_row_detected",
        "corrupt_protection_row_detected",
        "startup_recovery_corrupt_orders",
        "open_mkt_reprice_failed",
        "open_mkt_reprice_partial_alert",
        "ca_expired_alert",
        "broker_unhealthy_alert",
        "compensation_failed",
        "trailing_stop_unfilled_alert",
        "disposition_reserve_failed",
        "rolled_comp_duplicate_order_alert",
        "broker_recovered_alert",
        "ca_expiry_warning",
        "bot_eval_error",
        "bot_eval_recovered",
        "corrupt_row_quarantined",
        "compensation_expired",
        "unknown_order_bound",
    };
    return std::find(kCritical.begin(), kCritical.end(), kind) != kCritical.end();
}

TelegramNotifier::TelegramNotifier(std::shared_ptr<feeds::IHttpClient> http, CredentialsProvider credentials,
                                   NotifierOptions options)
    : http_(std::move(http)), credentials_(std::move(credentials)), opts_(std::move(options)) {
    if (!http_) throw std::invalid_argument("TelegramNotifier: http client is required");
    if (!credentials_) throw std::invalid_argument("TelegramNotifier: credentials provider is required");
    opts_.queue_capacity = std::max<std::size_t>(opts_.queue_capacity, 1);
    worker_ = std::thread([this] { run(); });
}

TelegramNotifier::~TelegramNotifier() { stop(); }

void TelegramNotifier::stop() noexcept {
    cancel_http_.store(true, std::memory_order_release);
    {
        const std::lock_guard<std::mutex> lk(mu_);
        stopping_ = true;
    }
    work_cv_.notify_all();
    sleep_cv_.notify_all();
    idle_cv_.notify_all();
    const std::lock_guard<std::mutex> jl(join_mu_);
    if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
        try {
            worker_.join();
        } catch (const std::exception&) {  // join failure on a joinable non-self thread cannot happen
        }
    }
}

bool TelegramNotifier::running() const {
    const std::lock_guard<std::mutex> lk(mu_);
    return !stopping_;
}

NotifierStats TelegramNotifier::stats() const {
    const std::lock_guard<std::mutex> lk(mu_);
    return stats_;
}

std::size_t TelegramNotifier::pending() const {
    const std::lock_guard<std::mutex> lk(mu_);
    return critical_queue_.size() + queue_.size() + deferred_.size();
}

bool TelegramNotifier::wait_idle(std::chrono::milliseconds timeout) const {
    std::unique_lock<std::mutex> lk(mu_);
    return idle_cv_.wait_for(lk, timeout, [this] {
        return stopped_ || (critical_queue_.empty() && queue_.empty() && deferred_.empty() && !busy_);
    });
}

bool TelegramNotifier::configured_now() const {
    try {
        TelegramCredentials c = credentials_();
        const bool ok = credentials_configured(c);
        core::crypto::secure_zero(c.bot_token);
        return ok;
    } catch (const std::exception&) {
        return false;  // main.py enqueue_telegram_events: no settings -> nothing is queued
    }
}

void TelegramNotifier::log(core::LogLevel level, std::string_view event, const std::vector<core::LogField>& fields) const {
    if (!opts_.logger || event.empty()) return;
    try {
        opts_.logger->log(core::SystemClock().now_utc_ms(), level, event, fields);
    } catch (const std::exception&) {  // a failing log sink never breaks alert delivery
    }
}

bool TelegramNotifier::enqueue_html(std::string html, bool critical) {
    if (html.empty()) return false;
    // Last-line egress sanitizer: never leak raw Sinopac account IDs, CA/key paths, Taiwan IDs, or tokens to Telegram.
    html = core::text::sanitize_sensitive_text(html);
    {
        const std::lock_guard<std::mutex> lk(mu_);
        if (stopping_) {
            ++stats_.dropped_stopped;
            return false;
        }
    }
    if (!configured_now()) {
        const std::lock_guard<std::mutex> lk(mu_);
        ++stats_.dropped_unconfigured;
        return false;
    }
    const std::string sig = signature(html);
    bool full = false;
    bool evicted_normal = false;
    {
        const std::lock_guard<std::mutex> lk(mu_);
        if (stopping_) {
            ++stats_.dropped_stopped;
            return false;
        }
        const Clock::time_point now = Clock::now();
        if (recent_.size() > kDedupePruneAbove) {
            const auto horizon = opts_.dedupe_window * 3;  // main.py: drop signatures older than 15 s
            std::erase_if(recent_, [&](const auto& kv) { return now - kv.second > horizon; });
            if (recent_.size() > kDedupeHardCap) recent_.clear();
        }
        if (const auto it = recent_.find(sig); it != recent_.end() && now - it->second < opts_.dedupe_window) {
            ++stats_.deduped;
            return false;
        }
        const std::size_t total = critical_queue_.size() + queue_.size();
        if (total >= opts_.queue_capacity) {
            if (critical && !queue_.empty()) {
                queue_.pop_front();  // evict oldest normal chatter so P0 alerts are never dropped
                ++stats_.dropped_full;
                evicted_normal = true;
                recent_[sig] = now;
                critical_queue_.push_back(Item{std::move(html), now, 0, true});
                ++stats_.enqueued;
            } else {
                ++stats_.dropped_full;
                full = true;
            }
        } else {
            recent_[sig] = now;  // recorded only after confirmed enqueue (never poisons dedupe on drop)
            if (critical) {
                critical_queue_.push_back(Item{std::move(html), now, 0, true});
            } else {
                queue_.push_back(Item{std::move(html), now, 0, false});
            }
            ++stats_.enqueued;
        }
    }
    if (full) {
        log(critical ? core::LogLevel::Error : core::LogLevel::Warn,
            critical ? "telegram_critical_queue_full" : "telegram_queue_full",
            {core::LogField("capacity", static_cast<std::int64_t>(opts_.queue_capacity))});
        return false;
    }
    if (evicted_normal) {
        log(core::LogLevel::Warn, "telegram_normal_evicted_for_critical",
            {core::LogField("capacity", static_cast<std::int64_t>(opts_.queue_capacity))});
    }
    work_cv_.notify_one();
    return true;
}

std::size_t TelegramNotifier::enqueue_events(const std::vector<engine::EngineEvent>& events, core::BrokerType account,
                                             std::string_view label) {
    std::size_t queued = 0;
    for (const auto& ev : events) {
        if (py::truthy(py::get(ev.payload, "_notified"))) continue;
        auto msg = format_event_telegram_html(ev, account, label);
        if (!msg) {
            log(core::LogLevel::Warn, "telegram_event_unformatted",
                {core::LogField("event_type", ev.type),
                 core::LogField("account", std::string(core::to_string(account)))});
            continue;
        }
        std::string kind = ev.type;
        if (const Json* k = py::get(ev.payload, "event"); k != nullptr && k->is_string() && !k->get_ref<const std::string&>().empty()) {
            kind = k->get<std::string>();
        }
        if (enqueue_html(std::move(*msg), is_critical_event_kind(kind))) ++queued;
    }
    return queued;
}

SendResult TelegramNotifier::send_test(core::BrokerType account, std::string_view label) {
    // M4-Fix-2 P2-35: bounded concurrency - an extra caller is refused at once instead of pinning an HTTP worker
    if (tests_in_flight_.fetch_add(1) >= kMaxConcurrentTests) {
        tests_in_flight_.fetch_sub(1);
        return {false, std::string(kTestBusyMessage), false, 0};
    }
    struct Release {
        std::atomic<int>& n;
        ~Release() { n.fetch_sub(1); }
    } release{tests_in_flight_};
    {
        const std::lock_guard<std::mutex> lk(mu_);
        const Clock::time_point now = Clock::now();
        if (now < paused_until_) {  // a 429 is in force: never hammer the Bot API with a test ping
            const std::int64_t left = ms_between(now, paused_until_);
            return {false, std::string(kRateLimitedPrefix) + std::to_string(std::max<std::int64_t>((left + 999) / 1000, 1)) + " 秒後再試",
                    true, left};
        }
    }
    TelegramCredentials creds;
    try {
        creds = credentials_();
    } catch (const std::exception&) {
        creds = {};
    }
    const core::crypto::WipeOnExit<std::string> wipe(creds.bot_token);
    SendResult r = send_telegram_message_detailed(*http_, creds, format_test_message_html(account, label),
                                                  [this](std::chrono::milliseconds d) { return interruptible_sleep(d); }, 3,
                                                  &cancel_http_);
    if (!r.ok && r.retry_after_ms > 0) {
        {
            const std::lock_guard<std::mutex> lk(mu_);
            paused_until_ = std::max(paused_until_, Clock::now() + std::chrono::milliseconds(r.retry_after_ms));
        }
        work_cv_.notify_all();  // the worker re-evaluates its send gate
    }
    return r;
}

bool TelegramNotifier::interruptible_sleep(std::chrono::milliseconds d) {
    std::unique_lock<std::mutex> lk(mu_);
    return !sleep_cv_.wait_for(lk, d, [this] { return stopping_; });
}

TelegramNotifier::Outcome TelegramNotifier::deliver(const Item& item, SendResult& result, int max_attempts_override,
                                                    const std::atomic<bool>* cancel_flag, int total_timeout_ms_override) {
    TelegramCredentials creds;
    try {
        creds = credentials_();
    } catch (const std::exception&) {
        return Outcome::Unconfigured;
    }
    const core::crypto::WipeOnExit<std::string> wipe(creds.bot_token);
    if (!credentials_configured(creds)) return Outcome::Unconfigured;
    const int attempts = max_attempts_override > 0 ? max_attempts_override : opts_.max_attempts;
    try {
        result = send_telegram_message_detailed(*http_, creds, item.html,
                                                [this](std::chrono::milliseconds d) { return interruptible_sleep(d); },
                                                attempts, cancel_flag, total_timeout_ms_override);
    } catch (const std::exception&) {
        result = SendResult{false, "Telegram 發送異常：internal error", false, 0};
        return Outcome::Failed;
    }
    if (result.ok) return Outcome::Sent;
    return result.retryable ? Outcome::Retry : Outcome::Failed;
}

TelegramNotifier::PromoteSummary TelegramNotifier::promote_due_locked(Clock::time_point now) {
    PromoteSummary ps;
    while (!deferred_.empty() && deferred_.begin()->first <= now) {
        Item item = std::move(deferred_.begin()->second);
        deferred_.erase(deferred_.begin());
        if (now - item.enqueued > opts_.max_retry_age) {  // _requeue_telegram_deferred: outage window over
            ++stats_.expired;
            ++ps.expired;
            if (item.critical) ++ps.expired_critical;
        } else if (critical_queue_.size() + queue_.size() >= opts_.queue_capacity) {
            if (item.critical && !queue_.empty()) {
                queue_.pop_front();
                ++stats_.dropped_full;
                ++ps.evicted_normal;
                critical_queue_.push_back(std::move(item));
            } else {
                ++stats_.dropped_full;
                ++ps.dropped_full;
                if (item.critical) ++ps.dropped_critical;
            }
        } else if (item.critical) {
            critical_queue_.push_back(std::move(item));
        } else {
            queue_.push_back(std::move(item));
        }
    }
    return ps;
}

void TelegramNotifier::log_promote_summary(const PromoteSummary& ps) const {
    if (ps.expired > 0) {
        log(ps.expired_critical > 0 ? core::LogLevel::Error : core::LogLevel::Warn, "telegram_deferred_expired",
            {core::LogField("expired", static_cast<std::int64_t>(ps.expired)),
             core::LogField("expired_critical", static_cast<std::int64_t>(ps.expired_critical))});
    }
    if (ps.dropped_full > 0) {
        log(ps.dropped_critical > 0 ? core::LogLevel::Error : core::LogLevel::Warn, "telegram_deferred_dropped_full",
            {core::LogField("dropped_full", static_cast<std::int64_t>(ps.dropped_full)),
             core::LogField("dropped_critical", static_cast<std::int64_t>(ps.dropped_critical))});
    }
    if (ps.evicted_normal > 0) {
        log(core::LogLevel::Warn, "telegram_normal_evicted_for_critical",
            {core::LogField("evicted", static_cast<std::int64_t>(ps.evicted_normal))});
    }
}

TelegramNotifier::LogRecord TelegramNotifier::settle_locked(Item item, Outcome outcome, const SendResult& result,
                                                            Clock::time_point now) {
    switch (outcome) {
        case Outcome::Sent:
            ++stats_.sent;
            return {};
        case Outcome::Unconfigured:
            ++stats_.dropped_unconfigured;
            return {};
        case Outcome::Failed:
            ++stats_.failed;
            stats_.last_error = result.message;
            return {item.critical ? core::LogLevel::Error : core::LogLevel::Warn, "telegram_send_failed", {core::LogField("error", result.message)}};
        case Outcome::Retry:
            stats_.last_error = result.message;
            break;
    }
    if (stopping_) {
        ++stats_.dropped_stopped;
        return {};
    }
    const std::int64_t age_ms = ms_between(item.enqueued, now);
    if (now - item.enqueued >= opts_.max_retry_age) {
        ++stats_.expired;
        return {core::LogLevel::Warn, "telegram_alert_expired",
                {core::LogField("age_ms", age_ms), core::LogField("error", result.message)}};
    }
    const int next_round = item.round + 1;
    const int exp = std::min(std::max(next_round - 1, 0), 4);
    const std::chrono::milliseconds backoff = std::min(opts_.requeue_base * (std::int64_t{1} << exp), opts_.requeue_cap);
    const std::chrono::milliseconds delay = std::max(std::chrono::milliseconds(result.retry_after_ms), backoff);
    if (deferred_.size() >= opts_.deferred_capacity) {
        bool evicted = false;
        if (item.critical) {
            for (auto it = deferred_.begin(); it != deferred_.end(); ++it) {
                if (!it->second.critical) {
                    deferred_.erase(it);
                    ++stats_.dropped_full;
                    evicted = true;
                    break;
                }
            }
        }
        if (!evicted) {
            ++stats_.dropped_full;
            return {item.critical ? core::LogLevel::Error : core::LogLevel::Warn, "telegram_retry_queue_full",
                    {core::LogField("error", result.message)}};
        }
    }
    item.round = next_round;
    deferred_.emplace(now + delay, std::move(item));
    ++stats_.requeued;
    return {core::LogLevel::Info, "telegram_requeued",
            {core::LogField("round", next_round), core::LogField("delay_ms", static_cast<std::int64_t>(delay.count())),
             core::LogField("age_ms", age_ms), core::LogField("error", result.message)}};
}

void TelegramNotifier::run() {
    std::unique_lock<std::mutex> lk(mu_);
    while (!stopping_) {
        const Clock::time_point now = Clock::now();
        const PromoteSummary ps = promote_due_locked(now);
        if (ps.expired > 0 || ps.dropped_full > 0 || ps.evicted_normal > 0) {
            lk.unlock();
            log_promote_summary(ps);
            lk.lock();
            if (stopping_) break;
        }
        const bool has_ready = !critical_queue_.empty() || !queue_.empty();
        const Clock::time_point gate = std::max(next_send_at_, paused_until_);  // rate limit + global 429 pause
        if (!has_ready || now < gate) {
            idle_cv_.notify_all();
            Clock::time_point wake = Clock::time_point::max();
            if (has_ready) wake = gate;
            if (!deferred_.empty()) wake = std::min(wake, deferred_.begin()->first);
            if (wake == Clock::time_point::max()) {
                work_cv_.wait(lk);
            } else {
                work_cv_.wait_until(lk, wake);
            }
            continue;
        }
        Item item = !critical_queue_.empty() ? std::move(critical_queue_.front()) : std::move(queue_.front());
        if (!critical_queue_.empty()) critical_queue_.pop_front();
        else queue_.pop_front();
        busy_ = true;
        lk.unlock();
        SendResult result;
        const std::atomic<bool>* cancel = item.critical ? nullptr : &cancel_http_;
        const Outcome outcome = deliver(item, result, 0, cancel, 0);
        lk.lock();
        busy_ = false;
        const Clock::time_point done = Clock::now();
        next_send_at_ = done + opts_.min_send_interval;
        if (!result.ok && result.retry_after_ms > 0) {  // HTTP 429: the Bot API throttles the whole bot, not one text
            paused_until_ = std::max(paused_until_, done + std::chrono::milliseconds(result.retry_after_ms));
        }
        const LogRecord rec = settle_locked(std::move(item), outcome, result, done);
        idle_cv_.notify_all();
        if (!rec.event.empty()) {
            lk.unlock();
            log(rec.level, rec.event, rec.fields);
            lk.lock();
        }
    }
    // Bounded graceful shutdown drain for P0 critical alerts only (normal chatter is discarded immediately).
    if (!critical_queue_.empty() && opts_.shutdown_critical_drain.count() > 0) {
        const Clock::time_point deadline = Clock::now() + opts_.shutdown_critical_drain;
        while (!critical_queue_.empty()) {
            const Clock::time_point now = Clock::now();
            if (now >= deadline || now < paused_until_) break;
            const int rem_ms = static_cast<int>(std::clamp<std::int64_t>(ms_between(now, deadline), 100, 2'000));
            Item item = std::move(critical_queue_.front());
            critical_queue_.pop_front();
            busy_ = true;
            lk.unlock();
            SendResult result;
            const Outcome outcome = deliver(item, result, 1, nullptr, rem_ms);
            lk.lock();
            busy_ = false;
            if (outcome == Outcome::Sent) {
                ++stats_.sent;
            } else if (outcome == Outcome::Unconfigured) {
                ++stats_.dropped_unconfigured;
            } else {
                stats_.last_error = result.message;
                ++stats_.dropped_stopped;
                lk.unlock();
                log(core::LogLevel::Error, "telegram_critical_drain_failed",
                    {core::LogField("error", result.message)});
                lk.lock();
            }
        }
    }
    std::uint64_t dropped_critical = critical_queue_.size();
    std::uint64_t dropped_normal = queue_.size();
    for (const auto& [tp, it] : deferred_) {
        if (it.critical) ++dropped_critical;
        else ++dropped_normal;
    }
    stats_.dropped_stopped += dropped_critical + dropped_normal;
    critical_queue_.clear();
    queue_.clear();
    deferred_.clear();
    stopped_ = true;
    idle_cv_.notify_all();
    lk.unlock();
    if (dropped_critical > 0) {
        log(core::LogLevel::Error, "telegram_critical_alerts_dropped_on_stop",
            {core::LogField("dropped_critical", static_cast<std::int64_t>(dropped_critical)),
             core::LogField("dropped_normal", static_cast<std::int64_t>(dropped_normal))});
    } else if (dropped_normal > 0) {
        log(core::LogLevel::Warn, "telegram_alerts_dropped_on_stop",
            {core::LogField("dropped_normal", static_cast<std::int64_t>(dropped_normal))});
    }
}

}  // namespace gt::notify
