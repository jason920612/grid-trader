// GridTrader route C - Yahoo Finance chart API (backend/brokers/paper.py MarketDataProvider._fetch_yahoo_quote /
// _fetch_yahoo_full_history / get_usd_twd_rate / _parse_yahoo_bars / _parse_yahoo_splits).
//
//   hosts       query1 / query2.finance.yahoo.com; the host that last succeeded is tried first (never demoted on
//               failure).
//   TW tickers  ".TW" / ".TWO" candidates: an explicit suffix is kept; a remembered winning suffix is used alone;
//               known OTC symbols try ".TWO" first, everything else ".TW" first.  The winner is remembered.
//   quote       /v8/finance/chart/<t>?range=2y&interval=1d&includePrePost=<TW false | US true>&events=split;
//               bars = last 450 (dedupe by date, ascending); 52W high/low STRICTLY from bars dated >= today - 366
//               days in the market zone (bar high/low + the live price; fallback: last 252 bars); change vs the
//               previous 1y close; pre / post market extended price; split events.
//   history     /v8/finance/chart/<t>?period1=0&period2=<now+1d>&interval=1d&includePrePost=false&events=split:
//               the full split-adjusted daily history; a series whose median gap (last 60) exceeds 5 days is not
//               daily and is rejected.
//   cooldowns   not found / empty: 120 s per symbol; outage (429 / 5xx / timeout / transport): 30 s per symbol and
//               4 consecutive outages open the global circuit breaker for 30 s.  FX TWD=X: 600 s cache (valid
//               25..40), 180 s retry back-off, default 32.5.
// Prices: OHLC = Python round(float(x), 2) exactly (py_round_px); the live price keeps full precision (exact_px)
// until the final 2-decimal rounding, like Python.
#pragma once

#include "core/clock.hpp"
#include "core/enums.hpp"
#include "market/feeds/feed_json_parse.hpp"
#include "market/feeds/feed_types.hpp"
#include "market/feeds/http_client.hpp"

#include <atomic>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gt::feeds {

struct YahooQuoteResult {
    Quote quote;
    std::vector<KBar> bars;          // last 450 daily bars, ascending
    std::vector<SplitEvent> splits;  // from this response
    std::string sync_date;           // max(rmt market date, last bar date, check date)
};

struct YahooHistory {
    std::vector<KBar> bars;
    std::vector<SplitEvent> splits;
};

// Market-local calendar date (Taipei for TW, New York for US) of a UTC epoch.
std::string market_date_of(core::Market market, std::int64_t utc_ms);
bool is_known_tw_otc(std::string_view code);

class YahooClient {
public:
    YahooClient(IHttpClient& http, core::Market market, const core::IClock& clock, bool enabled = true);

    [[nodiscard]] std::vector<std::pair<std::string, std::string>> ticker_candidates(const std::string& sym) const;
    std::optional<YahooQuoteResult> fetch_quote(const std::string& sym, const std::string& check_date,
                                                const std::string& effective_today, bool ignore_breaker = false,
                                                const std::atomic<bool>* cancel_flag = nullptr);
    std::optional<YahooHistory> fetch_full_history(const std::string& sym);
    core::Px usd_twd_rate();                        // network (cached 600 s)
    [[nodiscard]] core::Px cached_usd_twd_rate() const;

    [[nodiscard]] bool is_symbol_not_found(const std::string& sym) const;
    [[nodiscard]] bool in_cooldown(const std::string& sym) const;
    [[nodiscard]] bool breaker_open() const;
    [[nodiscard]] std::optional<std::string> remembered_tw_suffix(const std::string& sym) const;
    [[nodiscard]] bool enabled() const noexcept { return enabled_; }
    [[nodiscard]] core::Market market() const noexcept { return market_; }
    // M5-Fix P1-E: a fetched quote whose print (regularMarketTime) is older than `ms` (> 0) by the injected clock is
    // marked is_stale - never tradable / trigger-grade for a live account.  0 (default) = off: PAPER market data keeps
    // the Python semantics (a fresh Yahoo answer is never stale, REST parity).  BrokerFactory turns it on for the live
    // US market data, i.e. the Shioaji US / IBKR adapters' fallback when quote.snapshots fails.
    void set_print_stale_after_ms(std::int64_t ms) noexcept { print_stale_after_ms_.store(ms, std::memory_order_relaxed); }
    [[nodiscard]] std::int64_t print_stale_after_ms() const noexcept { return print_stale_after_ms_.load(std::memory_order_relaxed); }

    // Pure parsers (exposed for offline tests).
    static std::vector<KBar> parse_bars(const FeedJson& result, core::Market market);
    static std::vector<SplitEvent> parse_splits(const FeedJson& result, core::Market market);
    // Builds the quote from parsed bars + chart meta (A3 of the port spec).
    static Quote build_quote(const std::string& sym, const std::vector<KBar>& clean, const FeedJson& meta,
                             core::Market market, std::int64_t now_utc_ms, std::string split_through);
    // M5-Fix P1-E: q.is_stale = true when stale_after_ms > 0, q.ts_utc_ms > 0 and now - ts > stale_after_ms.
    static void mark_stale_print(Quote& q, std::int64_t now_utc_ms, std::int64_t stale_after_ms) noexcept;

private:
    std::string chart_url(std::size_t host_idx, const std::string& ticker, const std::string& query) const;
    void note_success_host(std::size_t idx);
    [[nodiscard]] std::size_t preferred() const;

    IHttpClient& http_;
    core::Market market_;
    const core::IClock& clock_;
    bool enabled_;
    mutable std::mutex mutex_;
    std::size_t preferred_idx_{0};
    std::map<std::string, std::string> tw_suffix_;
    std::map<std::string, std::int64_t> fail_until_mono_;
    std::set<std::string> not_found_;
    int fail_streak_{0};
    std::int64_t circuit_open_until_mono_{0};
    std::int64_t fx_last_ok_ms_{0};
    std::int64_t fx_next_retry_ms_{0};
    core::Px fx_rate_ = core::Px::from_raw(325'000);  // 32.5
    std::atomic<std::int64_t> print_stale_after_ms_{0};  // M5-Fix P1-E (0 = off)
};

}  // namespace gt::feeds
