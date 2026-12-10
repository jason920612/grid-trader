// GridTrader route C - M5 coalescing event dispatcher (see event_dispatcher.hpp).
#include "engine/event_dispatcher.hpp"

#include "engine/account_actor.hpp"
#include "engine/account_manager.hpp"
#include "engine/monitor.hpp"
#include "engine/watcher_index.hpp"

#include <algorithm>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>

namespace gt::engine {

struct EventDispatcher::Core {
    struct Slot {
        core::BrokerType account{core::BrokerType::Paper};
        core::Market market{core::Market::US};
        AccountActor* actor{nullptr};
        mutable std::mutex mu;
        std::unordered_set<std::string> dirty;  // guarded by mu
        bool scheduled{false};                  // guarded by mu: one drain lambda queued / running for this account
        // M5-Fix P2-3: strand-only scratch set the running drain swaps `dirty` into (empty between drains; both sets
        // keep their buckets, so the swap allocates nothing)
        std::unordered_set<std::string> draining;
        std::atomic<std::uint64_t> received{0};
        std::atomic<std::uint64_t> filtered{0};
        std::atomic<std::uint64_t> kill_dropped{0};
        std::atomic<std::uint64_t> coalesced{0};
        std::atomic<std::uint64_t> batches{0};
        std::atomic<std::uint64_t> drains{0};
        std::atomic<std::uint64_t> skipped{0};
        std::atomic<std::uint64_t> evaluated{0};
        std::atomic<std::uint64_t> errors{0};
    };
    std::atomic<bool> stopped{true};
    std::atomic<std::int64_t> inflight{0};    // route_update calls inside the dispatcher (stop() waits them out)
    std::atomic<int> injected_post_failures{0};  // M5-Fix P2-3 test seam (fail_next_posts_for_test)
    std::vector<std::unique_ptr<Slot>> slots;  // written before start() only, then immutable
    std::function<core::BrokerType()> active;
};

namespace {

using Core = EventDispatcher::Core;
using Slot = EventDispatcher::Core::Slot;

constexpr auto kRelaxed = std::memory_order_relaxed;

// Brokers publish normalized codes; only an odd spelling (lower case, blanks, a TW ".TW" suffix) needs the
// allocating normalization retry - the unwatched-symbol fast path never allocates.
bool needs_normalize(core::Market market, const std::string& s) noexcept {
    return std::any_of(s.begin(), s.end(), [market](char ch) {
        return (ch >= 'a' && ch <= 'z') || ch == ' ' || ch == '\t' || (market == core::Market::TW && ch == '.');
    });
}

// account_monitored_on_strand semantics for the event drain (the caller already skipped a kill-latched account):
// the foreground account is monitored, a background paper account never is, and a non-paper account with any bot
// or queued compensation row is - read from the (strand-exact) watcher index instead of rescanning the ledger.
bool event_monitored(EngineContext& ctx, bool foreground) {
    if (foreground) return true;
    if (core::is_paper(ctx.account())) return false;
    const auto w = current_watchers(ctx);
    if (w->total_bots > 0 || w->queued_comps > 0 || w->active_protections > 0) return true;
    return account_monitored_on_strand(ctx, foreground);
}

void drain(Core& c, Slot& s, EngineContext& ctx, OrderGateway& gw, bool foreground) {
    struct ScratchReset {
        std::unordered_set<std::string>& scratch;
        ~ScratchReset() { scratch.clear(); }  // empty again for the next drain, even when this one throws
    } const scratch_reset{s.draining};
    {
        // M5-Fix P2-3: a noexcept swap - nothing that can throw (the old batch.assign) runs before `scheduled` is
        // cleared, so a failed drain can never leave the account "scheduled" with no drain queued (lost wake-ups)
        const std::lock_guard<std::mutex> lock(s.mu);
        s.draining.swap(s.dirty);
        s.scheduled = false;  // a tick from here on re-marks its symbol and schedules exactly one more drain
    }
    std::vector<std::string> batch(s.draining.begin(), s.draining.end());
    s.drains.fetch_add(1, kRelaxed);
    if (batch.empty() || c.stopped.load(std::memory_order_acquire) || ctx.kill().latched() || !ctx.recovery_complete()) {
        s.skipped.fetch_add(1, kRelaxed);
        return;
    }
    const EngineContext::SettingsSnapshot settings_once(ctx);  // one consistent settings read for the whole drain
    bool monitored = true;
    try {
        monitored = event_monitored(ctx, foreground);
    } catch (const std::exception&) {
        monitored = true;  // fail closed: keep evaluating
    }
    if (!monitored) {
        s.skipped.fetch_add(1, kRelaxed);
        return;
    }
    std::sort(batch.begin(), batch.end());  // deterministic order
    for (const auto& sym : batch) {
        if (c.stopped.load(std::memory_order_acquire) || ctx.kill().latched()) break;  // kill mid-batch: stop at once
        try {
            (void)evaluate_symbol(ctx, gw, sym);
            s.evaluated.fetch_add(1, kRelaxed);
        } catch (const std::exception& e) {
            s.errors.fetch_add(1, kRelaxed);
            log_event(core::LogLevel::Error, "event_evaluation_failed",
                      {{"account", std::string(core::to_string(s.account))}, {"symbol", sym}, {"error", std::string(e.what())}});
        }
    }
}

// M5-Fix P2-3 test seam: consumes one injected post failure (a single relaxed load when none is pending).
bool take_injected_post_failure(Core& c) noexcept {
    int n = c.injected_post_failures.load(kRelaxed);
    while (n > 0) {
        if (c.injected_post_failures.compare_exchange_weak(n, n - 1, kRelaxed)) return true;
    }
    return false;
}

void route_to(const std::shared_ptr<Core>& owner, Slot& s, const core::Symbol& symbol, core::OrderLot lot) {
    s.received.fetch_add(1, kRelaxed);
    const std::string& raw = symbol.value();
    if (!symbol_shape_matches(s.market, raw, lot)) {
        s.filtered.fetch_add(1, kRelaxed);
        return;
    }
    const auto w = s.actor->watchers();  // lock-free published index
    std::string normalized;
    const std::string* key = &raw;
    if (!w || !w->watches(raw)) {
        if (!w || !needs_normalize(s.market, raw)) {
            s.filtered.fetch_add(1, kRelaxed);
            return;
        }
        normalized = normalize_watch_symbol(s.market, raw);
        if (!w->watches(normalized)) {
            s.filtered.fetch_add(1, kRelaxed);
            return;
        }
        key = &normalized;
    }
    if (s.actor->kill_latched()) {  // no order can pass the gateway: never waste strand work
        s.filtered.fetch_add(1, kRelaxed);
        s.kill_dropped.fetch_add(1, kRelaxed);
        return;
    }
    {
        const std::lock_guard<std::mutex> lock(s.mu);
        if (s.dirty.count(*key) != 0) {
            s.coalesced.fetch_add(1, kRelaxed);
            return;
        }
        s.dirty.insert(*key);
        if (s.scheduled) return;  // the queued drain picks this symbol up too
        s.scheduled = true;
    }
    s.batches.fetch_add(1, kRelaxed);
    try {
        const bool foreground = owner->active && owner->active() == s.account;
        if (take_injected_post_failure(*owner)) throw std::bad_alloc();  // M5-Fix P2-3 test seam (one relaxed load)
        // the drain holds the shared core (never the dispatcher): safe after stop() / destruction
        s.actor->post_async([owner, slot = &s, foreground](EngineContext& ctx, OrderGateway& gw) { drain(*owner, *slot, ctx, gw, foreground); });
    } catch (const std::exception& e) {
        {
            // M5-Fix P2-3: no drain is queued, so no mark may survive (a dirty symbol's next tick only coalesces and
            // would never schedule again): drop them all - this symbol's and any coalesced into the failed post
            // meanwhile - so the next tick of each schedules afresh (the poll cycle covers the dropped ones)
            const std::lock_guard<std::mutex> lock(s.mu);
            s.dirty.clear();
            s.scheduled = false;
        }
        log_event(core::LogLevel::Error, "event_dispatch_post_failed", {{"error", std::string(e.what())}});
    }
}

bool is_shioaji_sim(core::BrokerType a) noexcept {
    return a == core::BrokerType::ShioajiSim || a == core::BrokerType::ShioajiTwSim;
}

void route_update(const std::shared_ptr<Core>& owner, const core::Symbol& symbol, core::OrderLot lot,
                  bool split_sim = false, bool from_sim_board = false) {
    Core& c = *owner;
    c.inflight.fetch_add(1, std::memory_order_seq_cst);  // Dekker handshake with stop(): seq_cst on both sides
    struct InflightGuard {
        Core& core_state;
        ~InflightGuard() { core_state.inflight.fetch_sub(1, std::memory_order_seq_cst); }
    } const guard{c};
    if (c.stopped.load(std::memory_order_seq_cst)) return;
    for (const auto& slot : c.slots) {
        if (split_sim && is_shioaji_sim(slot->account) != from_sim_board) continue;
        route_to(owner, *slot, symbol, lot);
    }
}

void add_stats(EventDispatcherStats& out, const Slot& s) {
    out.ticks_received += s.received.load(kRelaxed);
    out.ticks_filtered += s.filtered.load(kRelaxed);
    out.ticks_kill_dropped += s.kill_dropped.load(kRelaxed);
    out.ticks_coalesced += s.coalesced.load(kRelaxed);
    out.batches_dispatched += s.batches.load(kRelaxed);
    out.drains_run += s.drains.load(kRelaxed);
    out.drains_skipped += s.skipped.load(kRelaxed);
    out.symbols_evaluated += s.evaluated.load(kRelaxed);
    out.evaluation_errors += s.errors.load(kRelaxed);
}

}  // namespace

EventDispatcher::EventDispatcher(market::QuoteBoard* board, std::function<core::BrokerType()> active_account,
                                 market::QuoteBoard* sim_board)
    : board_(board), sim_board_(sim_board), core_(std::make_shared<Core>()) {
    core_->active = std::move(active_account);
}

EventDispatcher::~EventDispatcher() { stop(); }

void EventDispatcher::add_account(AccountActor& actor) {
    if (started_) throw std::logic_error("EventDispatcher::add_account after start()");
    for (const auto& s : core_->slots) {
        if (s->actor == &actor) return;
    }
    auto slot = std::make_unique<Slot>();
    slot->account = actor.account();
    slot->market = core::market_of(actor.account());
    slot->actor = &actor;
    core_->slots.push_back(std::move(slot));
}

void EventDispatcher::start() {
    if (started_) return;
    started_ = true;
    core_->stopped.store(false, std::memory_order_seq_cst);  // publishes the slots to every route_update
    const bool split_sim = (sim_board_ != nullptr && sim_board_ != board_);
    if (board_ != nullptr) {
        listener_ = market::QuoteBoard::ListenerGuard(
            *board_, [owner = core_, split_sim](const core::Symbol& symbol, core::OrderLot lot) {
                route_update(owner, symbol, lot, split_sim, false);
            });
    }
    if (split_sim) {
        sim_listener_ = market::QuoteBoard::ListenerGuard(
            *sim_board_, [owner = core_](const core::Symbol& symbol, core::OrderLot lot) {
                route_update(owner, symbol, lot, true, true);
            });
    }
}

void EventDispatcher::stop() {
    core_->stopped.store(true, std::memory_order_seq_cst);
    listener_.reset();  // QuoteBoard::remove_listener drains the listener invocations still running
    sim_listener_.reset();
    while (core_->inflight.load(std::memory_order_seq_cst) != 0) std::this_thread::yield();
    started_ = false;
}

bool EventDispatcher::running() const noexcept { return !core_->stopped.load(std::memory_order_acquire); }

void EventDispatcher::on_quote_update(const core::Symbol& symbol, core::OrderLot lot) { route_update(core_, symbol, lot); }

void EventDispatcher::fail_next_posts_for_test(int n) noexcept { core_->injected_post_failures.store(n < 0 ? 0 : n, kRelaxed); }

EventDispatcherStats EventDispatcher::stats() const {
    EventDispatcherStats out;
    for (const auto& s : core_->slots) add_stats(out, *s);
    return out;
}

EventDispatcherStats EventDispatcher::stats(core::BrokerType account) const {
    EventDispatcherStats out;
    for (const auto& s : core_->slots) {
        if (s->account == account) add_stats(out, *s);
    }
    return out;
}

std::size_t EventDispatcher::backlog() const {
    std::size_t n = 0;
    for (const auto& s : core_->slots) {
        const std::lock_guard<std::mutex> lock(s->mu);
        n += s->dirty.size() + (s->scheduled ? 1U : 0U);
    }
    return n;
}

std::size_t EventDispatcher::accounts() const { return core_->slots.size(); }

}  // namespace gt::engine
