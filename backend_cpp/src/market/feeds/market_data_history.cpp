// GridTrader route C - MarketDataProvider part 2: 2y K-bar window, long split-adjusted history (KbarStore +
// Yahoo period1=0 + FinMind / Stooq fallbacks), in-memory split cache (see market_data_provider.hpp).
#include "market/feeds/market_data_provider.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "storage/config_db.hpp"

#include <algorithm>
#include <set>

namespace gt::feeds {
namespace {

bool same_splits(const std::vector<SplitEvent>& a, const std::vector<SplitEvent>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [](const SplitEvent& x, const SplitEvent& y) { return x.date == y.date && x.ratio == y.ratio; });
}

std::vector<KBar> last_n(const std::vector<KBar>& v, std::size_t n) {
    if (v.size() <= n) return v;
    return std::vector<KBar>(v.end() - static_cast<std::ptrdiff_t>(n), v.end());
}

std::vector<KBar> slice_bars(const std::vector<KBar>& bars, const std::optional<std::string>& start, std::size_t min_bars) {
    if (start) {
        std::vector<KBar> out;
        for (const KBar& b : bars) {
            if (b.time >= *start) out.push_back(b);
        }
        if (min_bars > 0 && out.size() < min_bars) return last_n(bars, min_bars);
        return out;
    }
    return min_bars > 0 ? last_n(bars, min_bars) : bars;
}

std::int64_t days_between(const std::string& a, const std::string& b) {  // b - a, or a large number when unparsable
    const auto da = core::parse_iso_date(a), db = core::parse_iso_date(b);
    if (!da || !db) return 1'000'000;
    return core::days_from_civil(*db) - core::days_from_civil(*da);
}

}  // namespace

std::mutex& MarketDataProvider::symbol_mutex(const std::string& sym) {
    const std::lock_guard<std::mutex> lock(mutex_);
    auto& slot = sym_mutex_[sym];
    if (!slot) slot = std::make_unique<std::mutex>();
    return *slot;
}

void MarketDataProvider::merge_splits(const std::string& sym, const std::vector<SplitEvent>& incoming,
                                      const std::string& sync_date) {  // caller holds mutex_
    auto& cur = split_cache_[sym];
    for (const SplitEvent& s : incoming) {
        // date correction: an existing split with ~the same ratio (<= 0.1 %) within 5 days is replaced
        std::erase_if(cur, [&](const SplitEvent& old) {
            if (old.date == s.date) return true;
            const std::int64_t diff = old.ratio.raw() > s.ratio.raw() ? old.ratio.raw() - s.ratio.raw()
                                                                       : s.ratio.raw() - old.ratio.raw();
            const std::int64_t gap = days_between(old.date, s.date);
            const bool incoming_has_old = std::any_of(incoming.begin(), incoming.end(),
                                                      [&](const SplitEvent& x) { return x.date == old.date; });
            return !incoming_has_old && diff * 1000 <= s.ratio.raw() && gap <= 5 && gap >= -5;
        });
        cur.push_back(s);
    }
    std::stable_sort(cur.begin(), cur.end(), [](const SplitEvent& a, const SplitEvent& b) { return a.date < b.date; });
    if (!sync_date.empty()) {
        auto& sync = split_sync_[sym];
        sync = std::max(sync, sync_date);
    }
}

std::vector<SplitEvent> MarketDataProvider::splits(const std::string& symbol) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = split_cache_.find(norm(symbol));
    return it == split_cache_.end() ? std::vector<SplitEvent>{} : it->second;
}

// ----------------------------------------------------------------------------------- persistent split history
void MarketDataProvider::set_split_store(storage::ConfigDb* store) {
    if (store == nullptr) stop_background_tasks();
    std::map<std::string, std::vector<storage::StockSplit>> rows;
    std::map<std::string, std::string> syncs;
    if (store != nullptr) {
        try {
            rows = store->load_all_stock_splits();
            syncs = store->load_all_split_sync_dates();
        } catch (const std::exception&) {  // Python logs "Failed hydrating persisted stock splits" and keeps the store
            rows.clear();
            syncs.clear();
        }
    }
    const std::lock_guard<std::mutex> lock(mutex_);
    split_store_ = store;
    std::set<std::string> syms;
    for (const auto& [s, v] : rows) syms.insert(s);
    for (const auto& [s, d] : syncs) syms.insert(s);
    for (const std::string& sym : syms) {
        std::vector<SplitEvent> db;
        if (const auto it = rows.find(sym); it != rows.end()) {
            for (const auto& r : it->second) db.push_back(SplitEvent{r.split_date, r.ratio});
        }
        const auto sit = syncs.find(sym);
        const std::string db_sync = sit == syncs.end() ? std::string() : sit->second;
        // merged dict: in-memory splits first, persisted ones win on the same date (paper.py set_split_store)
        auto& cur = split_cache_[sym];
        for (const SplitEvent& s : db) {
            std::erase_if(cur, [&](const SplitEvent& old) { return old.date == s.date; });
            cur.push_back(s);
        }
        std::stable_sort(cur.begin(), cur.end(), [](const SplitEvent& a, const SplitEvent& b) { return a.date < b.date; });
        if (!db_sync.empty()) {
            auto& sync = split_sync_[sym];
            sync = std::max(sync, db_sync);
        }
        persisted_split_state_[sym] = {std::move(db), db_sync};
    }
}

void MarketDataProvider::persist_splits(const std::string& sym) {
    storage::ConfigDb* store = nullptr;
    std::vector<SplitEvent> cur;
    std::string sync;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        store = split_store_;
        if (store == nullptr) return;
        if (const auto it = split_cache_.find(sym); it != split_cache_.end()) cur = it->second;
        if (const auto it = split_sync_.find(sym); it != split_sync_.end()) sync = it->second;
        if (const auto p = persisted_split_state_.find(sym); p != persisted_split_state_.end() && same_splits(p->second.first, cur) &&
                                                             p->second.second == sync) {
            return;  // R4-P3-4: an unchanged fetch never rewrites SQLite
        }
    }
    std::vector<std::pair<std::string, core::Ratio>> out;
    out.reserve(cur.size());
    for (const SplitEvent& s : cur) out.emplace_back(s.date, s.ratio);
    try {
        store->merge_stock_splits(sym, out, sync, core::format_iso_utc(clock_.now_utc_ms()));
    } catch (const std::exception&) {
        return;  // best effort (Python logs and continues); retried on the next changed fetch
    }
    const std::lock_guard<std::mutex> lock(mutex_);
    persisted_split_state_[sym] = {std::move(cur), std::move(sync)};
}

void MarketDataProvider::lazy_load_splits(const std::string& sym, const std::string& target) {
    storage::ConfigDb* store = nullptr;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        store = split_store_;
        const auto sync = split_sync_.find(sym);
        const bool fresh = split_cache_.count(sym) != 0 && sync != split_sync_.end() && !sync->second.empty() && sync->second >= target;
        if (store == nullptr || fresh) return;
    }
    std::pair<std::vector<storage::StockSplit>, std::string> db;
    try {
        db = store->get_stock_splits(sym);  // e.g. synced meanwhile by another account's provider
    } catch (const std::exception&) {
        return;
    }
    if (db.first.empty() && db.second.empty()) return;
    std::vector<SplitEvent> ev;
    for (const auto& r : db.first) ev.push_back(SplitEvent{r.split_date, r.ratio});
    const std::lock_guard<std::mutex> lock(mutex_);
    merge_splits(sym, ev, db.second);
    persisted_split_state_[sym] = {std::move(ev), db.second};
}

MarketDataProvider::SplitCheck MarketDataProvider::split_factor_checked(const std::string& symbol, const std::string& since_raw,
                                                                       const std::string& required, const std::string& until_raw,
                                                                       bool require_verified) {
    SplitCheck out;
    const std::string sym = norm(symbol);
    const std::string since(core::text::py_strip(since_raw));
    if (sym.empty()) return out;
    if (since.empty()) {
        out.verified = false;
        return out;
    }
    std::string req(core::text::py_strip(required));
    if (req.empty()) req = effective_market_date();
    const std::string until(core::text::py_strip(until_raw));
    // R6-P2-1: verify against min(until, required) while selecting the splits (since, until]
    const std::string target = until.empty() ? req : std::min(until, req);
    lazy_load_splits(sym, target);
    std::string synced;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = split_cache_.find(sym); it != split_cache_.end()) {
            for (const SplitEvent& ev : it->second) {
                if (ev.date <= since || (!until.empty() && ev.date > until) || !ev.ratio.is_positive()) continue;
                out.factor = core::Ratio::from_raw(core::mul_div_or_throw(out.factor.raw(), ev.ratio.raw(), core::Ratio::kScale,
                                                                          core::Round::HalfEven));
            }
        }
        if (const auto it = split_sync_.find(sym); it != split_sync_.end()) synced = it->second;
    }
    if (!out.factor.is_positive()) out.factor = core::Ratio::from_units(1);
    out.verified = since >= target || (!synced.empty() && synced >= target) || !require_verified;
    return out;
}

std::string MarketDataProvider::split_sync_date(const std::string& symbol) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = split_sync_.find(norm(symbol));
    return it == split_sync_.end() ? std::string() : it->second;
}

void MarketDataProvider::run_one_split_fetch(const std::string& sym, const std::string& req, const std::string& eff,
                                             bool force, const std::atomic<bool>* cancel_flag) {
    auto fetched = yahoo_.fetch_quote(sym, req, eff, force, cancel_flag);
    if (!fetched || (cancel_flag != nullptr && cancel_flag->load(std::memory_order_acquire))) return;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        cache_live(fetched->quote);
        kbar_cache_[sym] = {clock_.now_utc_ms(), fetched->bars};
        merge_splits(sym, fetched->splits, fetched->sync_date);
        split_last_check_mono_[sym] = clock_.now_mono_ms();
    }
    if (cancel_flag == nullptr || !cancel_flag->load(std::memory_order_acquire)) persist_splits(sym);
}

void MarketDataProvider::bg_split_loop() {
    for (;;) {
        BgSplitTask task;
        {
            std::unique_lock<std::mutex> lock(bg_mu_);
            bg_cv_.wait(lock, [this] { return bg_stop_.load(std::memory_order_acquire) || !bg_queue_.empty(); });
            if (bg_stop_.load(std::memory_order_acquire)) return;
            task = std::move(bg_queue_.front());
            bg_queue_.pop_front();
            bg_queued_syms_.erase(task.sym);
        }
        try {
            if (!yahoo_.in_cooldown(task.sym)) {
                run_one_split_fetch(task.sym, task.required, task.effective_today, false, &bg_stop_);
            }
        } catch (const std::exception&) {
        }
    }
}

void MarketDataProvider::sync_splits(const std::vector<std::string>& symbols, const std::string& required, bool force,
                                     bool need_quote_cache) {
    if (!opt_.enable_live || symbols.empty()) return;
    std::string req(core::text::py_strip(required));
    const std::string eff = effective_market_date();
    if (req.empty()) req = eff;
    std::set<std::string> seen;
    std::vector<BgSplitTask> queued;
    for (const std::string& raw : symbols) {
        const std::string sym = norm(raw);
        if (sym.empty() || !seen.insert(sym).second) continue;
        if (!force) {
            const bool has_q = !need_quote_cache || latest_yahoo_quote_no_network(sym).has_value();
            if (yahoo_.in_cooldown(sym)) continue;
            const std::lock_guard<std::mutex> lock(mutex_);
            const auto sync = split_sync_.find(sym);
            if (sync != split_sync_.end() && !sync->second.empty() && sync->second >= req && has_q) continue;
            const std::int64_t now_m = clock_.now_mono_ms();
            const auto last = split_bg_last_mono_.find(sym);
            if (last != split_bg_last_mono_.end() && now_m - last->second < 60'000) continue;  // once per symbol per minute
            split_bg_last_mono_[sym] = now_m;
            if (opt_.async_split_sync) {
                queued.push_back(BgSplitTask{sym, req, eff});
                continue;
            }
        } else {
            const std::lock_guard<std::mutex> lock(mutex_);
            split_bg_last_mono_[sym] = clock_.now_mono_ms();
        }
        run_one_split_fetch(sym, req, eff, force, nullptr);
    }
    if (!queued.empty()) {
        bool notify = false;
        {
            const std::lock_guard<std::mutex> lock(bg_mu_);
            if (bg_stop_.load(std::memory_order_acquire)) return;
            for (auto& task : queued) {
                if (bg_queue_.size() >= 256) break;
                if (bg_queued_syms_.insert(task.sym).second) {
                    bg_queue_.push_back(std::move(task));
                    notify = true;
                }
            }
            if (notify && !bg_thread_.joinable()) {
                bg_thread_ = std::thread([this] { bg_split_loop(); });
            }
        }
        if (notify) bg_cv_.notify_one();
    }
}

std::string MarketDataProvider::latest_known_split(const std::string& sym) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = split_cache_.find(sym);
    return (it == split_cache_.end() || it->second.empty()) ? std::string() : it->second.back().date;
}

void MarketDataProvider::set_history_fallbacks(std::vector<NamedFetcher> fallbacks) {
    const std::lock_guard<std::mutex> lock(mutex_);
    fallbacks_ = std::move(fallbacks);
}

std::int64_t MarketDataProvider::long_history_network_fetches() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return long_fetches_;
}

std::int64_t MarketDataProvider::long_history_cache_hits() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return long_hits_;
}

KbarsResult MarketDataProvider::get_kbars_with_source(const std::string& symbol, int days, bool allow_synthetic,
                                                      bool apply_override, const std::string& check_date) {
    const std::string sym = norm(symbol);
    const std::string eff_today = check_date.empty() ? effective_market_date() : check_date;
    const std::int64_t fresh_ttl = std::max<std::int64_t>(10 * opt_.cache_ttl_ms, 300'000);
    bool need = false;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto it = kbar_cache_.find(sym);
        const std::int64_t now = clock_.now_utc_ms();
        const auto sync = split_sync_.find(sym);
        const auto chk = split_last_check_mono_.find(sym);
        const bool rollover = it != kbar_cache_.end() && sync != split_sync_.end() && !sync->second.empty() &&
                              sync->second < eff_today &&
                              (chk == split_last_check_mono_.end() || clock_.now_mono_ms() - chk->second >= 60'000);
        need = it == kbar_cache_.end() || now - it->second.first >= fresh_ttl || rollover;
    }
    if (need && opt_.enable_live && !yahoo_.in_cooldown(sym)) {
        if (auto fetched = yahoo_.fetch_quote(sym, eff_today, eff_today)) {
            {
                const std::lock_guard<std::mutex> lock(mutex_);
                cache_live(fetched->quote);
                kbar_cache_[sym] = {clock_.now_utc_ms(), fetched->bars};
                merge_splits(sym, fetched->splits, fetched->sync_date);
                split_last_check_mono_[sym] = clock_.now_mono_ms();
            }
            persist_splits(sym);
        }
    }
    KbarsResult out;
    std::optional<core::Px> ov;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto it = kbar_cache_.find(sym);
        if (it != kbar_cache_.end() && !it->second.second.empty() && clock_.now_utc_ms() - it->second.first < 86'400'000) {
            out.bars = last_n(it->second.second, static_cast<std::size_t>(std::max(days, 1)));  // Python days_clamped
            out.source = KbarSource::Yahoo;
        }
        if (const auto o = overrides_.find(sym); apply_override && o != overrides_.end()) ov = o->second;
    }
    if (out.source != KbarSource::Yahoo) {
        if (!allow_synthetic) return KbarsResult{};
        Quote q = cached_or_fallback_quote(sym);  // override applied (Python get_cached_or_fallback_quote)
        q.symbol = sym;                           // the seed hashes the requested symbol
        out.bars = synthetic_kbars(q, std::max(days, 1), clock_.now_utc_ms());
        out.source = KbarSource::Simulated;
    }
    if (ov && !out.bars.empty()) {
        KBar& last = out.bars.back();
        last.high = r2(core::max_of(last.high, *ov));
        last.low = r2(core::min_of(last.low, *ov));
        last.close = *ov;
    }
    return out;
}

KbarsResult MarketDataProvider::get_cached_kbars_no_network(const std::string& symbol, int days) const {
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = kbar_cache_.find(norm(symbol));
    if (it == kbar_cache_.end() || clock_.now_utc_ms() - it->second.first >= 86'400'000) return KbarsResult{};
    return KbarsResult{last_n(it->second.second, static_cast<std::size_t>(std::max(days, 1))), KbarSource::Yahoo};
}

std::optional<MarketDataProvider::LongEntry> MarketDataProvider::load_long(const std::string& sym) {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = long_cache_.find(sym); it != long_cache_.end()) return it->second;
    }
    if (store_ == nullptr || !store_->available()) return std::nullopt;
    std::optional<storage::KbarSeries> s;
    try {
        s = store_->load(std::string(core::to_string(opt_.market)), sym);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (!s || s->bars.empty()) return std::nullopt;
    LongEntry e{std::move(s->bars), std::move(s->meta)};
    const std::lock_guard<std::mutex> lock(mutex_);
    long_cache_[sym] = e;
    return e;
}

std::pair<std::vector<KBar>, HistoryResult> MarketDataProvider::long_history(const std::string& sym,
                                                                             const std::vector<KBar>& recent,
                                                                             const std::string& eff_today) {
    const auto reason_of = [&](const std::optional<LongEntry>& e) -> std::string {
        if (!e || e->bars.empty()) return "missing";
        if (latest_known_split(sym) > e->meta.latest_split_date) return "split";
        if (!bars_overlap_consistent(e->bars, recent, 50)) return "overlap_mismatch";
        if (e->meta.source != "yahoo" && e->meta.fetched_market_date < eff_today) return "upgrade_source";
        if (days_between(e->meta.fetched_market_date, eff_today) > 30) return "periodic";
        return "";
    };
    const auto hit = [&](const LongEntry& e) {
        const std::lock_guard<std::mutex> lock(mutex_);
        ++long_hits_;
        HistoryResult r;
        r.source = e.meta.source;
        r.history_source = e.meta.source;
        r.cache_hit = true;
        return std::make_pair(e.bars, r);
    };
    const auto usable_stale = [&](const std::optional<LongEntry>& e, const std::string& reason) {
        HistoryResult r;
        if (!e || e->bars.empty() || reason == "split" || reason == "overlap_mismatch" || reason == "missing") {
            r.source = "unavailable";  // never the old (unadjusted / inconsistent) series
            r.history_source = "unavailable";
            return std::make_pair(std::vector<KBar>{}, r);
        }
        r.source = e->meta.source;
        r.history_source = e->meta.source;
        r.cache_hit = true;
        r.stale = true;
        return std::make_pair(e->bars, r);
    };
    auto entry = load_long(sym);
    std::string reason = reason_of(entry);
    if (reason.empty()) return hit(*entry);
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto f = long_fail_until_mono_.find(sym);
        if (f != long_fail_until_mono_.end() && clock_.now_mono_ms() < f->second) return usable_stale(entry, reason);
    }
    const std::lock_guard<std::mutex> single_flight(symbol_mutex(sym));
    entry = load_long(sym);
    reason = reason_of(entry);
    if (reason.empty()) return hit(*entry);
    std::vector<NamedFetcher> fallbacks;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        ++long_fetches_;
        fallbacks = fallbacks_;
    }
    std::vector<KBar> bars;
    std::string source, latest_split;
    if (auto y = yahoo_.fetch_full_history(sym)) {
        bars = std::move(y->bars);
        source = "yahoo";
        for (const SplitEvent& s : y->splits) latest_split = std::max(latest_split, s.date);
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            merge_splits(sym, y->splits, {});
        }
        persist_splits(sym);
    } else {
        for (const NamedFetcher& fb : fallbacks) {
            std::vector<KBar> got;
            try {
                got = sanitize_kbars(fb.fetch(sym));
            } catch (const std::exception&) {
                got.clear();
            }
            if (got.size() >= 2 && bars_overlap_consistent(got, recent, 200)) {
                bars = std::move(got);
                source = fb.name;
                latest_split = latest_known_split(sym);
                break;
            }
        }
    }
    if (bars.empty()) {
        const std::lock_guard<std::mutex> lock(mutex_);
        long_fail_until_mono_[sym] = clock_.now_mono_ms() + 600'000;
        return usable_stale(entry, reason);
    }
    LongEntry fresh;
    fresh.bars = bars;
    fresh.meta.market = std::string(core::to_string(opt_.market));
    fresh.meta.symbol = sym;
    fresh.meta.source = source;
    fresh.meta.fetched_market_date = eff_today;
    fresh.meta.fetched_at_utc = core::format_iso_utc(clock_.now_utc_ms());
    fresh.meta.latest_split_date = latest_split;
    fresh.meta.bar_count = static_cast<std::int64_t>(bars.size());
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        long_cache_[sym] = fresh;
        long_fail_until_mono_.erase(sym);
    }
    if (store_ != nullptr && store_->available()) {
        try {
            store_->save(fresh.meta.market, sym, bars, source, eff_today, latest_split, fresh.meta.fetched_at_utc);
        } catch (const std::exception&) {  // persistence is best effort (Python logs and continues)
        }
    }
    HistoryResult r;
    r.source = source;
    r.history_source = source;
    return {std::move(bars), r};
}

HistoryResult MarketDataProvider::get_history_kbars_with_source(const std::string& symbol,
                                                                const std::optional<std::string>& start_date,
                                                                std::size_t min_bars, const std::string& check_date) {
    const std::string sym = norm(symbol);
    const std::string eff_today = check_date.empty() ? effective_market_date() : check_date;
    if (quiet_now()) {  // closed market: a persisted Yahoo series current through the effective date -> no network
        const auto e = load_long(sym);
        if (e && !e->bars.empty() && latest_known_split(sym) <= e->meta.latest_split_date && e->meta.source == "yahoo" &&
            e->meta.fetched_market_date >= eff_today && e->bars.back().time >= eff_today) {
            {
                const std::lock_guard<std::mutex> lock(mutex_);
                ++long_hits_;
            }
            HistoryResult r;
            r.bars = slice_bars(e->bars, start_date, min_bars);
            r.source = "yahoo";
            r.history_source = "yahoo";
            r.cache_hit = true;
            r.network = false;
            return r;
        }
    }
    KbarsResult recent = get_kbars_with_source(sym, 450, false, false, eff_today);
    if (recent.source != KbarSource::Yahoo) recent.bars.clear();
    if (!recent.bars.empty() && start_date && recent.bars.front().time <= *start_date) {
        HistoryResult r;
        r.bars = slice_bars(recent.bars, start_date, min_bars);
        r.source = "yahoo";
        r.history_source = "yahoo";
        r.cache_hit = true;
        return r;
    }
    auto [long_bars, meta] = long_history(sym, recent.bars, eff_today);
    std::vector<KBar> merged;
    HistoryResult r = meta;
    if (!recent.bars.empty()) {
        for (const KBar& b : long_bars) {
            if (b.time < recent.bars.front().time) merged.push_back(b);
        }
        merged.insert(merged.end(), recent.bars.begin(), recent.bars.end());
        r.source = "yahoo";
    } else {
        merged = long_bars;
        if (merged.empty()) r.source = "unavailable";
    }
    merged = sanitize_kbars(merged);
    if (merged.empty()) {
        r.source = "unavailable";
        return r;
    }
    r.bars = slice_bars(merged, start_date, min_bars);
    return r;
}

}  // namespace gt::feeds
