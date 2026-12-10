// GridTrader route C - Shioaji quote quota (see shioaji_quota.hpp).
#include "broker/shioaji_quota.hpp"

#include "market/session_tw.hpp"
#include "market/session_us.hpp"

namespace gt::broker {

ShioajiQuota::ShioajiQuota(core::Market market, const core::IClock& clock, const market::TwseCalendarRegistry& calendar)
    : market_(market), clock_(clock), calendar_(calendar) {}

void ShioajiQuota::record_snapshot_call(std::int64_t symbols) {
    const std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.snapshot_requests;
    stats_.snapshot_symbols_requested += symbols;
}

void ShioajiQuota::record_free_quote_request() {
    const std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.free_quote_requests;
}

void ShioajiQuota::record_browse_hit() {
    const std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.browse_cache_hits;
}

void ShioajiQuota::record_quiet_hold_hit() {
    const std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.quiet_hold_hits;
}

QuotaStats ShioajiQuota::stats() const {
    QuotaStats s;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        s = stats_;
    }
    s.quote_quiet_mode = !quiet_key().empty();
    return s;
}

std::string ShioajiQuota::quiet_key_at(std::int64_t utc_ms) const {
    return market::quote_quiet_period_key(market_, utc_ms, *calendar_.snapshot());
}

std::string ShioajiQuota::quiet_key() const { return quiet_key_at(clock_.now_utc_ms()); }

bool ShioajiQuota::quiet_hold_valid(const feeds::Quote& q, std::int64_t cache_age_ms) const {
    const std::int64_t now = clock_.now_utc_ms();
    const std::string key = quiet_key_at(now);
    if (key.empty() || q.is_override || !q.price.is_positive()) return false;
    if (quiet_key_at(now - cache_age_ms) != key) return false;  // fetched inside THIS frozen window
    const auto cal = calendar_.snapshot();
    const auto sess = market::market_session(market_, now, *cal);
    const std::string quote_date = market_ == core::Market::TW ? market::effective_market_tw_date(q.ts_utc_ms, *cal)
                                                               : market::effective_market_et_date(q.ts_utc_ms);
    return quote_date >= sess.effective_et_date_str;
}

std::mutex& ShioajiQuota::single_flight(const std::string& symbol) {
    const std::lock_guard<std::mutex> lock(mutex_);
    auto& slot = flights_[symbol];
    if (!slot) slot = std::make_unique<std::mutex>();
    return *slot;
}

std::map<std::string, feeds::Quote> ShioajiQuota::fetch_mis_batch(feeds::TwseMisClient& mis, feeds::MarketDataProvider& md,
                                                                  const std::vector<std::string>& symbols,
                                                                  const std::function<bool(const std::string&)>& is_otc) {
    std::map<std::string, feeds::Quote> out;
    if (market_ != core::Market::TW) return out;
    const std::int64_t mono = clock_.now_mono_ms();
    std::vector<feeds::MisRequestItem> missing;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        for (const std::string& s : symbols) {
            const auto it = mis_cache_.find(s);
            if (it != mis_cache_.end() && mono - it->second.first < 10'000) out[s] = it->second.second;
            else missing.push_back({s, is_otc(s)});
        }
        if (missing.empty() || mono < mis_fail_until_mono_) return out;
        ++stats_.free_quote_requests;
    }
    const auto got = mis.fetch(missing);
    const std::lock_guard<std::mutex> lock(mutex_);
    if (got.empty()) {
        mis_fail_until_mono_ = mono + 60'000;
        return out;
    }
    for (const auto& item : missing) {
        const auto it = got.find(item.code);
        if (it == got.end() || !it->second.quote.price.is_positive()) continue;
        feeds::Quote q = it->second.quote;
        const feeds::Quote base = md.cached_raw_quote_no_override(item.code);
        if (base.source == feeds::QuoteSource::Yahoo && base.high_52w.is_positive()) {
            const core::Px hi = core::max_of(base.high_52w, q.price);
            const core::Px lo = base.low_52w.is_positive() ? core::min_of(base.low_52w, q.price) : q.price;
            q.high_52w = feeds::r2(hi);
            q.low_52w = feeds::r2(lo);
            q.drawdown_pct = feeds::pct_change(q.price, hi);
            q.high_52w_is_live = base.high_52w_is_live;
        }
        mis_cache_[item.code] = {mono, q};
        out[item.code] = q;
    }
    return out;
}

}  // namespace gt::broker
