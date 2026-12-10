// GridTrader route C - M4-B / Phase 2 shared per-market watchlist.
//
//   catalog   the built-in WATCHLIST_CATALOG (US accounts) / TW_WATCHLIST_CATALOG (TW accounts): a TW account never lists
//             a US ticker and a US account never a TW code (Phase 20).
//   sync      when ConfigDb is attached, user additions / removals persist per-market under "shared_watchlist:US" or
//             "shared_watchlist:TW" so all accounts of the same market stay in sync automatically; isolated tests without
//             ConfigDb fall back cleanly to the account ledger's kv `watchlist`.
//   quotes    rows carry the CACHED quote only (zero broker snapshots, zero network: browsing never burns quota);
//             an unusable / missing quote is flagged quote_unavailable.
#pragma once

#include "engine/engine_context.hpp"
#include "market/feeds/feed_types.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

inline constexpr const char* kWatchlistKv = "watchlist";
inline constexpr const char* kSharedWatchlistUsKv = "shared_watchlist:US";
inline constexpr const char* kSharedWatchlistTwKv = "shared_watchlist:TW";
inline constexpr std::size_t kMaxWatchlistSymbols = 120;

[[nodiscard]] inline const char* shared_watchlist_kv_key(core::Market m) noexcept {
    return m == core::Market::TW ? kSharedWatchlistTwKv : kSharedWatchlistUsKv;
}

struct WatchlistEntry {
    std::string symbol;
    std::string name_zh;
    std::string note;
    std::string added_at;
    bool builtin{false};
    std::string sector;
    std::string category;
};

struct WatchlistAddItem {
    std::string symbol;
    std::string name_zh;
    std::string note;
    std::string sector;
    std::string category;
};

std::vector<WatchlistEntry> watchlist_entries(EngineContext& ctx);
std::vector<std::string> watchlist_symbols(EngineContext& ctx);
std::vector<WatchlistEntry> watchlist_add_batch(EngineContext& ctx, const std::vector<WatchlistAddItem>& items);
WatchlistEntry watchlist_add(EngineContext& ctx, const std::string& symbol, const std::string& name_zh = {},
                             const std::string& note = {}, const std::string& sector = {}, const std::string& category = {});
bool watchlist_remove(EngineContext& ctx, const std::string& symbol);
// Rows with cached quotes (no network).
Json watchlist_json(EngineContext& ctx);

}  // namespace gt::engine
