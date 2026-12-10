// GridTrader route C - coalesced real-time order book & trade tape hub (see market_book_hub.hpp).
#include "api/market_book_hub.hpp"

#include "core/civil_time.hpp"
#include "core/fixed.hpp"
#include "core/text.hpp"

#include <algorithm>
#include <chrono>

namespace gt::api {
namespace {

namespace codec = storage::codec;

std::optional<bool> stream_tier_live(core::BrokerType account) noexcept {
    switch (account) {
        case core::BrokerType::ShioajiLive:
        case core::BrokerType::ShioajiTwLive: return true;
        case core::BrokerType::ShioajiSim:
        case core::BrokerType::ShioajiTwSim: return false;
        case core::BrokerType::Paper:
        case core::BrokerType::PaperTw:
        case core::BrokerType::Ibkr: return std::nullopt;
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

BookJson px_json(core::Px p) { return codec::raw_to_json(p.raw(), core::Px::kDecimals); }

BookJson levels_json(const std::vector<broker::LiveBookLevel>& src, std::int64_t& total_vol_out) {
    BookJson arr = BookJson::array();
    std::int64_t cum = 0;
    for (const auto& lv : src) {
        if (!lv.price.is_positive()) continue;
        const std::int64_t vol = std::max<std::int64_t>(lv.volume, 0);
        cum += vol;
        BookJson row = BookJson::object();
        row["price"] = px_json(lv.price);
        row["volume"] = vol;
        row["cum_volume"] = cum;
        row["diff_volume"] = lv.diff_volume;
        arr.push_back(std::move(row));
    }
    total_vol_out = cum;
    return arr;
}

}  // namespace

MarketBookHub::MarketBookHub(std::int64_t flush_interval_ms)
    : flush_interval_ms_(std::clamp<std::int64_t>(flush_interval_ms, 20, 5'000)) {}

MarketBookHub::~MarketBookHub() { stop(); }

void MarketBookHub::start(Callbacks callbacks) {
    const std::lock_guard<std::mutex> lock(mu_);
    if (started_ || stopped_) return;
    cb_ = std::move(callbacks);
    started_ = true;
    thread_ = std::thread([this] { loop(); });
}

void MarketBookHub::stop() {
    std::thread to_join;
    {
        const std::lock_guard<std::mutex> lock(mu_);
        stopped_ = true;
        dirty_.clear();
        cb_ = {};
        if (thread_.joinable()) to_join = std::move(thread_);
    }
    cv_.notify_all();
    if (to_join.joinable()) to_join.join();
}

void MarketBookHub::set_focus(core::Market market, bool is_live, const std::string& symbol, bool intraday_odd) {
    const std::string sym = core::text::ascii_upper(core::text::py_strip(symbol));
    if (sym.empty()) return;
    const bool eff_odd = market == core::Market::TW ? intraday_odd : false;
    std::string focus_frame;
    Callbacks cb_copy;
    {
        const std::lock_guard<std::mutex> lock(mu_);
        const StreamKey sk{market, is_live};
        const auto it = focus_.find(sk);
        const bool moved = (it != focus_.end() && (it->second.first != sym || it->second.second != eff_odd));
        focus_[sk] = {sym, eff_odd};
        if (moved && started_ && !stopped_ && cb_.has_clients && cb_.has_clients() && cb_.send) {
            cb_copy = cb_;
            const std::int64_t now_ms = cb_copy.now_utc_ms ? cb_copy.now_utc_ms() : 0;
            BookJson frame = BookJson::object();
            frame["type"] = "orderbook_focus";
            frame["market"] = market_wire(market);
            frame["tier"] = is_live ? "live" : "sim";
            frame["symbol"] = sym;
            frame["lot"] = eff_odd ? "odd" : "common";
            frame["ts"] = now_ms > 0 ? core::format_iso_utc(now_ms) : std::string();
            focus_frame = frame.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        }
    }
    if (!focus_frame.empty() && cb_copy.send) {
        try {
            cb_copy.send(std::move(focus_frame));
        } catch (...) {
        }
    }
}

void MarketBookHub::evict_if_needed_locked() {
    while (slots_.size() > kMaxCachedSlots) {
        auto victim = slots_.end();
        for (auto it = slots_.begin(); it != slots_.end(); ++it) {
            const auto fit = focus_.find(StreamKey{it->first.market, it->first.is_live});
            if (fit != focus_.end() && fit->second.first == it->first.symbol && fit->second.second == it->first.intraday_odd) {
                continue;
            }
            if (victim == slots_.end() || it->second.last_touch_ms < victim->second.last_touch_ms) victim = it;
        }
        if (victim == slots_.end()) break;
        dirty_.erase(victim->first);
        slots_.erase(victim);
    }
}

void MarketBookHub::on_book(core::BrokerType account, const broker::LiveBookEvent& book) {
    if (book.symbol.empty()) return;
    const auto live_tier = stream_tier_live(account);
    if (!live_tier) return;
    books_received_.fetch_add(1, std::memory_order_relaxed);
    const core::Market mkt = core::market_of(account);
    const SlotKey key{mkt, *live_tier, core::text::ascii_upper(book.symbol), mkt == core::Market::TW ? book.intraday_odd : false};
    bool notify = false;
    {
        const std::lock_guard<std::mutex> lock(mu_);
        if (stopped_) return;
        broker::LiveBookEvent clean = book;
        const std::int64_t now_ms = cb_.now_utc_ms ? cb_.now_utc_ms() : 0;
        // P2-04: clamp future-timestamped book events so one bad clock can never lock out the hub.
        if (now_ms > 0 && clean.ts_utc_ms > now_ms + 60'000) {
            clean.ts_utc_ms = now_ms;
            clean.stale = true;
        }
        SlotState& st = slots_[key];
        if (st.book && clean.ts_utc_ms > 0 && st.book->ts_utc_ms > clean.ts_utc_ms) return;
        st.book = std::move(clean);
        st.last_touch_ms = st.book->ts_utc_ms;
        evict_if_needed_locked();
        const auto fit = focus_.find(StreamKey{mkt, *live_tier});
        if (started_ && fit != focus_.end() && fit->second.first == key.symbol && fit->second.second == key.intraday_odd) {
            const bool was_empty = dirty_.empty();
            dirty_[key] = true;
            notify = was_empty;
        }
    }
    if (notify) cv_.notify_one();
}

void MarketBookHub::on_trade(core::BrokerType account, const broker::LiveTradeEvent& trade) {
    if (trade.symbol.empty() || !trade.price.is_positive() || trade.volume <= 0) return;
    const auto live_tier = stream_tier_live(account);
    if (!live_tier) return;
    trades_received_.fetch_add(1, std::memory_order_relaxed);
    const core::Market mkt = core::market_of(account);
    const SlotKey key{mkt, *live_tier, core::text::ascii_upper(trade.symbol),
                      mkt == core::Market::TW ? trade.intraday_odd : false};
    bool notify = false;
    {
        const std::lock_guard<std::mutex> lock(mu_);
        if (stopped_) return;
        broker::LiveTradeEvent clean = trade;
        const std::int64_t now_ms = cb_.now_utc_ms ? cb_.now_utc_ms() : 0;
        if (now_ms > 0 && clean.ts_utc_ms > now_ms + 60'000) clean.ts_utc_ms = now_ms;
        SlotState& st = slots_[key];
        st.trades.push_front(clean);
        while (st.trades.size() > kMaxTrades) st.trades.pop_back();
        if (clean.bid_side_total_vol) st.bid_side_total_vol = clean.bid_side_total_vol;
        if (clean.ask_side_total_vol) st.ask_side_total_vol = clean.ask_side_total_vol;
        st.last_touch_ms = std::max(st.last_touch_ms, clean.ts_utc_ms);
        evict_if_needed_locked();
        const auto fit = focus_.find(StreamKey{mkt, *live_tier});
        if (started_ && fit != focus_.end() && fit->second.first == key.symbol && fit->second.second == key.intraday_odd) {
            const bool was_empty = dirty_.empty();
            dirty_[key] = true;
            notify = was_empty;
        }
    }
    if (notify) cv_.notify_one();
}

BookJson MarketBookHub::render_slot(const SlotKey& key, const SlotState* slot,
                                    const std::optional<broker::LiveBookEvent>& fallback_hint,
                                    const std::optional<feeds::Quote>& quote_hint, bool live_subscribed,
                                    std::int64_t now_utc_ms) {
    const broker::LiveBookEvent* bk = nullptr;
    if (slot != nullptr && slot->book.has_value()) {
        bk = &*slot->book;
    } else if (fallback_hint.has_value() && !key.intraday_odd && fallback_hint->intraday_odd == key.intraday_odd) {
        // P2-03: NEVER serve a common-lot (張) snapshot hint as an intraday odd-lot (股) order book.
        bk = &*fallback_hint;
    }
    BookJson out = BookJson::object();
    out["symbol"] = key.symbol;
    out["market"] = market_wire(key.market);
    out["lot"] = key.intraday_odd ? "odd" : "common";
    out["tier"] = key.is_live ? "live" : "sim";
    out["live_subscribed"] = live_subscribed;
    out["depth_levels"] = bk != nullptr ? static_cast<int>(bk->depth_levels) : (key.market == core::Market::TW ? 5 : 1);
    out["source"] = bk != nullptr ? bk->source : (quote_hint ? std::string("quote_only") : std::string("unavailable"));
    out["stale"] = bk != nullptr ? bk->stale : (quote_hint ? quote_hint->is_stale : true);
    out["session"] = bk != nullptr ? bk->session : std::string();
    const std::int64_t ts_ms = (bk != nullptr && bk->ts_utc_ms > 0)
                                   ? bk->ts_utc_ms
                                   : ((slot != nullptr && !slot->trades.empty() && slot->trades.front().ts_utc_ms > 0)
                                          ? slot->trades.front().ts_utc_ms
                                          : (quote_hint ? quote_hint->ts_utc_ms : now_utc_ms));
    out["updated_at"] = ts_ms > 0 ? core::format_iso_utc(ts_ms) : std::string();

    std::int64_t total_bid = 0, total_ask = 0;
    out["bids"] = bk != nullptr ? levels_json(bk->bids, total_bid) : BookJson::array();
    out["asks"] = bk != nullptr ? levels_json(bk->asks, total_ask) : BookJson::array();
    out["total_bid_vol"] = total_bid;
    out["total_ask_vol"] = total_ask;
    const std::int64_t sum_vol = total_bid + total_ask;
    if (sum_vol > 0) {
        const std::int64_t bid_bp = core::mul_div_or_throw(total_bid, 1000, sum_vol, core::Round::HalfEven);
        out["bid_ratio_pct"] = codec::raw_to_json(bid_bp, 1);
        out["ask_ratio_pct"] = codec::raw_to_json(1000 - bid_bp, 1);
    } else {
        out["bid_ratio_pct"] = nullptr;
        out["ask_ratio_pct"] = nullptr;
    }

    if (bk != nullptr && !bk->bids.empty() && !bk->asks.empty() && bk->bids.front().price.is_positive() &&
        bk->asks.front().price.is_positive()) {
        const core::Px bid1 = bk->bids.front().price;
        const core::Px ask1 = bk->asks.front().price;
        const core::Px spread = ask1 - bid1;
        out["spread"] = px_json(spread);
        const std::int64_t mid2 = bid1.raw() + ask1.raw();
        if (mid2 > 0) {
            const std::int64_t sp_bp = core::mul_div_or_throw(spread.raw(), 20'000, mid2, core::Round::HalfEven);
            out["spread_pct"] = codec::raw_to_json(sp_bp, 2);
        } else {
            out["spread_pct"] = nullptr;
        }
    } else {
        out["spread"] = nullptr;
        out["spread_pct"] = nullptr;
    }

    if (slot != nullptr && slot->bid_side_total_vol) out["bid_side_total_vol"] = *slot->bid_side_total_vol;
    else out["bid_side_total_vol"] = nullptr;
    if (slot != nullptr && slot->ask_side_total_vol) out["ask_side_total_vol"] = *slot->ask_side_total_vol;
    else out["ask_side_total_vol"] = nullptr;

    if (slot != nullptr && !slot->trades.empty()) {
        out["last_price"] = px_json(slot->trades.front().price);
    } else if (quote_hint && quote_hint->price.is_positive()) {
        out["last_price"] = px_json(quote_hint->price);
    } else {
        out["last_price"] = nullptr;
    }
    if (quote_hint) out["change_pct"] = codec::raw_to_json(quote_hint->change_pct.raw(), core::Ratio::kDecimals);
    else out["change_pct"] = nullptr;

    BookJson trs = BookJson::array();
    if (slot != nullptr) {
        for (const auto& t : slot->trades) {
            BookJson row = BookJson::object();
            row["price"] = px_json(t.price);
            row["volume"] = t.volume;
            row["tick_type"] = static_cast<int>(t.tick_type);
            row["ts"] = t.ts_utc_ms > 0 ? core::format_iso_utc(t.ts_utc_ms) : std::string();
            trs.push_back(std::move(row));
        }
    }
    out["trades"] = std::move(trs);
    return out;
}

BookJson MarketBookHub::snapshot_json(core::Market market, bool is_live, const std::string& symbol, bool intraday_odd,
                                      const std::optional<broker::LiveBookEvent>& fallback_hint,
                                      const std::optional<feeds::Quote>& quote_hint, bool live_subscribed,
                                      std::int64_t now_utc_ms) const {
    const SlotKey key{market, is_live, core::text::ascii_upper(core::text::py_strip(symbol)),
                      market == core::Market::TW ? intraday_odd : false};
    const std::lock_guard<std::mutex> lock(mu_);
    const auto it = slots_.find(key);
    return render_slot(key, it == slots_.end() ? nullptr : &it->second, fallback_hint, quote_hint, live_subscribed, now_utc_ms);
}

void MarketBookHub::loop() {
    for (;;) {
        std::vector<std::pair<SlotKey, BookJson>> frames;
        Callbacks cb_copy;
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [this] { return stopped_ || !dirty_.empty(); });
            if (stopped_) return;
            cv_.wait_for(lock, std::chrono::milliseconds(flush_interval_ms_), [this] { return stopped_; });
            if (stopped_) return;
            std::map<SlotKey, bool> batch;
            batch.swap(dirty_);
            cb_copy = cb_;
            const bool clients = cb_copy.has_clients && cb_copy.has_clients();
            if (clients && cb_copy.send) {
                const std::int64_t now_ms = cb_copy.now_utc_ms ? cb_copy.now_utc_ms() : 0;
                for (const auto& [key, _] : batch) {
                    const auto fit = focus_.find(StreamKey{key.market, key.is_live});
                    if (fit == focus_.end() || fit->second.first != key.symbol || fit->second.second != key.intraday_odd) continue;
                    const auto it = slots_.find(key);
                    if (it == slots_.end()) continue;
                    frames.emplace_back(key, render_slot(key, &it->second, std::nullopt, std::nullopt, true, now_ms));
                }
            }
        }
        if (frames.empty() || !cb_copy.send) continue;
        const std::int64_t now_ms = cb_copy.now_utc_ms ? cb_copy.now_utc_ms() : 0;
        const std::string ts_iso = now_ms > 0 ? core::format_iso_utc(now_ms) : std::string();
        for (auto& [key, body] : frames) {
            BookJson frame = BookJson::object();
            frame["type"] = "orderbook";
            frame["market"] = market_wire(key.market);
            frame["tier"] = key.is_live ? "live" : "sim";
            frame["symbol"] = key.symbol;
            frame["lot"] = key.intraday_odd ? "odd" : "common";
            frame["ts"] = ts_iso;
            frame["orderbook"] = std::move(body);
            try {
                cb_copy.send(frame.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
                frames_sent_.fetch_add(1, std::memory_order_relaxed);
            } catch (...) {
            }
        }
    }
}

}  // namespace gt::api
