// GridTrader route C - M5 coalescing event dispatcher: QuoteBoard tick / bidask pushes -> per-account AccountActor
// strands (eval_mode = event).
//
//   listen     ONE QuoteBoard listener, added by start() and removed + drained by stop().  on_quote_update() is the
//              same entry point for direct callers (tests / benchmarks).
//   filter     per registered account, on the feed thread, O(1) and lock-free: a symbol of the other market's shape,
//              a symbol the account's published WatcherSet does not watch, or an engaged kill latch -> dropped
//              (ticks_filtered) without posting to the strand or touching SQLite.
//   coalesce   per account a small mutex guards {dirty_symbols, scheduled}.  A symbol already dirty is coalesced
//              (ticks_coalesced, immediate return); the first dirty symbol of an idle account posts ONE drain lambda
//              (batches_dispatched).  The drain, on the strand, swaps the dirty set out and clears `scheduled` before
//              evaluating, so a tick landing mid-drain re-marks its symbol and schedules exactly one more drain: the
//              latest price is always evaluated, and a burst of N ticks costs O(1) evaluations - never a backlog.
//              M5-Fix P2-3: invariant "dirty non-empty => a drain is queued": the drain's swap is noexcept (nothing
//              can throw before `scheduled` clears) and a failed post drops every mark with `scheduled`, so the next
//              tick of any symbol always schedules again (no wake-up is ever lost to an allocation failure).
//   drain      skips everything once stopped or kill-latched; otherwise checks the monitored rule
//              (account_monitored_on_strand semantics, foreground = the active account when posted) and runs
//              evaluate_symbol(ctx, gw, sym) once per dirty symbol (symbols_evaluated), each isolated.
//   shutdown   stop(): stopped = true, the board listener is removed (QuoteBoard drains running invocations), then any
//              direct on_quote_update() still inside the dispatcher is waited out (in-flight counter, seq_cst Dekker
//              handshake with `stopped`).  Queued drain lambdas hold only the shared core (never `this`) and skip their
//              work once stopped, so the dispatcher can be destroyed while drains are still queued; the actors must
//              outlive stop() (Monitor::stop() stops the dispatcher BEFORE AccountManager stops the actors).
#pragma once

#include "core/enums.hpp"
#include "core/strong_id.hpp"
#include "market/quote_board.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace gt::engine {

class AccountActor;

struct EventDispatcherStats {
    std::uint64_t ticks_received{0};      // updates seen per account (a tick reaching 2 accounts counts twice)
    std::uint64_t ticks_filtered{0};      // dropped on the feed thread (market shape / unwatched / kill latch)
    std::uint64_t ticks_kill_dropped{0};  // ... of which: the kill latch was engaged
    std::uint64_t ticks_coalesced{0};     // the symbol was already dirty (folded into the pending drain)
    std::uint64_t batches_dispatched{0};  // drain lambdas posted onto a strand
    std::uint64_t drains_run{0};          // drain lambdas that ran
    std::uint64_t drains_skipped{0};      // ... that skipped (stopped / kill latched / account not monitored)
    std::uint64_t symbols_evaluated{0};   // evaluate_symbol calls
    std::uint64_t evaluation_errors{0};   // evaluate_symbol calls that threw
};

class EventDispatcher {
public:
    // `board` may be null (on_quote_update() only).  `sim_board` isolates ShioajiSim/ShioajiTwSim ticks from live.
    explicit EventDispatcher(market::QuoteBoard* board, std::function<core::BrokerType()> active_account = {},
                             market::QuoteBoard* sim_board = nullptr);
    ~EventDispatcher();
    EventDispatcher(const EventDispatcher&) = delete;
    EventDispatcher& operator=(const EventDispatcher&) = delete;

    // Before start() only: routes updates to this account's strand (the actor must outlive stop()).
    void add_account(AccountActor& actor);
    void start();
    void stop();
    [[nodiscard]] bool running() const noexcept;

    // The listener body: filter + coalesce + at most one drain post per idle account.  No-op once stopped.
    void on_quote_update(const core::Symbol& symbol, core::OrderLot lot);
    // M5-Fix P2-3 test seam: the next `n` drain posts fail as if posting onto the strand had thrown (std::bad_alloc).
    void fail_next_posts_for_test(int n) noexcept;

    [[nodiscard]] EventDispatcherStats stats() const;
    [[nodiscard]] EventDispatcherStats stats(core::BrokerType account) const;
    // Dirty symbols + scheduled drains still pending over every account (0 once every strand went idle).
    [[nodiscard]] std::size_t backlog() const;
    [[nodiscard]] std::size_t accounts() const;

    struct Core;

private:
    market::QuoteBoard* board_;
    market::QuoteBoard* sim_board_{nullptr};
    std::shared_ptr<Core> core_;
    market::QuoteBoard::ListenerGuard listener_;
    market::QuoteBoard::ListenerGuard sim_listener_;
    bool started_{false};
};

}  // namespace gt::engine
