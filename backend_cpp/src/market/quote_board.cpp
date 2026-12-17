// GridTrader route C - seqlock quote board (see quote_board.hpp).
#include "market/quote_board.hpp"

#include <algorithm>
#include <thread>

namespace gt::market {
namespace {

// M5: the listener the current thread is running (a listener may remove itself without waiting for itself).
thread_local const void* tls_invoking_listener = nullptr;

enum Field : std::size_t {
    kHasTrade, kLast, kLastVolume, kOpen, kHigh, kLow, kTradeTs, kHasBook, kBookTs, kHasSnap, kSnapPx, kSnapTs, kVersion,
    kBidPx0, kBidVol0 = kBidPx0 + kBookDepth, kAskPx0 = kBidVol0 + kBookDepth, kAskVol0 = kAskPx0 + kBookDepth,
    kFieldCount = kAskVol0 + kBookDepth
};

std::string key_of(const core::Symbol& symbol, core::OrderLot lot) {
    std::string k = symbol.value();
    k.push_back('\x1f');
    k += core::to_string(lot);
    return k;
}

}  // namespace

struct QuoteBoard::Slot {
    std::mutex writer;
    std::atomic<std::uint64_t> seq{0};
    std::array<std::atomic<std::int64_t>, kFieldCount> f{};

    // `ok` sees the current fields under the writer lock (ordering guard); false -> nothing is written.
    template <class Ok, class Fn>
    bool write_if(Ok&& ok, Fn&& fn) {
        const std::lock_guard<std::mutex> lock(writer);
        if (!ok(f)) return false;
        seq.fetch_add(1, std::memory_order_relaxed);  // odd: write in progress
        std::atomic_thread_fence(std::memory_order_release);
        fn(f);
        f[kVersion].store(f[kVersion].load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        seq.fetch_add(1, std::memory_order_release);  // even: stable
        return true;
    }

    QuoteSnapshot read() const {
        std::array<std::int64_t, kFieldCount> copy{};
        for (;;) {
            const std::uint64_t s1 = seq.load(std::memory_order_acquire);
            if ((s1 & 1U) != 0) continue;
            for (std::size_t i = 0; i < kFieldCount; ++i) copy[i] = f[i].load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq.load(std::memory_order_relaxed) == s1) break;
        }
        QuoteSnapshot q;
        q.has_trade = copy[kHasTrade] != 0;
        q.last = core::Px::from_raw(copy[kLast]);
        q.last_volume = copy[kLastVolume];
        q.open = core::Px::from_raw(copy[kOpen]);
        q.high = core::Px::from_raw(copy[kHigh]);
        q.low = core::Px::from_raw(copy[kLow]);
        q.trade_ts_ms = copy[kTradeTs];
        q.has_book = copy[kHasBook] != 0;
        q.book_ts_ms = copy[kBookTs];
        q.has_snapshot = copy[kHasSnap] != 0;
        q.snapshot_px = core::Px::from_raw(copy[kSnapPx]);
        q.snapshot_ts_ms = copy[kSnapTs];
        q.version = static_cast<std::uint64_t>(copy[kVersion]);
        for (std::size_t i = 0; i < kBookDepth; ++i) {
            q.bids[i] = BookLevel{core::Px::from_raw(copy[kBidPx0 + i]), copy[kBidVol0 + i]};
            q.asks[i] = BookLevel{core::Px::from_raw(copy[kAskPx0 + i]), copy[kAskVol0 + i]};
        }
        return q;
    }
};

// M5 listener entry: `removed` + `inflight` form the drain handshake (both seq_cst: a notifier either sees removed
// and skips, or remove_listener sees its inflight increment and waits for it).
struct QuoteBoard::Listener {
    std::uint64_t id{0};
    UpdateListener fn;
    std::atomic<bool> removed{false};
    std::atomic<std::int64_t> inflight{0};
};

QuoteBoard::QuoteBoard() = default;
QuoteBoard::~QuoteBoard() = default;

std::uint64_t QuoteBoard::add_listener(UpdateListener fn) {
    if (!fn) return 0;
    auto entry = std::make_shared<Listener>();
    entry->fn = std::move(fn);
    const std::lock_guard<std::mutex> lock(listener_mutex_);
    entry->id = next_listener_id_++;
    auto next = std::make_shared<ListenerList>(listeners_ ? *listeners_ : ListenerList{});
    next->push_back(std::move(entry));
    const std::uint64_t id = next->back()->id;
    listener_count_.store(next->size(), std::memory_order_release);
    listeners_ = std::move(next);
    return id;
}

void QuoteBoard::remove_listener(std::uint64_t id) noexcept {
    if (id == 0) return;
    std::shared_ptr<Listener> gone;
    {
        const std::lock_guard<std::mutex> lock(listener_mutex_);
        if (listeners_) {
            for (const auto& l : *listeners_) {
                if (l->id == id) gone = l;
            }
        }
        if (!gone) return;
        try {
            auto next = std::make_shared<ListenerList>();
            next->reserve(listeners_->size());
            for (const auto& l : *listeners_) {
                if (l->id != id) next->push_back(l);
            }
            listener_count_.store(next->size(), std::memory_order_release);
            listeners_ = std::move(next);
        } catch (...) {
            // out of memory: the entry stays listed but the removed flag below silences it for good
        }
    }
    gone->removed.store(true, std::memory_order_seq_cst);
    const std::int64_t own = tls_invoking_listener == gone.get() ? 1 : 0;  // self-removal never waits for itself
    while (gone->inflight.load(std::memory_order_seq_cst) > own) std::this_thread::yield();
}

void QuoteBoard::notify(const core::Symbol& symbol, core::OrderLot lot) const {
    if (listener_count_.load(std::memory_order_acquire) == 0) return;  // no listener: no mutex on the tick path
    std::shared_ptr<const ListenerList> list;
    {
        const std::lock_guard<std::mutex> lock(listener_mutex_);
        list = listeners_;
    }
    if (!list || list->empty()) return;
    notifications_.fetch_add(1, std::memory_order_relaxed);
    for (const auto& l : *list) {
        l->inflight.fetch_add(1, std::memory_order_seq_cst);
        if (!l->removed.load(std::memory_order_seq_cst)) {
            const void* prev = tls_invoking_listener;
            tls_invoking_listener = l.get();
            try {
                l->fn(symbol, lot);
            } catch (...) {
                // a listener failure never reaches the feed thread (the update itself is already on the board)
            }
            tls_invoking_listener = prev;
        }
        l->inflight.fetch_sub(1, std::memory_order_seq_cst);
    }
}

QuoteBoard::Slot* QuoteBoard::find(const core::Symbol& symbol, core::OrderLot lot) const {
    const std::shared_lock<std::shared_mutex> lock(map_mutex_);
    const auto it = slots_.find(key_of(symbol, lot));
    return it == slots_.end() ? nullptr : it->second.get();
}

QuoteBoard::Slot& QuoteBoard::find_or_create(const core::Symbol& symbol, core::OrderLot lot) {
    if (Slot* s = find(symbol, lot)) return *s;
    const std::unique_lock<std::shared_mutex> lock(map_mutex_);
    auto& slot = slots_[key_of(symbol, lot)];
    if (!slot) slot = std::make_unique<Slot>();
    return *slot;  // slots are never erased: the reference stays valid for the board's lifetime
}

bool QuoteBoard::apply_tick(const core::Symbol& symbol, core::OrderLot lot, const TickUpdate& t,
                            std::int64_t max_ts_utc_ms) {
    if (!t.simtrade.has_value()) {
        rejected_missing_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (*t.simtrade) {
        rejected_simtrade_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!t.close.is_positive()) return false;
    if (max_ts_utc_ms > 0 && t.ts_utc_ms > max_ts_utc_ms) {
        rejected_order_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const auto newer = [&t](const auto& f) {
        return f[kHasTrade].load(std::memory_order_relaxed) == 0 || t.ts_utc_ms >= f[kTradeTs].load(std::memory_order_relaxed);
    };
    const bool ok = find_or_create(symbol, lot).write_if(newer, [&t](auto& f) {
        f[kHasTrade].store(1, std::memory_order_relaxed);
        f[kLast].store(t.close.raw(), std::memory_order_relaxed);
        f[kLastVolume].store(t.volume, std::memory_order_relaxed);
        f[kOpen].store(t.open.raw(), std::memory_order_relaxed);
        f[kHigh].store(t.high.raw(), std::memory_order_relaxed);
        f[kLow].store(t.low.raw(), std::memory_order_relaxed);
        f[kTradeTs].store(t.ts_utc_ms, std::memory_order_relaxed);
    });
    if (!ok) {
        rejected_order_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    notify(symbol, lot);  // M5: Slot::writer and map_mutex_ are released here
    return true;
}

bool QuoteBoard::apply_bidask(const core::Symbol& symbol, core::OrderLot lot, const BidAskUpdate& b,
                              std::int64_t max_ts_utc_ms) {
    if (!b.simtrade.has_value()) {
        rejected_missing_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (*b.simtrade) {
        rejected_simtrade_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const auto valid = [](const BookLevel& level) {
        return (level.price.is_zero() && level.volume == 0) || (level.price.is_positive() && level.volume > 0);
    };
    if (b.ts_utc_ms <= 0 || (max_ts_utc_ms > 0 && b.ts_utc_ms > max_ts_utc_ms) ||
        (!b.bids.front().price.is_positive() && !b.asks.front().price.is_positive()) ||
        !std::all_of(b.bids.begin(), b.bids.end(), valid) || !std::all_of(b.asks.begin(), b.asks.end(), valid)) {
        rejected_order_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const auto newer = [&b](const auto& f) {
        return f[kHasBook].load(std::memory_order_relaxed) == 0 || b.ts_utc_ms >= f[kBookTs].load(std::memory_order_relaxed);
    };
    const bool ok = find_or_create(symbol, lot).write_if(newer, [&b](auto& f) {
        f[kHasBook].store(1, std::memory_order_relaxed);
        f[kBookTs].store(b.ts_utc_ms, std::memory_order_relaxed);
        for (std::size_t i = 0; i < kBookDepth; ++i) {
            f[kBidPx0 + i].store(b.bids[i].price.raw(), std::memory_order_relaxed);
            f[kBidVol0 + i].store(b.bids[i].volume, std::memory_order_relaxed);
            f[kAskPx0 + i].store(b.asks[i].price.raw(), std::memory_order_relaxed);
            f[kAskVol0 + i].store(b.asks[i].volume, std::memory_order_relaxed);
        }
    });
    if (!ok) {
        rejected_order_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    notify(symbol, lot);  // M5: Slot::writer and map_mutex_ are released here
    return true;
}

bool QuoteBoard::apply_snapshot(const core::Symbol& symbol, core::OrderLot lot, core::Px price,
                                std::int64_t ts_utc_ms, std::int64_t max_ts_utc_ms) {
    if (!price.is_positive()) return false;
    if (max_ts_utc_ms > 0 && ts_utc_ms > max_ts_utc_ms) {
        rejected_order_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const auto newer = [ts_utc_ms](const auto& f) {
        const bool after_trade = f[kHasTrade].load(std::memory_order_relaxed) == 0 ||
                                 ts_utc_ms >= f[kTradeTs].load(std::memory_order_relaxed);
        const bool after_snap = f[kHasSnap].load(std::memory_order_relaxed) == 0 ||
                                ts_utc_ms >= f[kSnapTs].load(std::memory_order_relaxed);
        return after_trade && after_snap;
    };
    const bool ok = find_or_create(symbol, lot).write_if(newer, [price, ts_utc_ms](auto& f) {
        f[kHasSnap].store(1, std::memory_order_relaxed);  // never kHasTrade: a poll is not a stream trade
        f[kSnapPx].store(price.raw(), std::memory_order_relaxed);
        f[kSnapTs].store(ts_utc_ms, std::memory_order_relaxed);
    });
    if (!ok) rejected_order_.fetch_add(1, std::memory_order_relaxed);
    return ok;
}

std::optional<QuoteSnapshot> QuoteBoard::snapshot(const core::Symbol& symbol, core::OrderLot lot) const {
    const Slot* s = find(symbol, lot);
    if (s == nullptr) return std::nullopt;
    return s->read();
}

std::size_t QuoteBoard::slot_count() const {
    const std::shared_lock<std::shared_mutex> lock(map_mutex_);
    return slots_.size();
}

}  // namespace gt::market
