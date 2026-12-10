// GridTrader route C - coalesced real-time WebSocket quote broadcaster (see quote_push_hub.cpp).
//
// Receives accepted live/sim stream ticks from ShioajiUSBroker / ShioajiTWBroker (AFTER the broker mutex is released),
// isolates live and sim tiers cleanly per (market, tier), deduplicates identical consecutive quotes per symbol,
// coalesces bursts within a short flush window (default 250 ms), invalidates DashboardCache for the affected
// account tier, and broadcasts ONE compact {"type":"quotes","market":"US"|"TW","tier":"live"|"sim","ts":"...","quotes":[...]}
// WebSocket frame when at least one WS client is open.
//
// Thread safety & shutdown:
//   - on_quote() is lock-bounded and never blocks on I/O or JSON serialization.
//   - stop() sets stopped_, clears all external callbacks under mu_, wakes and joins the flusher thread BEFORE
//     HttpServer::stop() and AccountManager::shutdown(), so late ticks during teardown return immediately (no UAF).
#pragma once

#include "core/enums.hpp"
#include "market/feeds/feed_types.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace gt::api {

struct QuotePushStats {
    std::uint64_t quotes_received{0};
    std::uint64_t quotes_deduped{0};
    std::uint64_t batches_sent{0};
    std::uint64_t quotes_sent{0};
};

class QuotePushHub {
public:
    using HasClientsFn = std::function<bool()>;
    using SendFn = std::function<void(std::string)>;
    using InvalidateFn = std::function<void(core::Market, bool is_live)>;
    using NowUtcMsFn = std::function<std::int64_t()>;

    struct Callbacks {
        HasClientsFn has_clients;
        SendFn send;
        InvalidateFn invalidate_stream;
        NowUtcMsFn now_utc_ms;
    };

    explicit QuotePushHub(std::int64_t flush_interval_ms = 250);
    ~QuotePushHub();
    QuotePushHub(const QuotePushHub&) = delete;
    QuotePushHub& operator=(const QuotePushHub&) = delete;

    void start(Callbacks callbacks);
    void stop();

    // Thread-safe: called from broker feed threads AFTER releasing broker mutex_.
    void on_quote(core::BrokerType account, const feeds::Quote& quote);

    [[nodiscard]] QuotePushStats stats() const noexcept;

private:
    using StreamKey = std::pair<core::Market, bool>;  // (market, is_live_tier)

    struct DedupKey {
        core::Px price;
        core::Px prev_close;
        core::Ratio change_pct;
        core::Px high_52w;
        core::Px low_52w;
        core::Ratio drawdown_pct;
        std::optional<core::Px> extended_price;
        std::optional<core::Ratio> extended_change_pct;
        feeds::ExtendedSession extended_session{feeds::ExtendedSession::None};
        feeds::QuoteSource source{feeds::QuoteSource::Snapshot};
        bool is_stale{false};
        bool is_halted{false};
        bool rth_session_ready{false};
        bool high_52w_is_live{false};
        bool operator==(const DedupKey&) const = default;
    };

    struct LastSeen {
        DedupKey visual;
        std::int64_t ts_utc_ms{0};
    };

    static DedupKey make_key(const feeds::Quote& q) noexcept;
    void loop();

    std::int64_t flush_interval_ms_{250};
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool started_{false};
    bool stopped_{false};
    Callbacks cb_;
    std::map<StreamKey, std::map<std::string, LastSeen>> last_seen_;
    std::map<StreamKey, std::map<std::string, feeds::Quote>> pending_;
    std::thread thread_;
    std::atomic<std::uint64_t> received_{0};
    std::atomic<std::uint64_t> deduped_{0};
    std::atomic<std::uint64_t> batches_sent_{0};
    std::atomic<std::uint64_t> quotes_sent_{0};
};

}  // namespace gt::api
