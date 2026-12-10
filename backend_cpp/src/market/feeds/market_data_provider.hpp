// GridTrader route C - unified free market data (backend/brokers/paper.py MarketDataProvider + strategy_engine
// stitch_live_quote_into_kbars), one instance per (paper | live) x (US | TW).
//
//   quotes     get_raw_quote_no_override: cache (ttl, 60 s in production) -> Yahoo -> the last live quote marked
//              stale (retried ~15 s later) -> static catalog fallback (source "snapshot", stale, 52W not live).
//              put_live_quote(): brokers feed their snapshot quotes; on the QuoteBoard they only fill the separate
//              snapshot field (never has_trade), and only when tradable (not halted / stale, regular session).
//   overrides  Paper only (allow_overrides): set_override(sym, price) -> round(max(p, 0.01), 2); get_quote applies
//              it (source simulated_tick, prev close = base price, 52W widened).
//   kbars      get_kbars_with_source(days): the 2y Yahoo window cached 600 s (refetched on split-sync rollover),
//              stale bars < 24 h still served when a refetch fails; else synthetic ("simulated", deterministic,
//              no network, bit-exact with Python) when allowed, else "unavailable".  days is clamped to >= 1.
//   history    get_history_kbars_with_source: long split-adjusted history = market_kbar_cache.sqlite3 (KbarStore)
//              + Yahoo period1=0 + FinMind / Stooq fallbacks that must agree with recent Yahoo closes (2 %).
//              Quiet market (weekend / holiday / after close) + persisted Yahoo series current through the effective
//              date -> served with ZERO network.  After a newer split or an overlap mismatch, a failed refetch
//              NEVER falls back to the old cached bars (unavailable instead); 600 s back-off per symbol.
//   splits     every Yahoo response merges its split events + sync date (<= 5-day same-ratio date correction);
//              with a split store (ConfigDb) they persist across restarts and accounts (merge-only, never > 2y loss).
//   FX         USD/TWD from Yahoo TWD=X (YahooClient).
#pragma once

#include "core/clock.hpp"
#include "market/calendar_twse.hpp"
#include "market/feeds/free_history.hpp"
#include "market/feeds/yahoo_client.hpp"
#include "market/quote_board.hpp"
#include "market/session_info.hpp"
#include "storage/kbar_store.hpp"

namespace gt::storage {
class ConfigDb;
}

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace gt::feeds {

struct MdpOptions {
    core::Market market{core::Market::US};
    std::int64_t cache_ttl_ms = 60'000;
    bool enable_live = true;
    bool allow_overrides = false;
    bool async_split_sync = false;
};

enum class KbarSource : std::uint8_t { Yahoo, Simulated, Unavailable, Finmind, Stooq, Broker };
std::string_view to_string(KbarSource s) noexcept;

struct KbarsResult {
    std::vector<KBar> bars;
    KbarSource source{KbarSource::Unavailable};
};

struct HistoryResult {
    std::vector<KBar> bars;
    std::string source;          // yahoo | finmind | stooq | unavailable
    std::string history_source;  // where the long part came from
    bool cache_hit{false};
    bool network{true};
    bool stale{false};
};

// Offline fallback prices of one symbol (decimal, as written in the Python catalogs).
struct FallbackPrices {
    core::Px price;
    core::Px high_52w;
    core::Px low_52w;
};
// Process-wide secondary fallback catalog, consulted after the built-in watchlist catalog of the market (paper.py
// _fallback_quote: WATCHLIST_CATALOG -> ETF_CONSTITUENT_FALLBACK_QUOTES, TW: TW_WATCHLIST_CATALOG ->
// TW_ETF_CONSTITUENT_FALLBACK_QUOTES).  The custom-ETF tables live in gt_engine, which registers them with
// engine::etf::install_etf_fallback_catalog() (gt_feeds never depends on gt_engine).  Thread-safe; an empty function
// clears the hook.  The callable must be thread-safe and must not call back into set_secondary_fallback_catalog.
using SecondaryFallbackCatalog = std::function<std::optional<FallbackPrices>(core::Market, std::string_view)>;
void set_secondary_fallback_catalog(SecondaryFallbackCatalog catalog);

// Python fallback quote (paper.py _fallback_quote): watchlist catalog -> secondary catalog -> {100, 120, 80}; prev
// close / change / drawdown computed with emulated Python floats (bit-exact 2-decimal results).
Quote fallback_quote(core::Market market, const std::string& sym, std::int64_t now_utc_ms);
// Python stitch_live_quote_into_kbars (strategy_engine.py SE:13646): update / append today's bar from a fresh RTH
// quote (or an override); never from a stale or snapshot quote.
std::vector<KBar> stitch_live_quote_into_kbars(const std::vector<KBar>& raw_bars, const Quote* quote,
                                               const market::MarketSessionInfo& session, std::int64_t now_utc_ms);
// Exact port of Python _synthetic_kbars (paper.py PP:1325) for q.symbol (seed = sha256(symbol)[:4 bytes]), ending at
// q.price, trading days = the UTC date of now_utc_ms backwards skipping weekends; days < 1 is treated as 1 (every
// Python caller clamps).  Emulated binary64 + correctly rounded sin / cos (market_data_provider_synth.hpp): identical
// 2-decimal OHLC and integer volumes, no binary floating point.
std::vector<KBar> synthetic_kbars(const Quote& q, int days, std::int64_t now_utc_ms);

class MarketDataProvider {
public:
    MarketDataProvider(MdpOptions options, IHttpClient& http, const core::IClock& clock,
                       const market::TwseCalendarRegistry& calendar, storage::KbarStore* history_store = nullptr,
                       market::QuoteBoard* board = nullptr);
    ~MarketDataProvider();
    MarketDataProvider(const MarketDataProvider&) = delete;
    MarketDataProvider& operator=(const MarketDataProvider&) = delete;
    void stop_background_tasks();

    // ---------------------------------------------------------------------------------------------- quotes
    Quote get_raw_quote_no_override(const std::string& symbol);
    Quote get_quote(const std::string& symbol);
    std::optional<std::pair<Quote, std::int64_t>> cached_raw_quote_with_age(const std::string& symbol) const;
    Quote cached_raw_quote_no_override(const std::string& symbol, std::int64_t max_52w_age_ms = 86'400'000) const;
    Quote cached_or_fallback_quote(const std::string& symbol) const;
    std::optional<Quote> latest_yahoo_quote_no_network(const std::string& symbol) const;
    void put_live_quote(const Quote& q);
    // P1-02: expire/evict broker-sourced quotes on disconnect so fallback never serves stale broker cache as fresh.
    void clear_broker_quotes(QuoteSource source);
    void prefetch_quotes(const std::vector<std::string>& symbols);

    // -------------------------------------------------------------------------------------------- overrides
    Quote set_override(const std::string& symbol, core::Px price);  // throws std::logic_error unless allowed
    Quote clear_override(const std::string& symbol);
    std::size_t clear_all_overrides();
    std::map<std::string, core::Px> overrides() const;

    // ------------------------------------------------------------------------------------------------- FX
    core::Px usd_twd_rate() { return yahoo_.usd_twd_rate(); }
    core::Px cached_usd_twd_rate() const { return yahoo_.cached_usd_twd_rate(); }

    // ---------------------------------------------------------------------------------------------- kbars
    KbarsResult get_kbars_with_source(const std::string& symbol, int days = 120, bool allow_synthetic = true,
                                      bool apply_override = true, const std::string& check_date = {});
    KbarsResult get_cached_kbars_no_network(const std::string& symbol, int days = 120) const;
    HistoryResult get_history_kbars_with_source(const std::string& symbol, const std::optional<std::string>& start_date,
                                                std::size_t min_bars = 0, const std::string& check_date = {});
    void set_history_fallbacks(std::vector<NamedFetcher> fallbacks);
    std::vector<SplitEvent> splits(const std::string& symbol) const;

    // ------------------------------------------------------------------- split history (paper.py, audit P0-3)
    // set_split_store: attach the global config DB stock_splits / stock_split_sync tables (merge-only, shared by
    // every account): hydrates every persisted split + sync date now, writes every Yahoo split merge through, and
    // lazily re-reads a symbol whose in-memory sync date is missing / stale (synced by another provider).
    void set_split_store(storage::ConfigDb* store);
    struct SplitCheck {
        core::Ratio factor = core::Ratio::from_units(1);
        bool verified{true};
    };
    // get_split_factor_checked: product of the splits dated (since, until] ("" until = every later split).  NOT
    // verified when since is empty, or when since < min(until, required) and the split sync date does not reach
    // min(until, required) - unless require_verified is false.  required "" = the effective market date.
    SplitCheck split_factor_checked(const std::string& symbol, const std::string& since, const std::string& required,
                                    const std::string& until, bool require_verified);
    [[nodiscard]] std::string split_sync_date(const std::string& symbol) const;
    // ensure_splits_synced_bounded (force) / schedule_background_split_sync (!force: skipped when the sync date
    // already reaches `required` (+ a cached Yahoo quote when need_quote_cache), during a Yahoo cooldown, or
    // within 60 s of the previous attempt for that symbol).  Synchronous Yahoo quote fetches; no-op offline.
    void sync_splits(const std::vector<std::string>& symbols, const std::string& required, bool force, bool need_quote_cache);
    [[nodiscard]] bool enable_live() const noexcept { return opt_.enable_live; }

    [[nodiscard]] std::string effective_market_date() const;
    [[nodiscard]] bool quiet_now() const;
    [[nodiscard]] std::int64_t long_history_network_fetches() const;
    [[nodiscard]] std::int64_t long_history_cache_hits() const;
    [[nodiscard]] core::Market market() const noexcept { return opt_.market; }
    [[nodiscard]] bool allow_overrides() const noexcept { return opt_.allow_overrides; }
    YahooClient& yahoo() noexcept { return yahoo_; }

private:
    struct Cached {
        Quote q;
        std::int64_t wall_ms{0};
    };
    struct LongEntry {
        std::vector<KBar> bars;
        storage::KbarMeta meta;
    };
    struct BgSplitTask {
        std::string sym;
        std::string required;
        std::string effective_today;
    };
    static std::string norm(const std::string& s);
    Quote apply_override(const std::string& sym, const Quote& base) const;
    void cache_live(const Quote& q);
    void merge_splits(const std::string& sym, const std::vector<SplitEvent>& incoming, const std::string& sync_date);
    void persist_splits(const std::string& sym);  // write-through when the state differs from the DB (no mutex_ held)
    void lazy_load_splits(const std::string& sym, const std::string& target);
    void run_one_split_fetch(const std::string& sym, const std::string& req, const std::string& eff, bool force,
                             const std::atomic<bool>* cancel_flag);
    void bg_split_loop();
    std::optional<LongEntry> load_long(const std::string& sym);
    std::string latest_known_split(const std::string& sym) const;
    std::pair<std::vector<KBar>, HistoryResult> long_history(const std::string& sym, const std::vector<KBar>& recent,
                                                             const std::string& eff_today);
    std::mutex& symbol_mutex(const std::string& sym);

    MdpOptions opt_;
    const core::IClock& clock_;
    const market::TwseCalendarRegistry& calendar_;
    storage::KbarStore* store_;
    market::QuoteBoard* board_;
    YahooClient yahoo_;
    std::vector<NamedFetcher> fallbacks_;
    mutable std::mutex mutex_;
    std::map<std::string, Cached> quote_cache_;
    std::map<std::string, Cached> last_live_;
    std::map<std::string, Cached> last_yahoo_;
    std::map<std::string, core::Px> overrides_;
    std::map<std::string, std::pair<std::int64_t, std::vector<KBar>>> kbar_cache_;  // wall ms, last 450 bars
    std::map<std::string, std::vector<SplitEvent>> split_cache_;
    std::map<std::string, std::string> split_sync_;
    std::map<std::string, std::int64_t> split_last_check_mono_;
    storage::ConfigDb* split_store_{nullptr};
    std::map<std::string, std::pair<std::vector<SplitEvent>, std::string>> persisted_split_state_;
    std::map<std::string, std::int64_t> split_bg_last_mono_;
    std::map<std::string, LongEntry> long_cache_;
    std::map<std::string, std::int64_t> long_fail_until_mono_;
    std::map<std::string, std::unique_ptr<std::mutex>> sym_mutex_;
    std::int64_t long_fetches_{0};
    std::int64_t long_hits_{0};
    std::mutex bg_mu_;
    std::condition_variable bg_cv_;
    std::deque<BgSplitTask> bg_queue_;
    std::set<std::string> bg_queued_syms_;
    std::atomic<bool> bg_stop_{false};
    std::thread bg_thread_;
};

}  // namespace gt::feeds
