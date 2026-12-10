// GridTrader route C - Phase 2 background screener cache service (see screener_service.hpp).
#include "api/screener_service.hpp"

#include "core/civil_time.hpp"
#include "engine/engine_types.hpp"
#include "market/feeds/screener_catalog.hpp"
#include "market/feeds/screener_fetcher.hpp"

#include <algorithm>
#include <chrono>

namespace gt::api {
namespace {

constexpr std::int64_t kAutoRefreshIntervalMs = 12LL * 3600 * 1000;  // 12 hours
constexpr std::int64_t kManualCooldownMs = 180'000;                  // 3 min base cooldown per market
constexpr std::int64_t kGlobalManualMinGapMs = 60'000;               // 60s minimum gap across both markets
constexpr std::int64_t kManualHourWindowMs = 3600'000;               // 1 hour rolling window
constexpr std::size_t kMaxManualRefreshesPerHour = 6;                // protects Yahoo IP quota shared with quotes
constexpr std::int64_t kStartupDelayMs = 4'000;                      // let broker logins & recovery settle first

}  // namespace

ScreenerService::ScreenerService(std::filesystem::path db_path, std::shared_ptr<feeds::IHttpClient> http,
                                 const core::IClock& clock, bool offline)
    : store_(std::move(db_path)), http_(std::move(http)), clock_(clock), offline_(offline) {
    const std::string now = core::format_iso_utc(clock_.now_utc_ms());
    store_.seed_if_missing(core::Market::US, feeds::builtin_us_screener_seed(), now);
    store_.seed_if_missing(core::Market::TW, feeds::builtin_tw_screener_seed(), now);
}

ScreenerService::~ScreenerService() {
    try {
        stop();
    } catch (...) {
    }
}

void ScreenerService::start() {
    if (offline_ || !http_) return;
    const std::lock_guard<std::mutex> lock(mu_);
    if (started_ || stop_.load(std::memory_order_acquire)) return;
    started_ = true;
    worker_ = std::thread([this] { worker_loop(); });
}

void ScreenerService::stop() {
    std::thread to_join;
    {
        const std::lock_guard<std::mutex> lock(mu_);
        stop_.store(true, std::memory_order_release);
        if (worker_.joinable()) to_join = std::move(worker_);
    }
    cv_.notify_all();
    if (to_join.joinable()) to_join.join();
    try {
        store_.checkpoint();
    } catch (...) {
    }
}

ScreenerMetaView ScreenerService::meta(core::Market m) {
    bool queued = false;
    {
        const std::lock_guard<std::mutex> lock(mu_);
        queued = m == core::Market::TW ? req_tw_ : req_us_;
    }
    const auto raw = store_.get_meta(m);
    ScreenerMetaView v;
    v.last_refresh = raw.last_refresh;
    v.last_error = raw.last_error;
    v.count = raw.count;
    v.refreshing = (m == core::Market::TW ? refreshing_tw_ : refreshing_us_).load(std::memory_order_acquire) || queued;
    return v;
}

bool ScreenerService::is_stale(core::Market m) {
    const auto raw = store_.get_meta(m);
    if (raw.last_refresh.empty()) return true;
    const auto ts = core::parse_iso8601_utc_ms(raw.last_refresh, core::NaiveTz::Utc);
    if (!ts) return true;
    return (clock_.now_utc_ms() - *ts) >= kAutoRefreshIntervalMs;
}

RefreshTriggerResult ScreenerService::trigger_refresh(core::Market m) {
    RefreshTriggerResult r;
    if (offline_ || !http_) {
        r.started = false;
        r.message = "目前為離線模式，僅顯示內建精選股票清單";
        r.meta = meta(m);
        return r;
    }
    const bool tw = m == core::Market::TW;
    if ((tw ? refreshing_tw_ : refreshing_us_).load(std::memory_order_acquire)) {
        r.started = false;
        r.message = "背景正在更新市場財報與清單資料中，請稍候";
        r.meta = meta(m);
        return r;
    }
    const std::int64_t mono = clock_.now_mono_ms();
    std::string reject_msg;
    {
        const std::lock_guard<std::mutex> lock(mu_);
        if (stop_.load(std::memory_order_acquire)) {
            reject_msg = "服務正在關閉中";
        } else if (tw ? req_tw_ : req_us_) {
            reject_msg = "已排隊等待更新市場財報與清單資料，請稍候";
        } else {
            // P2-5: always enforce per-market cooldown (with exponential failure backoff) + global cross-market cap.
            std::int64_t& last_mono = tw ? last_manual_tw_mono_ : last_manual_us_mono_;
            const int streak = std::min(tw ? fail_streak_tw_ : fail_streak_us_, 3);
            const std::int64_t market_cooldown = kManualCooldownMs * (std::int64_t{1} << streak);
            if (last_mono > 0 && (mono - last_mono) < market_cooldown) {
                const std::int64_t wait_min =
                    std::max<std::int64_t>(1, (market_cooldown - (mono - last_mono) + 59'999) / 60'000);
                reject_msg = "剛剛已嘗試更新財報資料，請於 " + std::to_string(wait_min) + " 分鐘後再手動刷新";
            } else if (last_manual_any_mono_ > 0 && (mono - last_manual_any_mono_) < kGlobalManualMinGapMs) {
                reject_msg = "跨市場手動刷新頻率過高，請於 1 分鐘後再試（保護即時報價額度）";
            } else {
                manual_history_mono_.erase(
                    std::remove_if(manual_history_mono_.begin(), manual_history_mono_.end(),
                                   [mono](std::int64_t t) { return (mono - t) >= kManualHourWindowMs; }),
                    manual_history_mono_.end());
                if (manual_history_mono_.size() >= kMaxManualRefreshesPerHour) {
                    reject_msg = "過去 1 小時內手動更新次數已達上限，請稍後再試或等待每日自動更新";
                } else {
                    last_mono = mono;
                    last_manual_any_mono_ = mono;
                    manual_history_mono_.push_back(mono);
                    if (tw) req_tw_ = true;
                    else req_us_ = true;
                    if (!started_ && !stop_.load(std::memory_order_acquire)) {
                        started_ = true;
                        worker_ = std::thread([this] { worker_loop(); });
                    }
                }
            }
        }
    }
    if (!reject_msg.empty()) {
        r.started = false;
        r.message = std::move(reject_msg);
        r.meta = meta(m);
        return r;
    }
    cv_.notify_all();
    r.started = true;
    r.message = tw ? "已啟動背景更新台股全市場（TWSE + TPEx）清單與財報數據"
                   : "已啟動背景更新美股清單與估值／財報數據";
    r.meta = meta(m);
    r.meta.refreshing = true;
    return r;
}

bool ScreenerService::refresh_sync(core::Market m) {
    if (!http_) return false;
    const bool tw = m == core::Market::TW;
    std::atomic<bool>& flag = tw ? refreshing_tw_ : refreshing_us_;
    bool expected = false;
    if (!flag.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return false;

    bool ok = false;
    const std::string now = core::format_iso_utc(clock_.now_utc_ms());
    try {
        feeds::ScreenerFetchResult res;
        if (tw) {
            res = feeds::fetch_tw_screener_universe(*http_, now, &stop_);
        } else {
            res = feeds::fetch_us_screener_universe(*http_, feeds::builtin_us_screener_seed(), now, &stop_);
        }
        if (!stop_.load(std::memory_order_acquire) && res.ok && !res.rows.empty()) {
            store_.upsert_batch(m, res.rows, now, res.refreshed_mask);
            store_.set_meta(m, now, "", now);
            ok = true;
            {
                const std::lock_guard<std::mutex> lock(mu_);
                (tw ? fail_streak_tw_ : fail_streak_us_) = 0;
            }
            engine::log_event(core::LogLevel::Info, "screener_refreshed",
                              {{"market", tw ? "TW" : "US"}, {"rows", std::to_string(res.rows.size())}});
        } else if (!stop_.load(std::memory_order_acquire)) {
            {
                const std::lock_guard<std::mutex> lock(mu_);
                int& streak = tw ? fail_streak_tw_ : fail_streak_us_;
                if (streak < 10) ++streak;
            }
            store_.set_meta(m, "", res.error.empty() ? "更新未取得有效資料" : res.error, now);
            engine::log_event(core::LogLevel::Warn, "screener_refresh_empty",
                              {{"market", tw ? "TW" : "US"}, {"error", res.error}});
        }
    } catch (const std::exception& e) {
        if (!stop_.load(std::memory_order_acquire)) {
            {
                const std::lock_guard<std::mutex> lock(mu_);
                int& streak = tw ? fail_streak_tw_ : fail_streak_us_;
                if (streak < 10) ++streak;
            }
            store_.set_meta(m, "", std::string("更新異常：") + e.what(), now);
            engine::log_event(core::LogLevel::Warn, "screener_refresh_failed",
                              {{"market", tw ? "TW" : "US"}, {"error", std::string(e.what())}});
        }
    }
    flag.store(false, std::memory_order_release);
    return ok;
}

void ScreenerService::worker_loop() {
    {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait_for(lock, std::chrono::milliseconds(kStartupDelayMs),
                     [this] { return stop_.load(std::memory_order_acquire) || req_tw_ || req_us_; });
    }
    while (!stop_.load(std::memory_order_acquire)) {
        bool do_tw = false;
        bool do_us = false;
        {
            const std::lock_guard<std::mutex> lock(mu_);
            do_tw = req_tw_;
            do_us = req_us_;
            req_tw_ = false;
            req_us_ = false;
        }
        if (!do_tw && is_stale(core::Market::TW)) do_tw = true;
        if (!do_us && is_stale(core::Market::US)) do_us = true;

        if (do_tw && !stop_.load(std::memory_order_acquire)) (void)refresh_sync(core::Market::TW);
        if (do_us && !stop_.load(std::memory_order_acquire)) (void)refresh_sync(core::Market::US);

        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait_for(lock, std::chrono::hours(6),
                     [this] { return stop_.load(std::memory_order_acquire) || req_tw_ || req_us_; });
    }
}

}  // namespace gt::api
