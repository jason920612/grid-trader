// GridTrader route C - M5 per-account watcher index (what the eval_mode = event hot path reacts to).
//
//   WatcherSet   immutable, built on the account strand from the ledger and published atomically (WatcherCell, the
//                SnapshotCell scheme): normalized symbol -> reason bitmask
//                  kWatchBot     a single-symbol bot that is not paused (or paused only by the exit-only
//                                auto_reject_cooldown: its protective exits + auto recovery stay quote driven)
//                  kWatchEtfBot  a non-paused custom-ETF bot whose own etf_constituents OR the linked
//                                CustomEtf::constituents contain the symbol
//                  kWatchComp    an active compensation row (status queued or resting_limit, not an ETF basket row)
//                plus the bot ids per symbol (evaluation order = list_bots order) so evaluate_symbol never decodes the
//                whole bots table on a tick, the account market and the facts account_monitored_on_strand needs.
//   freshness    built_at_mutations = EngineContext::mutations() at build time.  AccountActor::after_command() rebuilds
//                it whenever the counter moved (every bot / comp / ETF mutation touches the context) and once on
//                start(); current_watchers() (strand) rebuilds on the spot when the published set is stale, so the
//                strand side is always exact.  The feed-thread side reads the last published set lock-free.
//   filter       an unwatched symbol (or a symbol of the other market's shape) is discarded on the feed thread in O(1),
//                without posting to the strand or touching SQLite.
#pragma once

#include "core/enums.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace gt::engine {

class EngineContext;

inline constexpr std::uint8_t kWatchBot = 1U;
inline constexpr std::uint8_t kWatchEtfBot = 2U;
inline constexpr std::uint8_t kWatchComp = 4U;
inline constexpr std::uint8_t kWatchPositionProtection = 8U;

struct WatcherSet {
    core::Market market{core::Market::US};
    std::uint64_t built_at_mutations{0};
    std::unordered_map<std::string, std::uint8_t> symbols;                     // normalized symbol -> kWatch* bits
    std::unordered_map<std::string, std::vector<std::string>> bots_by_symbol;  // symbol -> bot ids (list order)
    std::size_t total_bots{0};          // every valid bot (paused included): account_monitored_on_strand's bot rule
    std::size_t queued_comps{0};        // compensation rows in status queued: account_monitored_on_strand's comp rule
    std::size_t active_protections{0};  // symbols with active manual position TP/SL/trailing rules

    // 0 = not watched.  `symbol` must already be normalized (brokers publish normalized codes).
    [[nodiscard]] std::uint8_t reasons(const std::string& symbol) const noexcept;
    [[nodiscard]] bool watches(const std::string& symbol) const noexcept { return reasons(symbol) != 0; }
    [[nodiscard]] const std::vector<std::string>* bots_of(const std::string& symbol) const noexcept;
    [[nodiscard]] bool empty() const noexcept { return symbols.empty(); }
};

// Lock-free publication cell (std::atomic<std::shared_ptr> where available, a pointer-copy spin guard otherwise).
class WatcherCell {
public:
    void publish(std::shared_ptr<const WatcherSet> w) noexcept;
    [[nodiscard]] std::shared_ptr<const WatcherSet> load() const noexcept;

private:
#if defined(__cpp_lib_atomic_shared_ptr) && __cpp_lib_atomic_shared_ptr >= 201711L
    std::atomic<std::shared_ptr<const WatcherSet>> ptr_;
#else
    mutable std::atomic_flag guard_ = ATOMIC_FLAG_INIT;
    std::shared_ptr<const WatcherSet> ptr_;
#endif
};

// Upper-case + trimmed; TW also drops a ".TW" / ".TWO" suffix (validate_symbol_for_market's ledger form).
[[nodiscard]] std::string normalize_watch_symbol(core::Market market, std::string_view symbol);
// Cheap market pre-filter on the feed thread: TW codes start with a digit (2330, 0050, 00679B), US tickers never do,
// and the intraday odd-lot board exists on TW only.
[[nodiscard]] bool symbol_shape_matches(core::Market market, std::string_view symbol, core::OrderLot lot) noexcept;

// Strand only.  build: reads the ledger (bots, custom ETFs when an ETF bot exists, active compensation rows).
[[nodiscard]] std::shared_ptr<const WatcherSet> build_watcher_set(EngineContext& ctx);
// Strand only: build + publish into ctx.watchers().
std::shared_ptr<const WatcherSet> refresh_watchers(EngineContext& ctx);
// Strand only: the published set when it matches ctx.mutations(), else refresh_watchers(ctx).
[[nodiscard]] std::shared_ptr<const WatcherSet> current_watchers(EngineContext& ctx);

}  // namespace gt::engine
