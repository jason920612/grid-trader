// GridTrader route C - Shioaji quote-quota bookkeeping (backend/brokers/shioaji_quota.py ShioajiQuotaMixin).
//
//   counters      snapshot_requests (+1) / snapshot_symbols_requested (+n) per broker snapshots() attempt (counted
//                 BEFORE the RPC: failures count), free_quote_requests (+1 per MIS batch / Yahoo browse read),
//                 browse_cache_hits, quiet_hold_hits.  Never reset.
//   single flight one lock per symbol: concurrent get_quote() callers coalesce on one snapshot (followers re-check the
//                 cache inside the lock; no negative caching).
//   quiet hold    while the market is price-frozen (weekend / holiday / after the close / before 08:30 TW) a cached
//                 broker quote fetched inside the SAME frozen window and already reflecting the latest session is held
//                 indefinitely (TTL 1e9 s) -> zero snapshot calls on a closed market.
//   MIS browse    TW only: TWSE MIS batch for browse quotes, 10 s per-symbol cache, 60 s global back-off after an empty
//                 answer, 52W fields enriched from the cached Yahoo quote.  Never used for orders (display only).
#pragma once

#include "broker/broker_types.hpp"
#include "core/clock.hpp"
#include "market/calendar_twse.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "market/feeds/twse_mis.hpp"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace gt::broker {

inline constexpr std::int64_t kQuietHoldTtlMs = 1'000'000'000LL * 1000;

class ShioajiQuota {
public:
    ShioajiQuota(core::Market market, const core::IClock& clock, const market::TwseCalendarRegistry& calendar);

    void record_snapshot_call(std::int64_t symbols);
    void record_free_quote_request();
    void record_browse_hit();
    void record_quiet_hold_hit();
    [[nodiscard]] QuotaStats stats() const;

    [[nodiscard]] std::string quiet_key() const;
    [[nodiscard]] std::string quiet_key_at(std::int64_t utc_ms) const;
    // _quiet_hold_valid(cached quote, cache age)
    [[nodiscard]] bool quiet_hold_valid(const feeds::Quote& q, std::int64_t cache_age_ms) const;
    std::mutex& single_flight(const std::string& symbol);

    // TW browse path: MIS batch (display only) with 10 s cache / 60 s back-off; enriched from `md`'s Yahoo cache.
    std::map<std::string, feeds::Quote> fetch_mis_batch(feeds::TwseMisClient& mis, feeds::MarketDataProvider& md,
                                                        const std::vector<std::string>& symbols,
                                                        const std::function<bool(const std::string&)>& is_otc);

private:
    core::Market market_;
    const core::IClock& clock_;
    const market::TwseCalendarRegistry& calendar_;
    mutable std::mutex mutex_;
    QuotaStats stats_;
    std::map<std::string, std::unique_ptr<std::mutex>> flights_;
    std::map<std::string, std::pair<std::int64_t, feeds::Quote>> mis_cache_;  // mono ms
    std::int64_t mis_fail_until_mono_{0};
};

}  // namespace gt::broker
