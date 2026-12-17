// GridTrader route C - Yahoo Finance chart client (see yahoo_client.hpp).
#include "market/feeds/yahoo_client.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"

#include <algorithm>
#include <array>

namespace gt::feeds {
namespace {

constexpr std::array<std::string_view, 2> kHosts{"query1.finance.yahoo.com", "query2.finance.yahoo.com"};
constexpr std::int64_t kNotFoundCooldownMs = 120'000;
constexpr std::int64_t kOutageCooldownMs = 30'000;
constexpr std::int64_t kBreakerMs = 30'000;
constexpr int kBreakerStreak = 4;

bool truthy_number(const FeedJson& v) {
    const auto t = number_text(v);
    if (!t) return false;
    const auto px = exact_px(*t);
    return px && !px->is_zero();
}

std::optional<std::int64_t> int_of(const FeedJson& v) {
    if (v.is_number_unsigned() && v.get<std::uint64_t>() > static_cast<std::uint64_t>(INT64_MAX)) return std::nullopt;
    if (v.is_number_integer()) return v.get<std::int64_t>();
    if (const auto t = number_text(v)) return py_int_of_float(*t);
    return std::nullopt;
}

// Bound by the civil-date domain before multiplication and timezone conversion.
std::optional<std::int64_t> epoch_ms(const FeedJson& v) {
    const auto seconds = int_of(v);
    if (!seconds || *seconds <= 0 || *seconds >= 253'402'214'400LL) return std::nullopt;
    return *seconds * 1'000;
}

const FeedJson* find(const FeedJson& obj, const char* key) {
    if (!obj.is_object()) return nullptr;
    const auto it = obj.find(key);
    return it == obj.end() ? nullptr : &*it;
}

std::optional<core::Px> arr_px(const FeedJson* arr, std::size_t i) {
    if (arr == nullptr || !arr->is_array() || i >= arr->size()) return std::nullopt;
    const auto t = number_text((*arr)[i]);
    if (!t || !py_float_is_finite(*t)) return std::nullopt;
    const auto raw = exact_px(*t);
    if (!raw || !raw->is_positive()) return std::nullopt;
    return py_round_px(*t, 2);
}

// chart.result[0] (nullptr when absent / empty).
const FeedJson* chart_result(const FeedJson& doc) {
    const FeedJson* chart = find(doc, "chart");
    const FeedJson* res = chart != nullptr ? find(*chart, "result") : nullptr;
    if (res == nullptr || !res->is_array() || res->empty()) return nullptr;
    const FeedJson& r0 = (*res)[0];
    return (r0.is_object() && !r0.empty()) ? &r0 : nullptr;
}

std::string add_days_iso(const std::string& iso, std::int64_t days) {
    const auto d = core::parse_iso_date(iso);
    return d ? core::to_iso(core::add_days(*d, days)) : iso;
}

}  // namespace

std::string market_date_of(core::Market market, std::int64_t utc_ms) {
    switch (market) {
        case core::Market::TW: return core::to_iso(core::to_taipei(utc_ms).local.date);
        case core::Market::US: return core::to_iso(core::to_new_york(utc_ms).local.date);
    }
    return {};
}

bool is_known_tw_otc(std::string_view code) {
    static constexpr std::array<std::string_view, 15> kOtc{"00679B", "00687B", "00720B", "00751B", "00937B",
                                                           "00772B", "00740B", "6488",   "8069",   "5274",
                                                           "3293",   "6147",   "5347",   "3105",   "3529"};
    return std::find(kOtc.begin(), kOtc.end(), code) != kOtc.end();
}

YahooClient::YahooClient(IHttpClient& http, core::Market market, const core::IClock& clock, bool enabled)
    : http_(http), market_(market), clock_(clock), enabled_(enabled) {}

std::size_t YahooClient::preferred() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return preferred_idx_;
}

void YahooClient::note_success_host(std::size_t idx) {
    const std::lock_guard<std::mutex> lock(mutex_);
    preferred_idx_ = idx;
}

std::string YahooClient::chart_url(std::size_t host_idx, const std::string& ticker, const std::string& query) const {
    return "https://" + std::string(kHosts[host_idx]) + "/v8/finance/chart/" + url_quote(ticker, ".-") + "?" + query;
}

std::vector<std::pair<std::string, std::string>> YahooClient::ticker_candidates(const std::string& sym) const {
    if (market_ == core::Market::US) return {{sym, ""}};
    const auto ends = [&](std::string_view suf) {
        return sym.size() > suf.size() && sym.compare(sym.size() - suf.size(), suf.size(), suf) == 0;
    };
    if (ends(".TWO")) return {{sym, ".TWO"}};
    if (ends(".TW")) return {{sym, ".TW"}};
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = tw_suffix_.find(sym); it != tw_suffix_.end()) return {{sym + it->second, it->second}};
    }
    if (is_known_tw_otc(sym)) return {{sym + ".TWO", ".TWO"}, {sym + ".TW", ".TW"}};
    return {{sym + ".TW", ".TW"}, {sym + ".TWO", ".TWO"}};
}

std::vector<KBar> YahooClient::parse_bars(const FeedJson& result, core::Market market) {
    std::vector<KBar> out;
    const FeedJson* ts = find(result, "timestamp");
    const FeedJson* ind = find(result, "indicators");
    const FeedJson* quotes = ind != nullptr ? find(*ind, "quote") : nullptr;
    if (ts == nullptr || !ts->is_array() || quotes == nullptr || !quotes->is_array() || quotes->empty()) return out;
    const FeedJson& q = (*quotes)[0];
    const FeedJson* o = find(q, "open");
    const FeedJson* h = find(q, "high");
    const FeedJson* l = find(q, "low");
    const FeedJson* c = find(q, "close");
    const FeedJson* v = find(q, "volume");
    for (std::size_t i = 0; i < ts->size(); ++i) {
        const auto t = epoch_ms((*ts)[i]);
        const auto ro = arr_px(o, i), rh = arr_px(h, i), rl = arr_px(l, i), rc = arr_px(c, i);
        if (!t || !ro || !rh || !rl || !rc) continue;
        std::int64_t vol = 0;
        if (v != nullptr && v->is_array() && i < v->size()) vol = int_of((*v)[i]).value_or(0);
        KBar k;
        k.time = market_date_of(market, *t);
        k.open = *ro;
        k.high = core::max_of(core::max_of(*rh, *ro), *rc);
        k.low = core::min_of(core::min_of(*rl, *ro), *rc);
        k.close = *rc;
        k.volume = std::max<std::int64_t>(vol, 0);
        out.push_back(std::move(k));
    }
    return out;
}

std::vector<SplitEvent> YahooClient::parse_splits(const FeedJson& result, core::Market market) {
    std::vector<std::pair<std::string, SplitEvent>> tmp;
    const FeedJson* ev = find(result, "events");
    const FeedJson* sp = ev != nullptr ? find(*ev, "splits") : nullptr;
    if (sp == nullptr || !sp->is_object()) return {};
    for (const auto& [k, row] : sp->items()) {
        if (!row.is_object()) continue;
        const FeedJson* d = find(row, "date");
        const FeedJson* n = find(row, "numerator");
        const FeedJson* de = find(row, "denominator");
        const auto ts = d != nullptr ? epoch_ms(*d) : std::nullopt;
        const auto nt = n != nullptr ? number_text(*n) : std::nullopt;
        const auto dt = de != nullptr ? number_text(*de) : std::nullopt;
        if (!ts || *ts <= 0 || !nt || !dt) continue;
        const auto num = exact_ratio(*nt), den = exact_ratio(*dt);
        if (!num || !den || !num->is_positive() || !den->is_positive()) continue;
        const auto ratio = core::mul_div(num->raw(), core::Ratio::kScale, den->raw(), core::Round::HalfEven);
        if (!ratio) continue;
        const std::int64_t delta = *ratio - core::Ratio::kScale;
        if ((delta < 0 ? -delta : delta) <= 100) continue;  // |ratio - 1| <= 1e-6
        SplitEvent s{market_date_of(market, *ts), core::Ratio::from_raw(*ratio)};
        tmp.emplace_back(s.date, s);
    }
    std::stable_sort(tmp.begin(), tmp.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<SplitEvent> out;
    for (auto& [d, s] : tmp) out.push_back(std::move(s));
    return out;
}

Quote YahooClient::build_quote(const std::string& sym, const std::vector<KBar>& clean, const FeedJson& meta,
                               core::Market market, std::int64_t now_utc_ms, std::string split_through) {
    const std::string cutoff = add_days_iso(market_date_of(market, now_utc_ms), -366);
    std::vector<KBar> y1;
    for (const KBar& b : clean) {
        if (b.time >= cutoff) y1.push_back(b);
    }
    if (y1.empty()) y1.assign(clean.size() > 252 ? clean.end() - 252 : clean.begin(), clean.end());
    core::Px price = y1.back().close;
    core::Px price_r2 = price;
    if (const FeedJson* rmp = find(meta, "regularMarketPrice"); rmp != nullptr && truthy_number(*rmp)) {
        const auto t = number_text(*rmp);
        price = exact_px(*t).value_or(price);
        price_r2 = py_round_px(*t, 2).value_or(r2(price));
    }
    const core::Px prev = y1.size() >= 2 ? y1[y1.size() - 2].close : price;
    core::Px hi = price, lo = price;
    for (const KBar& b : y1) {
        hi = core::max_of(hi, b.high);
        lo = core::min_of(lo, b.low);
    }
    Quote q;
    q.symbol = sym;
    q.price = price_r2;
    q.prev_close = r2(prev);
    q.change_pct = pct_change(price, prev);
    q.high_52w = r2(hi);
    q.low_52w = r2(lo);
    q.drawdown_pct = pct_change(price, hi);
    q.source = QuoteSource::Yahoo;
    q.origin = QuoteOrigin::Snapshot;  // M4-Fix-2 P1-14: a polled quote (flags set explicitly below)
    for (const auto& [key, session] :
         {std::pair<const char*, ExtendedSession>{"preMarketPrice", ExtendedSession::Pre},
          std::pair<const char*, ExtendedSession>{"postMarketPrice", ExtendedSession::Post}}) {
        const FeedJson* e = find(meta, key);
        if (e == nullptr || !truthy_number(*e)) continue;
        const auto ext = py_round_px(*number_text(*e), 2);
        if (!ext || !ext->is_positive()) continue;
        q.extended_price = *ext;
        q.extended_change_pct = price.is_positive() ? pct_change(*ext, price) : core::Ratio{};
        q.extended_session = session;
        q.extended_hours_supported = true;
        break;
    }
    const FeedJson* rmt = find(meta, "regularMarketTime");
    const auto stamp = rmt != nullptr ? epoch_ms(*rmt) : std::nullopt;
    q.ts_utc_ms = stamp && *stamp <= now_utc_ms ? *stamp : 0;
    q.is_stale = q.ts_utc_ms == 0 || (market == core::Market::TW && now_utc_ms - q.ts_utc_ms > 900'000);
    q.rth_session_ready = !q.is_stale;
    q.split_adjusted_through_date = std::move(split_through);
    return q;
}

void YahooClient::mark_stale_print(Quote& q, std::int64_t now_utc_ms, std::int64_t stale_after_ms) noexcept {
    if (q.ts_utc_ms > now_utc_ms) {
        q.is_stale = true;
        q.rth_session_ready = false;
    } else if (q.ts_utc_ms > 0 && stale_after_ms > 0 && now_utc_ms - q.ts_utc_ms > stale_after_ms) {
        q.is_stale = true;  // An aged, dated RTH print retains its session identity.
    }
}

std::optional<YahooQuoteResult> YahooClient::fetch_quote(const std::string& sym, const std::string& check_date,
                                                         const std::string& effective_today, bool ignore_breaker,
                                                         const std::atomic<bool>* cancel_flag) {
    if (!enabled_) return std::nullopt;
    if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_acquire)) return std::nullopt;
    const std::int64_t mono = clock_.now_mono_ms();
    if (!ignore_breaker && breaker_open()) return std::nullopt;
    const std::string query = std::string("range=2y&interval=1d&includePrePost=") +
                              (market_ == core::Market::TW ? "false" : "true") + "&events=split";
    bool saw_not_found = false, saw_outage = false;
    std::optional<FeedJson> doc;
    const FeedJson* result = nullptr;
    std::string won_sfx;
    for (const auto& [ticker, sfx] : ticker_candidates(sym)) {
        const std::size_t first = preferred();
        bool next_suffix = false;
        for (std::size_t k = 0; k < kHosts.size() && !next_suffix; ++k) {
            if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_acquire)) return std::nullopt;
            const std::size_t idx = (first + k) % kHosts.size();
            HttpRequestSpec rq;
            rq.url = chart_url(idx, ticker, query);
            rq.headers = {{"User-Agent", std::string(kLongUserAgent)}};
            rq.connect_timeout_ms = 2000;
            rq.total_timeout_ms = 5000;
            rq.cancel_flag = cancel_flag;
            const HttpResult r = http_.perform(rq);
            if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_acquire)) return std::nullopt;
            if (r.outcome != HttpOutcome::Ok) {
                saw_outage = true;
                continue;
            }
            if (r.status == 429 || r.status >= 500) {
                saw_outage = true;
                continue;
            }
            if (r.status != 200) {
                saw_not_found = true;
                next_suffix = true;
                continue;
            }
            try {
                doc = parse_feed_json(r.body);
            } catch (const FeedParseError&) {
                saw_outage = true;
                continue;
            }
            result = chart_result(*doc);
            if (result == nullptr) {
                saw_not_found = true;
                continue;
            }
            note_success_host(idx);
            won_sfx = sfx;
            break;
        }
        if (result != nullptr) break;
    }
    const std::lock_guard<std::mutex> lock(mutex_);
    if (result == nullptr) {
        if (saw_not_found && !saw_outage) {
            fail_until_mono_[sym] = mono + kNotFoundCooldownMs;
            not_found_.insert(sym);
        } else if (saw_outage) {
            fail_until_mono_[sym] = mono + kOutageCooldownMs;
            if (++fail_streak_ >= kBreakerStreak) circuit_open_until_mono_ = mono + kBreakerMs;
        }
        return std::nullopt;
    }
    fail_streak_ = 0;
    circuit_open_until_mono_ = 0;
    if (market_ == core::Market::TW && !won_sfx.empty()) tw_suffix_[sym] = won_sfx;
    std::vector<KBar> clean = sanitize_kbars(parse_bars(*result, market_));
    if (clean.empty()) {
        fail_until_mono_[sym] = mono + kNotFoundCooldownMs;
        return std::nullopt;
    }
    if (clean.size() > 450) clean.erase(clean.begin(), clean.end() - 450);
    YahooQuoteResult out;
    out.splits = parse_splits(*result, market_);
    const FeedJson* meta = find(*result, "meta");
    static const FeedJson kEmpty = FeedJson::object();
    const std::int64_t now_utc = clock_.now_utc_ms();
    out.quote = build_quote(sym, clean, meta != nullptr ? *meta : kEmpty, market_, now_utc,
                            out.splits.empty() ? std::string() : out.splits.back().date);
    mark_stale_print(out.quote, now_utc, print_stale_after_ms());  // M5-Fix P1-E (live US market data only)
    std::string sync = check_date.empty() ? effective_today : check_date;
    if (out.quote.rth_session_ready) sync = std::max(sync, market_date_of(market_, out.quote.ts_utc_ms));
    out.sync_date = std::max(sync, clean.back().time);
    out.bars = std::move(clean);
    fail_until_mono_.erase(sym);
    not_found_.erase(sym);
    return out;
}

std::optional<YahooHistory> YahooClient::fetch_full_history(const std::string& sym) {
    if (!enabled_ || breaker_open()) return std::nullopt;
    bool parse_failed = false;
    const std::int64_t period2 = clock_.now_utc_ms() / 1000 + 86'400;
    const std::string query =
        "period1=0&period2=" + std::to_string(period2) + "&interval=1d&includePrePost=false&events=split";
    for (const auto& [ticker, sfx] : ticker_candidates(sym)) {
        const std::size_t first = preferred();
        for (std::size_t k = 0; k < kHosts.size(); ++k) {
            const std::size_t idx = (first + k) % kHosts.size();
            HttpRequestSpec rq;
            rq.url = chart_url(idx, ticker, query);
            rq.headers = {{"User-Agent", std::string(kLongUserAgent)}};
            rq.connect_timeout_ms = 2500;
            rq.total_timeout_ms = 12'000;
            const HttpResult r = http_.perform(rq);
            if (r.outcome != HttpOutcome::Ok) continue;
            if (r.status == 400 || r.status == 404) break;
            if (r.status != 200) continue;
            FeedJson doc;
            try {
                doc = parse_feed_json(r.body);
            } catch (const FeedParseError&) {
                parse_failed = true;
                continue;
            }
            const FeedJson* result = chart_result(doc);
            if (result == nullptr) break;
            std::vector<KBar> bars = sanitize_kbars(parse_bars(*result, market_));
            if (bars.size() < 2) break;
            std::vector<std::int64_t> gaps;  // daily granularity: median gap of the last 60 <= 5 days
            for (std::size_t i = bars.size() > 60 ? bars.size() - 60 : 1; i < bars.size(); ++i) {
                const auto a = core::parse_iso_date(bars[i - 1].time), b = core::parse_iso_date(bars[i].time);
                if (a && b) gaps.push_back(core::days_from_civil(*b) - core::days_from_civil(*a));
            }
            std::sort(gaps.begin(), gaps.end());
            if (!gaps.empty() && gaps[gaps.size() / 2] > 5) break;
            note_success_host(idx);
            if (market_ == core::Market::TW && !sfx.empty()) {
                const std::lock_guard<std::mutex> lock(mutex_);
                tw_suffix_[sym] = sfx;
            }
            return YahooHistory{std::move(bars), parse_splits(*result, market_)};
        }
    }
    if (parse_failed) {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto mono = clock_.now_mono_ms();
        fail_until_mono_[sym] = mono + kOutageCooldownMs;
        if (++fail_streak_ >= kBreakerStreak) circuit_open_until_mono_ = mono + kBreakerMs;
    }
    return std::nullopt;
}

core::Px YahooClient::usd_twd_rate() {
    const std::int64_t now = clock_.now_utc_ms();
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        const bool fresh = fx_last_ok_ms_ > 0 && now - fx_last_ok_ms_ < 600'000 && fx_rate_ > core::Px::from_units(20);
        if (fresh || now < fx_next_retry_ms_ || !enabled_ || clock_.now_mono_ms() < circuit_open_until_mono_) {
            return r2(fx_rate_);
        }
    }
    bool parse_failed = false;
    const std::size_t first = preferred();
    for (std::size_t k = 0; k < kHosts.size(); ++k) {
        const std::size_t idx = (first + k) % kHosts.size();
        HttpRequestSpec rq;
        rq.url = chart_url(idx, "TWD=X", "range=5d&interval=1d");
        rq.headers = {{"User-Agent", "Mozilla/5.0"}};
        rq.total_timeout_ms = 4500;
        const HttpResult r = http_.perform(rq);
        if (!r.ok_200()) continue;
        try {
            const FeedJson doc = parse_feed_json(r.body);
            const FeedJson* res = chart_result(doc);
            const FeedJson* meta = res != nullptr ? find(*res, "meta") : nullptr;
            const FeedJson* p = meta != nullptr ? find(*meta, "regularMarketPrice") : nullptr;
            const auto t = p != nullptr ? number_text(*p) : std::nullopt;
            const auto rate = t ? py_round_px(*t, 2) : std::nullopt;
            if (!rate || *rate < core::Px::from_units(25) || *rate > core::Px::from_units(40)) continue;
            note_success_host(idx);
            const std::lock_guard<std::mutex> lock(mutex_);
            fx_rate_ = *rate;
            fx_last_ok_ms_ = now;
            fx_next_retry_ms_ = 0;
            return fx_rate_;
        } catch (const FeedParseError&) {
            parse_failed = true;
            continue;
        }
    }
    const std::lock_guard<std::mutex> lock(mutex_);
    if (parse_failed && ++fail_streak_ >= kBreakerStreak) circuit_open_until_mono_ = clock_.now_mono_ms() + kBreakerMs;
    fx_next_retry_ms_ = now + 180'000;
    return r2(fx_rate_);
}

core::Px YahooClient::cached_usd_twd_rate() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return r2(fx_rate_);
}

bool YahooClient::is_symbol_not_found(const std::string& sym) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return not_found_.count(sym) != 0;
}

bool YahooClient::in_cooldown(const std::string& sym) const {
    const std::int64_t mono = clock_.now_mono_ms();
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = fail_until_mono_.find(sym);
    return (it != fail_until_mono_.end() && mono < it->second) || mono < circuit_open_until_mono_;
}

bool YahooClient::breaker_open() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return clock_.now_mono_ms() < circuit_open_until_mono_;
}

std::optional<std::string> YahooClient::remembered_tw_suffix(const std::string& sym) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = tw_suffix_.find(sym);
    if (it == tw_suffix_.end()) return std::nullopt;
    return it->second;
}

}  // namespace gt::feeds
