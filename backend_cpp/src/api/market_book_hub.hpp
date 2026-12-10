// GridTrader route C - coalesced real-time order book & trade tape hub (see market_book_hub.cpp).
//
// Receives live/sim stream BidAsk and Tick trade events from ShioajiTWBroker (5-level L2 common + intraday odd-lot)
// and ShioajiUSBroker (1-level L1 BBO + trades with bid/ask side totals), isolates live and sim tiers cleanly per
// (market, is_live), retains the latest book + 40-print tape ring buffer per focused symbol, and coalesces bursts
// into compact {"type":"orderbook",...} WebSocket frames (default 200 ms) ONLY for focused symbols when clients exist.
#pragma once

#include "broker/broker_types.hpp"
#include "core/enums.hpp"
#include "market/feeds/feed_types.hpp"
#include "storage/codec_common.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace gt::api {

using BookJson = storage::codec::Json;

class MarketBookHub {
public:
    using HasClientsFn = std::function<bool()>;
    using SendFn = std::function<void(std::string)>;
    using NowUtcMsFn = std::function<std::int64_t()>;

    struct Callbacks {
        HasClientsFn has_clients;
        SendFn send;
        NowUtcMsFn now_utc_ms;
    };

    static constexpr std::size_t kMaxTrades = 40;
    static constexpr std::size_t kMaxCachedSlots = 64;

    explicit MarketBookHub(std::int64_t flush_interval_ms = 200);
    ~MarketBookHub();
    MarketBookHub(const MarketBookHub&) = delete;
    MarketBookHub& operator=(const MarketBookHub&) = delete;

    void start(Callbacks callbacks);
    void stop();

    // Thread-safe: called from broker feed threads AFTER releasing broker mutex_.
    void on_book(core::BrokerType account, const broker::LiveBookEvent& book);
    void on_trade(core::BrokerType account, const broker::LiveTradeEvent& trade);

    // Records which (symbol, intraday_odd) the UI is actively viewing for this (market, tier).
    void set_focus(core::Market market, bool is_live, const std::string& symbol, bool intraday_odd);

    // Renders the latest order book + recent 40 trades JSON DTO for REST or WebSocket push.
    BookJson snapshot_json(core::Market market, bool is_live, const std::string& symbol, bool intraday_odd,
                           const std::optional<broker::LiveBookEvent>& fallback_hint,
                           const std::optional<feeds::Quote>& quote_hint, bool live_subscribed,
                           std::int64_t now_utc_ms) const;

    [[nodiscard]] std::uint64_t books_received() const noexcept { return books_received_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t trades_received() const noexcept { return trades_received_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t frames_sent() const noexcept { return frames_sent_.load(std::memory_order_relaxed); }

private:
    using StreamKey = std::pair<core::Market, bool>;  // (market, is_live_tier)
    struct SlotKey {
        core::Market market{core::Market::US};
        bool is_live{true};
        std::string symbol;
        bool intraday_odd{false};
        auto operator<=>(const SlotKey&) const = default;
    };
    struct SlotState {
        std::optional<broker::LiveBookEvent> book;
        std::deque<broker::LiveTradeEvent> trades;
        std::optional<std::int64_t> bid_side_total_vol;
        std::optional<std::int64_t> ask_side_total_vol;
        std::int64_t last_touch_ms{0};
    };

    static BookJson render_slot(const SlotKey& key, const SlotState* slot,
                                const std::optional<broker::LiveBookEvent>& fallback_hint,
                                const std::optional<feeds::Quote>& quote_hint, bool live_subscribed,
                                std::int64_t now_utc_ms);
    void evict_if_needed_locked();
    void loop();

    std::int64_t flush_interval_ms_{200};
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool started_{false};
    bool stopped_{false};
    Callbacks cb_;
    std::map<StreamKey, std::pair<std::string, bool>> focus_;
    std::map<SlotKey, SlotState> slots_;
    std::map<SlotKey, bool> dirty_;
    std::thread thread_;
    std::atomic<std::uint64_t> books_received_{0};
    std::atomic<std::uint64_t> trades_received_{0};
    std::atomic<std::uint64_t> frames_sent_{0};
};

}  // namespace gt::api
