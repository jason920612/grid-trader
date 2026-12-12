// GridTrader route C - M4-C2 live inputs of GET /api/dashboard (strategy_engine.get_dashboard_snapshot), collected
// ON THE ACCOUNT STRAND from the engine (broker status, quotes, reservations, the last reconciliation, cash-gate
// state, price overrides, the overlaid market session) and rendered by dto::dashboard (dto_dashboard.cpp).
//
//   quotes   per held / bot symbol: the display quote (broker.get_quote) and the valuation quote of
//            _resolve_valuation_quote (paper: the fetched quote; live / sim: the cached stream quote first, then the
//            fetched one, never a placeholder / override) + valuation_stale (stale flag or cache age > 900 s).
//   cache    DashboardCache keeps the last rendered body per account keyed by the actor snapshot version: a GET
//            whose snapshot version is unchanged and whose body is younger than the TTL (2 s: quotes move) is served
//            lock-free without touching the strand; otherwise it is re-rendered fresh on the strand.
// Also: quote_json (models.Quote dump) and broker_status_json (BrokerConnectionStatus.__dict__, Python field order).
#pragma once

#include "broker/broker_types.hpp"
#include "engine/engine_context.hpp"
#include "market/feeds/feed_types.hpp"
#include "market/session_info.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace gt::storage {
class DataStore;
}

namespace gt::api {

using Json = nlohmann::ordered_json;

struct LiveQuote {
    std::optional<feeds::Quote> display;    // broker.get_quote(symbol); nullopt when the broker threw
    std::optional<feeds::Quote> valuation;  // _resolve_valuation_quote
    bool valuation_stale{false};
};

struct DashboardLive {
    Json broker = Json::object();
    bool paper_broker{true};
    bool supports_live_balance_check{false};
    std::map<std::string, LiveQuote> quotes;
    std::map<std::string, Json> etf_items;  // custom ETF id -> engine etf::enrich_custom_etf
    std::map<std::string, Json> etf_bots;   // bot id -> _enrich_etf_bot row
    Json reconciliation;                    // last reconcile_positions() report (null = the default)
    core::Money staged_buy_reserved;        // _get_buy_reservations(read_only=True)
    core::Money unconfirmed_buy_reserved;
    core::Px usd_twd_rate;
    bool kill_latched{false};
    bool cash_block_active{false};
    bool reservation_degraded{false};
    std::string cash_block_reason;
    std::optional<core::Money> broker_available;
    std::optional<core::Money> effective_free;  // nullopt = the local free cash
    Json price_overrides = Json::object();
    market::MarketSessionInfo session;
    bool has_session{false};
};

DashboardLive collect_dashboard_live(engine::EngineContext& ctx, feeds::MarketDataProvider* md);

Json quote_json(const feeds::Quote& q);
Json broker_status_json(const broker::BrokerConnectionStatus& st);

class DashboardCache {
public:
    explicit DashboardCache(std::int64_t ttl_ms = 2'000) : ttl_ms_(ttl_ms) {}
    std::optional<Json> get(core::BrokerType a, std::uint64_t version, std::int64_t mono_now) const;
    std::optional<Json> get_stale(core::BrokerType a, std::uint64_t version, std::int64_t mono_now,
                                  std::int64_t max_age_ms = 120'000) const;
    void put(core::BrokerType a, std::uint64_t version, std::int64_t mono_now, const Json& body);
    std::optional<Json> get_watchlist(core::BrokerType a, std::int64_t mono_now, std::int64_t max_age_ms = 2'000,
                                      bool allow_quote_stale = false) const;
    void put_watchlist(core::BrokerType a, std::int64_t mono_now, const Json& body);
    bool try_claim_watchlist_warm(core::BrokerType a, std::int64_t mono_now, std::int64_t cooldown_ms = 2'000);
    // Streaming quote ticks mark fresh caches dirty without wiping same-version busy-strand fallbacks.
    void invalidate_quotes(core::BrokerType a);
    void invalidate(core::BrokerType a);
    void invalidate_all();

private:
    struct Entry {
        std::uint64_t version{0};
        std::int64_t at_mono{0};
        bool quote_fresh{true};
        std::shared_ptr<const Json> body;
    };
    std::int64_t ttl_ms_;
    mutable std::mutex mu_;
    std::map<core::BrokerType, Entry> entries_;
    std::map<core::BrokerType, Entry> wl_entries_;
    std::map<core::BrokerType, std::int64_t> wl_warm_at_;
};

// Off-strand quote/sparkline warmup and cache-only fallback for GET /api/watchlist so live trading strands never block.
void warm_live_watchlist_off_strand(storage::DataStore& store, core::BrokerType a, broker::IBroker* br,
                                    feeds::MarketDataProvider* md, const core::IClock& clock);
Json watchlist_cached_fallback(storage::DataStore& store, core::BrokerType a, broker::IBroker* br,
                               feeds::MarketDataProvider* md);

}  // namespace gt::api
