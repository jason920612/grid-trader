// GridTrader route C - M4-B K-bar retrieval (strategy_engine.py _load_symbol_kbars / get_symbol_kbars_payload).
//
//   recent    days <= 450: the broker's daily bars (paper: synthetic fallback allowed; live: never synthetic, never the
//             price override), split-checked against the effective market date.
//   long      days > 450: the MarketDataProvider long history (persistent KbarStore market_kbar_cache.sqlite3 + Yahoo
//             period1=0 + FinMind / Stooq that must agree with recent Yahoo closes); when every source failed the
//             persisted KbarStore series is served as is (source "cache").
//   live bar  today's bar is updated / appended from a fresh regular-session quote (stitch_live_quote_into_kbars) -
//             never from a stale or snapshot quote; the quote is the browse quote (streaming cache first, no snapshot).
#pragma once

#include "core/civil_time.hpp"
#include "engine/engine_context.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "market/session_tw.hpp"
#include "storage/kbar_store.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gt::engine {

struct KbarsPayload {
    std::string symbol;
    std::vector<storage::KBar> bars;
    std::string data_source;     // yahoo | simulated | broker | finmind | stooq | cache | unavailable
    std::string history_source;
    bool cache_hit{false};
    bool live_stitched{false};
    std::optional<feeds::Quote> quote;
    [[nodiscard]] Json to_json() const;
};

// Thread-safe / off-strand core used directly by GET /api/market/kbars/{symbol} for live/sim brokers.
KbarsPayload load_symbol_kbars(broker::IBroker& broker, core::Market market, bool paper,
                               const market::MarketSessionInfo& session, std::int64_t now_ms,
                               feeds::MarketDataProvider* md, storage::KbarStore* store,
                               const std::string& symbol, int days = 120,
                               const std::optional<std::string>& range_key = std::nullopt);

KbarsPayload load_symbol_kbars(EngineContext& ctx, feeds::MarketDataProvider* md, storage::KbarStore* store,
                               const std::string& symbol, int days = 120,
                               const std::optional<std::string>& range_key = std::nullopt);

}  // namespace gt::engine
