// GridTrader route C - MarketDataProvider part 1: quotes, overrides, fallback catalogs, stitching (see
// market_data_provider.hpp).  Part 2 (K-bars, long history, splits) is market_data_history.cpp; the synthetic bars
// and the Python-float emulation are market_data_provider_synth.cpp.
#include "market/feeds/market_data_provider.hpp"

#include "market/feeds/market_data_provider_synth.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/session_tw.hpp"
#include "market/session_us.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>

namespace gt::feeds {
namespace {

struct CatalogRow {
    std::string_view symbol;
    std::int64_t price, hi, lo;  // Px raw (1e-4)
};
constexpr std::array<CatalogRow, 9> kUsCatalog{{{"SMH", 4'492'200, 6'718'300, 3'380'600},
                                                {"GRID", 1'563'600, 1'999'900, 1'446'700},
                                                {"QQQM", 2'708'500, 3'141'200, 2'287'500},
                                                {"ITA", 711'900, 855'300, 657'900},
                                                {"PAVE", 525'200, 604'300, 477'100},
                                                {"CIBR", 1'012'000, 1'106'800, 600'700},
                                                {"TSLA", 4'140'000, 4'885'000, 2'480'000},
                                                {"SPCX", 1'380'000, 1'720'000, 1'040'000},
                                                {"SGOV", 1'004'500, 1'007'500, 1'001'200}}};
constexpr std::array<CatalogRow, 12> kTwCatalog{{{"2330", 10'500'000, 11'600'000, 7'800'000},
                                                 {"0050", 1'950'000, 2'055'000, 1'520'000},
                                                 {"006208", 1'120'000, 1'185'000, 890'000},
                                                 {"0056", 375'000, 425'000, 335'000},
                                                 {"00878", 228'000, 245'000, 205'000},
                                                 {"00919", 236'000, 270'000, 215'000},
                                                 {"00713", 552'000, 590'000, 505'000},
                                                 {"2454", 13'800'000, 15'500'000, 10'500'000},
                                                 {"2317", 1'980'000, 2'345'000, 1'450'000},
                                                 {"2382", 2'920'000, 3'450'000, 2'300'000},
                                                 {"2308", 4'100'000, 4'400'000, 3'150'000},
                                                 {"00679B", 298'000, 325'000, 275'000}}};

std::optional<FallbackPrices> primary_catalog(core::Market market, std::string_view sym) {
    const auto find = [&](const auto& table) -> std::optional<FallbackPrices> {
        for (const CatalogRow& r : table) {
            if (r.symbol == sym) return FallbackPrices{core::Px::from_raw(r.price), core::Px::from_raw(r.hi), core::Px::from_raw(r.lo)};
        }
        return std::nullopt;
    };
    switch (market) {
        case core::Market::TW: return find(kTwCatalog);
        case core::Market::US: return find(kUsCatalog);
    }
    return std::nullopt;
}

std::mutex& secondary_mutex() {
    static std::mutex m;
    return m;
}

std::shared_ptr<const SecondaryFallbackCatalog>& secondary_slot() {
    static std::shared_ptr<const SecondaryFallbackCatalog> slot;
    return slot;
}

std::optional<FallbackPrices> secondary_catalog(core::Market market, std::string_view sym) {
    std::shared_ptr<const SecondaryFallbackCatalog> fn;
    {
        const std::lock_guard<std::mutex> lock(secondary_mutex());
        fn = secondary_slot();
    }
    if (!fn || !*fn) return std::nullopt;
    return (*fn)(market, sym);
}

void age_market_print(Quote& q, std::int64_t now, core::Market market, const YahooClient& yahoo) {
    if (q.source == QuoteSource::Yahoo) {
        YahooClient::mark_stale_print(q, now, market == core::Market::TW ? 900'000 : yahoo.print_stale_after_ms());
    } else if (q.source == QuoteSource::ShioajiUs || q.source == QuoteSource::ShioajiTw) {
        const auto max_age = q.source == QuoteSource::ShioajiUs ? 60'000 : 900'000;
        if (q.ts_utc_ms <= 0 || now - q.ts_utc_ms > max_age || q.ts_utc_ms - now > 60'000) q.is_stale = true;
    }
}

bool fresh_rth_quote(const Quote& q, const market::MarketSessionInfo& session, std::int64_t now_utc_ms) {
    if (q.ts_utc_ms <= 0 || q.ts_utc_ms > now_utc_ms || now_utc_ms - q.ts_utc_ms > 900'000) return false;
    core::CivilDateTime local;
    switch (session.market) {
        case core::Market::TW: local = core::to_taipei(q.ts_utc_ms).local; break;
        case core::Market::US: local = core::to_new_york(q.ts_utc_ms).local; break;
    }
    if (core::to_iso(local.date) != session.et_date_str) return false;
    const int open_min = session.market == core::Market::TW ? 9 * 60 : 9 * 60 + 30;
    return local.time.minute_of_day() >= open_min;
}

}  // namespace

std::string_view to_string(KbarSource s) noexcept {
    switch (s) {
        case KbarSource::Yahoo: return "yahoo";
        case KbarSource::Simulated: return "simulated";
        case KbarSource::Unavailable: return "unavailable";
        case KbarSource::Finmind: return "finmind";
        case KbarSource::Stooq: return "stooq";
        case KbarSource::Broker: return "broker";
    }
    return "unavailable";
}

void set_secondary_fallback_catalog(SecondaryFallbackCatalog catalog) {
    auto next = catalog ? std::make_shared<const SecondaryFallbackCatalog>(std::move(catalog)) : nullptr;
    const std::lock_guard<std::mutex> lock(secondary_mutex());
    secondary_slot() = std::move(next);
}

Quote fallback_quote(core::Market market, const std::string& sym, std::int64_t now_utc_ms) {
    using pyfloat::Binary64;
    FallbackPrices p{core::Px::from_units(100), core::Px::from_units(120), core::Px::from_units(80)};
    if (auto row = primary_catalog(market, sym)) p = *row;
    else if (auto sec = secondary_catalog(market, sym)) p = *sec;
    // Python floats: prev_close = round(price * 0.996, 2); pct = round(((a - b) / b) * 100.0, 2)
    const std::int64_t prev_cents = (Binary64::from_px(p.price) * Binary64::from_ratio(996, 1000)).round_cents();
    Quote q;
    q.symbol = sym;
    q.price = pyfloat::py_round2(p.price);
    q.prev_close = pyfloat::cents_px(prev_cents);
    q.change_pct = pyfloat::py_pct_change(p.price, q.prev_close);
    q.high_52w = pyfloat::py_round2(p.high_52w);
    q.low_52w = pyfloat::py_round2(p.low_52w);
    q.drawdown_pct = pyfloat::py_pct_change(p.price, p.high_52w);
    q.ts_utc_ms = now_utc_ms;
    q.source = QuoteSource::Snapshot;
    q.is_stale = true;
    q.high_52w_is_live = false;
    // M4-Fix-2 P1-14: an offline placeholder - explicit flags (the pre-fix defaults, kept for paper parity); its
    // Synthetic origin is never trigger-grade for a live / sim US account.
    q.origin = QuoteOrigin::Synthetic;
    q.rth_session_ready = true;
    return q;
}

std::vector<KBar> stitch_live_quote_into_kbars(const std::vector<KBar>& raw_bars, const Quote* quote,
                                               const market::MarketSessionInfo& session, std::int64_t now_utc_ms) {
    std::vector<KBar> bars;
    {
        std::map<std::string, KBar> by;
        for (KBar b : raw_bars) {
            b.time = std::string(core::text::py_strip(b.time));
            if (b.time.empty() || !b.open.is_positive() || !b.high.is_positive() || !b.low.is_positive() ||
                !b.close.is_positive()) {
                continue;
            }
            b.high = core::max_of(core::max_of(b.high, b.open), b.close);
            b.low = core::min_of(core::min_of(b.low, b.open), b.close);
            b.volume = std::max<std::int64_t>(b.volume, 0);
            by[b.time] = b;
        }
        for (auto& [t, b] : by) bars.push_back(b);
    }
    if (bars.empty() || quote == nullptr || !quote->price.is_positive()) return bars;
    const std::string& today = session.et_date_str;
    KBar& last = bars.back();
    const core::Px qp = r2(quote->price);
    const auto update = [&]() {
        last.high = core::max_of(last.high, qp);
        last.low = core::min_of(last.low, qp);
        last.close = qp;
    };
    const auto append = [&]() {
        const KBar prev = last;
        bars.push_back(KBar{today, prev.close, core::max_of(prev.close, qp), core::min_of(prev.close, qp), qp, 0});
    };
    if (quote->is_override) {
        if (last.time < today && session.is_rth) append();
        else update();
        return bars;
    }
    if (session.is_rth && !quote->is_stale && quote->source != QuoteSource::Snapshot &&
        fresh_rth_quote(*quote, session, now_utc_ms)) {
        if (last.time == today) update();
        else if (last.time < today) append();
    }
    return bars;
}

MarketDataProvider::MarketDataProvider(MdpOptions options, IHttpClient& http, const core::IClock& clock,
                                       const market::TwseCalendarRegistry& calendar, storage::KbarStore* history_store,
                                       market::QuoteBoard* board)
    : opt_(options),
      clock_(clock),
      calendar_(calendar),
      store_(history_store),
      board_(board),
      yahoo_(http, options.market, clock, options.enable_live),
      fallbacks_(default_history_fallbacks(http, options.market)) {}

MarketDataProvider::~MarketDataProvider() { stop_background_tasks(); }

void MarketDataProvider::stop_background_tasks() {
    std::thread to_join;
    {
        const std::lock_guard<std::mutex> lock(bg_mu_);
        bg_stop_.store(true, std::memory_order_release);
        bg_queue_.clear();
        bg_queued_syms_.clear();
        if (bg_thread_.joinable()) to_join = std::move(bg_thread_);
    }
    bg_cv_.notify_all();
    if (to_join.joinable()) to_join.join();
}

std::string MarketDataProvider::norm(const std::string& s) {
    return core::text::ascii_upper(core::text::py_strip(s));
}

std::string MarketDataProvider::effective_market_date() const {
    const std::int64_t now = clock_.now_utc_ms();
    switch (opt_.market) {
        case core::Market::TW: return market::effective_market_tw_date(now, *calendar_.snapshot());
        case core::Market::US: return market::effective_market_et_date(now);
    }
    return {};
}

bool MarketDataProvider::quiet_now() const {
    return !market::quote_quiet_period_key(opt_.market, clock_.now_utc_ms(), *calendar_.snapshot()).empty();
}

void MarketDataProvider::cache_live(const Quote& q) {
    // Cached::wall_ms stores monotonic insertion time. Only exchange stamps
    // and historical bar dates are compared to the wall clock.
    const std::int64_t now = clock_.now_mono_ms();
    quote_cache_[q.symbol] = Cached{q, now};
    last_live_[q.symbol] = Cached{q, now};
    if (q.source == QuoteSource::Yahoo && q.price.is_positive()) {
        last_yahoo_[q.symbol] = Cached{q, now};
    }
}

Quote MarketDataProvider::get_raw_quote_no_override(const std::string& symbol) {
    const std::string sym = norm(symbol);
    const std::lock_guard<std::mutex> flight(symbol_mutex(sym));
    const std::int64_t now = clock_.now_utc_ms();
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto it = quote_cache_.find(sym);
        if (it != quote_cache_.end() && clock_.now_mono_ms() - it->second.wall_ms < opt_.cache_ttl_ms) {
            Quote q = it->second.q;
            age_market_print(q, now, opt_.market, yahoo_);
            return q;
        }
    }
    auto fetched = yahoo_.in_cooldown(sym) ? std::nullopt : yahoo_.fetch_quote(sym, {}, effective_market_date());
    const std::int64_t done = clock_.now_utc_ms();
    if (fetched) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            cache_live(fetched->quote);
            kbar_cache_[sym] = {done, fetched->bars};
            merge_splits(sym, fetched->splits, fetched->sync_date);
            split_last_check_mono_[sym] = clock_.now_mono_ms();
        }
        persist_splits(sym);
        return fetched->quote;
    }
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto mono = clock_.now_mono_ms();
    const std::int64_t backdated = opt_.enable_live ? mono - std::max<std::int64_t>(opt_.cache_ttl_ms - 15'000, 0) : mono;
    if (const auto it = last_live_.find(sym); it != last_live_.end()) {
        Quote stale = it->second.q;
        stale.is_stale = true;
        quote_cache_[sym] = Cached{stale, backdated};
        return stale;
    }
    Quote fb = fallback_quote(opt_.market, sym, done);
    quote_cache_[sym] = Cached{fb, backdated};
    return fb;
}

Quote MarketDataProvider::apply_override(const std::string& sym, const Quote& base) const {
    const auto it = overrides_.find(sym);
    if (it == overrides_.end()) return base;
    const core::Px ov = it->second;
    const core::Px hi = core::max_of(base.high_52w, ov), lo = core::min_of(base.low_52w, ov);
    const core::Px prev = base.price.is_positive() ? base.price : ov;
    Quote q;
    q.symbol = sym;
    q.price = ov;
    q.prev_close = base.price;
    q.change_pct = pyfloat::py_pct_change(ov, prev);  // Python float round(((ov - prev) / prev) * 100.0, 2)
    q.high_52w = pyfloat::py_round2(hi);
    q.low_52w = pyfloat::py_round2(lo);
    q.drawdown_pct = pyfloat::py_pct_change(ov, hi);
    q.ts_utc_ms = clock_.now_utc_ms();
    q.source = QuoteSource::SimulatedTick;
    q.is_override = true;
    q.origin = QuoteOrigin::PaperSim;  // M4-Fix-2 P1-14: overrides exist on paper market data only
    q.rth_session_ready = true;        // explicit (the pre-fix default, paper parity)
    return q;
}

Quote MarketDataProvider::get_quote(const std::string& symbol) {
    const std::string sym = norm(symbol);
    const Quote base = get_raw_quote_no_override(sym);
    const std::lock_guard<std::mutex> lock(mutex_);
    return apply_override(sym, base);
}

std::optional<std::pair<Quote, std::int64_t>> MarketDataProvider::cached_raw_quote_with_age(const std::string& symbol) const {
    const std::string sym = norm(symbol);
    const std::int64_t now = clock_.now_utc_ms();
    const auto real = [](const Quote& q) {
        return q.price.is_positive() && !q.is_override &&
               (q.source == QuoteSource::Yahoo || q.source == QuoteSource::ShioajiTw || q.source == QuoteSource::ShioajiUs);
    };
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto live = last_live_.find(sym);
    if (const auto it = quote_cache_.find(sym); it != quote_cache_.end() && real(it->second.q)) {
        std::int64_t eff = it->second.wall_ms;
        if (it->second.q.is_stale && live != last_live_.end()) eff = std::min(eff, live->second.wall_ms);
        Quote q = it->second.q;
        const std::int64_t age = std::max<std::int64_t>(clock_.now_mono_ms() - eff, 0);
        if (age > 900'000) q.is_stale = true;
        age_market_print(q, now, opt_.market, yahoo_);
        return std::make_pair(q, age);
    }
    if (live != last_live_.end() && real(live->second.q)) {
        Quote q = live->second.q;
        q.is_stale = true;
        return std::make_pair(q, std::max<std::int64_t>(clock_.now_mono_ms() - live->second.wall_ms, 0));
    }
    return std::nullopt;
}

Quote MarketDataProvider::cached_raw_quote_no_override(const std::string& symbol, std::int64_t max_52w_age_ms) const {
    const std::string sym = norm(symbol);
    const std::int64_t now = clock_.now_utc_ms();
    const std::lock_guard<std::mutex> lock(mutex_);
    if (const auto it = quote_cache_.find(sym); it != quote_cache_.end()) {
        Quote q = it->second.q;
        if (clock_.now_mono_ms() - it->second.wall_ms > max_52w_age_ms) q.high_52w_is_live = false;
        age_market_print(q, now, opt_.market, yahoo_);
        return q;
    }
    if (const auto it = last_live_.find(sym); it != last_live_.end()) {
        Quote q = it->second.q;
        q.is_stale = true;
        if (clock_.now_mono_ms() - it->second.wall_ms > max_52w_age_ms) q.high_52w_is_live = false;
        return q;
    }
    return fallback_quote(opt_.market, sym, now);
}

Quote MarketDataProvider::cached_or_fallback_quote(const std::string& symbol) const {
    const std::string sym = norm(symbol);
    Quote base;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = quote_cache_.find(sym); it != quote_cache_.end()) {
            base = it->second.q;
        } else if (const auto lv = last_live_.find(sym); lv != last_live_.end()) {
            base = lv->second.q;
            base.is_stale = true;
        } else {
            base = fallback_quote(opt_.market, sym, clock_.now_utc_ms());
        }
        age_market_print(base, clock_.now_utc_ms(), opt_.market, yahoo_);
        return apply_override(sym, base);
    }
}

std::optional<Quote> MarketDataProvider::latest_yahoo_quote_no_network(const std::string& symbol) const {
    const std::string sym = norm(symbol);
    const std::int64_t mono = clock_.now_mono_ms();
    const std::lock_guard<std::mutex> lock(mutex_);
    for (const auto* m : {&last_yahoo_, &last_live_, &quote_cache_}) {
        const auto it = m->find(sym);
        if (it != m->end() && it->second.q.source == QuoteSource::Yahoo && it->second.q.price.is_positive() &&
            mono - it->second.wall_ms <= 7 * core::kMsPerDay) {
            Quote q = it->second.q;
            age_market_print(q, clock_.now_utc_ms(), opt_.market, yahoo_);
            return q;
        }
    }
    return std::nullopt;
}

void MarketDataProvider::put_live_quote(const Quote& q) {
    if (!q.price.is_positive()) return;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        cache_live(q);
    }
    // M3 P1-6: a polled snapshot is NEVER a stream trade (no has_trade, no OHLC).  It only seeds the board's separate
    // snapshot field, never while halted / outside the regular session (incl. a locked-limit synthetic price, which
    // parse_snapshot only produces with open == 0) / stale, and never over newer board data (ts ordering guard).
    if (board_ != nullptr && !q.is_stale && !q.display_only && !q.is_override && !q.is_halted && q.rth_session_ready) {
        (void)board_->apply_snapshot(core::Symbol(q.symbol), core::OrderLot::Common, q.price, q.ts_utc_ms,
                                     clock_.now_utc_ms() + 60'000);
    }
}

void MarketDataProvider::clear_broker_quotes(QuoteSource source) {
    const std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = quote_cache_.begin(); it != quote_cache_.end();) {
        if (it->second.q.source == source) it = quote_cache_.erase(it);
        else ++it;
    }
    for (auto& [sym, entry] : last_live_) {
        if (entry.q.source == source) entry.q.is_stale = true;
    }
}

void MarketDataProvider::prefetch_quotes(const std::vector<std::string>& symbols) {
    for (const std::string& s : symbols) (void)get_raw_quote_no_override(s);
}

Quote MarketDataProvider::set_override(const std::string& symbol, core::Px price) {
    if (!opt_.allow_overrides) throw std::logic_error("price overrides are disabled for this (live) market data");
    const std::string sym = norm(symbol);
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        // Python round(max(price, 0.01), 2) on the float price (half-even on the binary value, e.g. 123.455 -> 123.45)
        overrides_[sym] = pyfloat::py_round2(core::max_of(price, core::Px::from_raw(100)));
    }
    return get_quote(sym);
}

Quote MarketDataProvider::clear_override(const std::string& symbol) {
    const std::string sym = norm(symbol);
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        overrides_.erase(sym);
    }
    return get_quote(sym);
}

std::size_t MarketDataProvider::clear_all_overrides() {
    const std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t n = overrides_.size();
    overrides_.clear();
    return n;
}

std::map<std::string, core::Px> MarketDataProvider::overrides() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return overrides_;
}

}  // namespace gt::feeds
