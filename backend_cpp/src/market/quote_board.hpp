// GridTrader route C - thread-safe shared quote board.
//
// One slot per (symbol, lot): the Common board and the IntradayOdd (盤中零股) board are strictly separate (odd-lot
// prints never move the common price and vice versa).  Each slot is a seqlock over relaxed atomics: one writer at a
// time (per-slot mutex), lock-free readers that retry while a write is in flight, so a reader always gets a
// consistent snapshot (trade + 5-level book) without blocking the feed thread.
// simtrade = true (TWSE pre-open trial matching, 試撮) ticks / books are rejected: they never overwrite real prices.
// `simtrade` is a REQUIRED explicit field (red-team P1-3): an update whose simtrade flag is absent (nullopt, e.g. a
// sidecar event without the top-level boolean) is rejected too — never silently assumed to be a real trade.
// Ordering (M3 P1-6): a tick / book / snapshot older than what the slot already holds is rejected (ts must be >=).
// Snapshot polls are NOT trades: apply_snapshot() fills a separate has_snapshot / snapshot_px field and never sets
// has_trade, so a polled (possibly halted / locked-limit / delayed) price can never pose as a stream trade.
//
// M5 update listeners (eval_mode = event): add_listener(fn) registers a callback invoked ONLY for an ACCEPTED
// apply_tick / apply_bidask (a real, non-simtrade, monotonic update) - never for a rejected update and never for
// apply_snapshot (a polled price is not a trade).  Lock ordering: the listener list is copied under the tiny
// listener_mutex_ and every listener runs AFTER Slot::writer and map_mutex_ were released, with NO board mutex held,
// on the updating (feed) thread.  Listeners must be cheap and non-blocking (e.g. post onto a strand) and may run
// concurrently from several feed threads.  remove_listener(id) is a drain: once it returns the listener is not
// running and never runs again (a listener may remove itself from inside its own invocation).
#pragma once

#include "core/enums.hpp"
#include "core/fixed.hpp"
#include "core/strong_id.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace gt::market {

inline constexpr std::size_t kBookDepth = 5;

struct BookLevel {
    core::Px price;
    std::int64_t volume{0};
    friend bool operator==(const BookLevel&, const BookLevel&) = default;
};

struct TickUpdate {
    core::Px close;
    std::int64_t volume{0};
    core::Px open;
    core::Px high;
    core::Px low;
    std::int64_t ts_utc_ms{0};
    std::optional<bool> simtrade;  // required: nullopt -> rejected
};

struct BidAskUpdate {
    std::array<BookLevel, kBookDepth> bids{};
    std::array<BookLevel, kBookDepth> asks{};
    std::int64_t ts_utc_ms{0};
    std::optional<bool> simtrade;  // required: nullopt -> rejected
};

struct QuoteSnapshot {
    bool has_trade{false};
    core::Px last;
    std::int64_t last_volume{0};
    core::Px open;
    core::Px high;
    core::Px low;
    std::int64_t trade_ts_ms{0};
    bool has_book{false};
    std::array<BookLevel, kBookDepth> bids{};
    std::array<BookLevel, kBookDepth> asks{};
    std::int64_t book_ts_ms{0};
    bool has_snapshot{false};  // a broker snapshot poll (NOT a trade)
    core::Px snapshot_px;
    std::int64_t snapshot_ts_ms{0};
    std::uint64_t version{0};  // number of accepted updates
};

class QuoteBoard {
public:
    QuoteBoard();
    ~QuoteBoard();
    QuoteBoard(const QuoteBoard&) = delete;
    QuoteBoard& operator=(const QuoteBoard&) = delete;

    // false when rejected (simtrade == true, missing simtrade, non-positive close, older than slot, or > max_ts_utc_ms).
    bool apply_tick(const core::Symbol& symbol, core::OrderLot lot, const TickUpdate& tick,
                    std::int64_t max_ts_utc_ms = 0);
    bool apply_bidask(const core::Symbol& symbol, core::OrderLot lot, const BidAskUpdate& book,
                      std::int64_t max_ts_utc_ms = 0);
    // A polled broker snapshot price (never a trade); rejected when older than the last trade or snapshot, or > max_ts.
    bool apply_snapshot(const core::Symbol& symbol, core::OrderLot lot, core::Px price, std::int64_t ts_utc_ms,
                        std::int64_t max_ts_utc_ms = 0);
    [[nodiscard]] std::optional<QuoteSnapshot> snapshot(const core::Symbol& symbol, core::OrderLot lot) const;
    [[nodiscard]] std::uint64_t rejected_simtrade() const noexcept { return rejected_simtrade_.load(); }
    [[nodiscard]] std::uint64_t rejected_missing_simtrade() const noexcept { return rejected_missing_.load(); }
    [[nodiscard]] std::uint64_t rejected_out_of_order() const noexcept { return rejected_order_.load(); }
    [[nodiscard]] std::size_t slot_count() const;

    // ------------------------------------------------------------------------------------- M5 update listeners
    using UpdateListener = std::function<void(const core::Symbol&, core::OrderLot)>;
    // Returns the listener id (never 0).  An empty function is ignored (returns 0).
    std::uint64_t add_listener(UpdateListener fn);
    // Unregisters and DRAINS: when it returns, no invocation of that listener is running or will start (except the
    // caller's own one when a listener removes itself).  Unknown / 0 ids are ignored.
    void remove_listener(std::uint64_t id) noexcept;
    [[nodiscard]] std::size_t listener_count() const noexcept { return listener_count_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t notifications() const noexcept { return notifications_.load(std::memory_order_relaxed); }

    // RAII registration (movable): removes (and drains) the listener on destruction.
    class ListenerGuard {
    public:
        ListenerGuard() = default;
        ListenerGuard(QuoteBoard& board, UpdateListener fn) : board_(&board), id_(board.add_listener(std::move(fn))) {}
        ~ListenerGuard() { reset(); }
        ListenerGuard(const ListenerGuard&) = delete;
        ListenerGuard& operator=(const ListenerGuard&) = delete;
        ListenerGuard(ListenerGuard&& o) noexcept : board_(o.board_), id_(o.id_) { o.board_ = nullptr; o.id_ = 0; }
        ListenerGuard& operator=(ListenerGuard&& o) noexcept {
            if (this != &o) {
                reset();
                board_ = o.board_;
                id_ = o.id_;
                o.board_ = nullptr;
                o.id_ = 0;
            }
            return *this;
        }
        void reset() noexcept {
            if (board_ != nullptr && id_ != 0) board_->remove_listener(id_);
            board_ = nullptr;
            id_ = 0;
        }
        [[nodiscard]] std::uint64_t id() const noexcept { return id_; }

    private:
        QuoteBoard* board_{nullptr};
        std::uint64_t id_{0};
    };

private:
    struct Slot;
    struct Listener;
    using ListenerList = std::vector<std::shared_ptr<Listener>>;
    Slot* find(const core::Symbol& symbol, core::OrderLot lot) const;
    Slot& find_or_create(const core::Symbol& symbol, core::OrderLot lot);
    // Runs every listener with NO board lock held (called after write_if returned true).
    void notify(const core::Symbol& symbol, core::OrderLot lot) const;

    mutable std::shared_mutex map_mutex_;
    std::unordered_map<std::string, std::unique_ptr<Slot>> slots_;
    std::atomic<std::uint64_t> rejected_simtrade_{0};
    std::atomic<std::uint64_t> rejected_missing_{0};
    std::atomic<std::uint64_t> rejected_order_{0};
    mutable std::mutex listener_mutex_;                 // guards listeners_ (copy-on-write) + next_listener_id_ only
    std::shared_ptr<const ListenerList> listeners_;     // immutable snapshot, replaced on add / remove
    std::uint64_t next_listener_id_{1};
    std::atomic<std::size_t> listener_count_{0};        // lock-free fast path: no listener -> no mutex per tick
    mutable std::atomic<std::uint64_t> notifications_{0};
};

}  // namespace gt::market
