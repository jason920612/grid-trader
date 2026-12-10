// GridTrader route C - coalesced real-time WebSocket quote broadcaster (see quote_push_hub.hpp).
#include "api/quote_push_hub.hpp"

#include "api/dashboard_live.hpp"
#include "core/civil_time.hpp"

#include <algorithm>
#include <chrono>
#include <optional>
#include <utility>

namespace gt::api {
namespace {

constexpr std::int64_t kMaxFutureSkewMs = 60'000;

std::optional<bool> stream_tier_live(core::BrokerType account) noexcept {
    switch (account) {
        case core::BrokerType::ShioajiLive:
        case core::BrokerType::ShioajiTwLive:
            return true;
        case core::BrokerType::ShioajiSim:
        case core::BrokerType::ShioajiTwSim:
            return false;
        case core::BrokerType::Paper:
        case core::BrokerType::PaperTw:
        case core::BrokerType::Ibkr:
            return std::nullopt;
    }
    return std::nullopt;
}

std::string market_wire(core::Market m) {
    switch (m) {
        case core::Market::US: return "US";
        case core::Market::TW: return "TW";
    }
    return "US";
}

}  // namespace

QuotePushHub::QuotePushHub(std::int64_t flush_interval_ms)
    : flush_interval_ms_(std::clamp<std::int64_t>(flush_interval_ms, 10, 5'000)) {}

QuotePushHub::~QuotePushHub() { stop(); }

QuotePushHub::DedupKey QuotePushHub::make_key(const feeds::Quote& q) noexcept {
    DedupKey k;
    k.price = q.price;
    k.prev_close = q.prev_close;
    k.change_pct = q.change_pct;
    k.high_52w = q.high_52w;
    k.low_52w = q.low_52w;
    k.drawdown_pct = q.drawdown_pct;
    k.extended_price = q.extended_price;
    k.extended_change_pct = q.extended_change_pct;
    k.extended_session = q.extended_session;
    k.source = q.source;
    k.is_stale = q.is_stale;
    k.is_halted = q.is_halted;
    k.rth_session_ready = q.rth_session_ready;
    k.high_52w_is_live = q.high_52w_is_live;
    return k;
}

void QuotePushHub::start(Callbacks callbacks) {
    const std::lock_guard<std::mutex> lock(mu_);
    if (started_ || stopped_) return;
    cb_ = std::move(callbacks);
    started_ = true;
    thread_ = std::thread([this] { loop(); });
}

void QuotePushHub::stop() {
    std::thread to_join;
    {
        const std::lock_guard<std::mutex> lock(mu_);
        stopped_ = true;
        pending_.clear();
        cb_ = {};
        if (thread_.joinable()) to_join = std::move(thread_);
    }
    cv_.notify_all();
    if (to_join.joinable()) to_join.join();
}

void QuotePushHub::on_quote(core::BrokerType account, const feeds::Quote& quote) {
    if (quote.symbol.empty() || !quote.price.is_positive() || quote.is_override) return;
    const auto live_tier = stream_tier_live(account);
    if (!live_tier) return;
    received_.fetch_add(1, std::memory_order_relaxed);
    const StreamKey sk{core::market_of(account), *live_tier};
    const DedupKey key = make_key(quote);
    bool notify = false;
    {
        const std::lock_guard<std::mutex> lock(mu_);
        if (stopped_ || !started_) return;
        std::int64_t eff_ts = quote.ts_utc_ms;
        if (cb_.now_utc_ms) {
            const std::int64_t now_ms = cb_.now_utc_ms();
            // Audit P3: clamp malformed future timestamps so one bad tick cannot permanently wedge a symbol.
            if (now_ms > 0 && eff_ts > now_ms + kMaxFutureSkewMs) eff_ts = now_ms;
        }
        auto& seen_map = last_seen_[sk];
        if (const auto it = seen_map.find(quote.symbol); it != seen_map.end()) {
            const LastSeen& prev = it->second;
            if (eff_ts < prev.ts_utc_ms) {
                deduped_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (prev.visual == key) {
                it->second.ts_utc_ms = std::max(prev.ts_utc_ms, eff_ts);
                deduped_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            it->second = LastSeen{key, eff_ts};
        } else {
            seen_map.emplace(quote.symbol, LastSeen{key, eff_ts});
        }
        const bool was_empty = pending_.empty();
        pending_[sk][quote.symbol] = quote;
        notify = was_empty;
    }
    if (notify) cv_.notify_one();
}

QuotePushStats QuotePushHub::stats() const noexcept {
    QuotePushStats s;
    s.quotes_received = received_.load(std::memory_order_relaxed);
    s.quotes_deduped = deduped_.load(std::memory_order_relaxed);
    s.batches_sent = batches_sent_.load(std::memory_order_relaxed);
    s.quotes_sent = quotes_sent_.load(std::memory_order_relaxed);
    return s;
}

void QuotePushHub::loop() {
    for (;;) {
        std::map<StreamKey, std::map<std::string, feeds::Quote>> batch;
        Callbacks cb_copy;
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [this] { return stopped_ || !pending_.empty(); });
            if (stopped_) return;
            // Coalesce rapid bursts (e.g. peak US open) into one compact WebSocket frame per interval.
            cv_.wait_for(lock, std::chrono::milliseconds(flush_interval_ms_), [this] { return stopped_; });
            if (stopped_) return;
            batch.swap(pending_);
            cb_copy = cb_;
        }
        const std::int64_t now_ms = cb_copy.now_utc_ms ? cb_copy.now_utc_ms() : 0;
        const std::string ts_iso = now_ms > 0 ? core::format_iso_utc(now_ms) : std::string();
        for (const auto& [sk, quotes] : batch) {
            if (quotes.empty()) continue;
            const core::Market market = sk.first;
            const bool is_live = sk.second;
            if (cb_copy.invalidate_stream) {
                try {
                    cb_copy.invalidate_stream(market, is_live);
                } catch (...) {
                }
            }
            const bool clients = !cb_copy.has_clients || cb_copy.has_clients();
            if (!clients || !cb_copy.send) continue;
            Json arr = Json::array();
            for (const auto& [sym, q] : quotes) {
                (void)sym;
                arr.push_back(quote_json(q));
            }
            Json msg = Json::object();
            msg["type"] = "quotes";
            msg["market"] = market_wire(market);
            msg["tier"] = is_live ? "live" : "sim";
            if (!ts_iso.empty()) msg["ts"] = ts_iso;
            msg["quotes"] = std::move(arr);
            try {
                cb_copy.send(msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
                batches_sent_.fetch_add(1, std::memory_order_relaxed);
                quotes_sent_.fetch_add(static_cast<std::uint64_t>(quotes.size()), std::memory_order_relaxed);
            } catch (...) {
            }
        }
    }
}

}  // namespace gt::api
