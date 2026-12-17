// GridTrader route C - M4-A per-account actor.
//
// One AccountActor per account owns the account's engine (EngineContext: LedgerDb, IBroker, kill switch, cash gate
// state, reservations, back-off ...) and its OrderGateway, and serializes EVERY command on its own
// asio::strand<asio::any_io_executor>: all state and SQLite mutations of an account run strictly one at a time, with
// no engine-level lock to invert.  Broker push callbacks (any thread) are re-posted onto the strand (M5-Fix P2-17:
// through a gate - see quiesce()).  After every
// command the actor republishes an immutable AccountSnapshot; snapshot() is a lock-free-for-the-strand atomic pointer
// load, so HTTP / WebSocket readers never wait for a trading command.
//
//   post_async(fn)   fire-and-forget on the strand (exceptions are logged)
//   post_sync(fn)    run on the strand and wait for the result (exceptions propagate); called from the strand itself
//                    it runs inline (never self-deadlocks)
// The executor's threads must be running (io_context::run on >= 1 thread) for post_sync to complete.
// M5: after every command whose mutation counter moved (and once on start()) the actor also rebuilds the account's
// WatcherSet (watcher_index.hpp); watchers() / kill_latched() are lock-free reads for the event dispatcher's
// feed-thread filter.
#pragma once

#include "engine/account_snapshot.hpp"
#include "engine/engine_context.hpp"
#include "engine/order_gateway.hpp"
#include "engine/recovery.hpp"

#include <asio/any_io_executor.hpp>
#include <asio/post.hpp>
#include <asio/strand.hpp>

#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>

namespace gt::engine {

class AccountActor {
public:
    AccountActor(asio::any_io_executor executor, EngineDeps deps);
    ~AccountActor();
    AccountActor(const AccountActor&) = delete;
    AccountActor& operator=(const AccountActor&) = delete;

    // Startup: kill-marker restore + PendingSubmit crash recovery + first sync; opens the gateway.
    RecoveryReport start();
    // Hooks the CURRENT broker's push callbacks onto this strand: order updates (handle_broker_order_callback) and
    // M4 P1-1 the sync trigger (a push order / trade event -> an immediate sync_broker_orders of THIS account, like
    // strategy_engine._on_async_broker_sync).  The constructor calls it; reload_broker calls it after a swap.
    void wire_broker_callbacks();
    static void unwire_broker_callbacks(broker::IBroker& b) noexcept;
    // M5-Fix P2-17 (AccountManager::shutdown, before destroying the actor; the executor must still run): closes the
    // broker-callback gate (a push still posting finishes first, every later one - even from a callback copy the
    // broker keeps - is a no-op), then drains the strand: every command queued so far runs, the callbacks are
    // unwired ON the strand and async work queued behind the drain skips.  Afterwards nothing can post to or run on
    // this actor's strand from a broker, so destroying it races nothing.
    void quiesce();

    [[nodiscard]] std::shared_ptr<const AccountSnapshot> snapshot() const noexcept { return snapshot_.load(); }
    [[nodiscard]] core::BrokerType account() const noexcept { return account_; }
    // Lock-free kill latch for outside callers (the HTTP kill endpoint engages it before queueing the sweep).
    void engage_kill_latch_now() noexcept;
    // P1-08: atomically engages kill latch + writes fsynced marker under KillSwitch::state_mutex_.
    bool engage_kill_and_mark_now() noexcept;
    // M5 lock-free reads for the event dispatcher (any thread): the in-memory kill latch and the last published
    // watcher index (nullptr before start()).
    [[nodiscard]] bool kill_latched() const noexcept { return ctx_->kill().latched(); }
    [[nodiscard]] std::uint64_t kill_epoch() const noexcept { return ctx_->kill().epoch(); }
    [[nodiscard]] std::shared_ptr<const WatcherSet> watchers() const noexcept { return ctx_->watchers().load(); }

    template <class F>
    void post_async(F&& fn) {
        post_async_then(std::forward<F>(fn), [] {});
    }

    // M4-Fix-2: post_async + a completion callback run on the strand AFTER the snapshot republish, so a waiter it
    // wakes (kill-all, monitor run_cycle) observes the command's snapshot exactly like post_sync.  Neither callback
    // runs once the actor is destroyed; both must only capture state they own (shared_ptr), never a waiter's frame.
    template <class F, class G>
    void post_async_then(F&& fn, G&& then) {
        auto alive = alive_;
        asio::post(strand_, [this, alive, f = std::forward<F>(fn), g = std::forward<G>(then)]() mutable {
            if (!alive->load(std::memory_order_acquire)) return;
            try {
                f(*ctx_, *gateway_);
            } catch (const std::exception& e) {
                log_event(core::LogLevel::Error, "actor_async_command_failed", {{"error", std::string(e.what())}});
            }
            after_command();
            try {
                g();
            } catch (const std::exception& e) {
                log_event(core::LogLevel::Error, "actor_async_completion_failed", {{"error", std::string(e.what())}});
            }
        });
    }

    template <class F>
    auto post_sync(F&& fn) -> std::invoke_result_t<F&, EngineContext&, OrderGateway&> {
        using R = std::invoke_result_t<F&, EngineContext&, OrderGateway&>;
        if (strand_.running_in_this_thread()) return run_inline<R>(fn);
        auto task = std::make_shared<std::packaged_task<R()>>([this, &fn]() -> R { return run_inline<R>(fn); });
        std::future<R> fut = task->get_future();
        asio::post(strand_, [task]() { (*task)(); });
        return fut.get();
    }

    [[nodiscard]] bool running_in_strand() const noexcept { return strand_.running_in_this_thread(); }

private:
    template <class R, class F>
    R run_inline(F& fn) {
        if constexpr (std::is_void_v<R>) {
            try {
                fn(*ctx_, *gateway_);
            } catch (...) {
                after_command();
                throw;
            }
            after_command();
        } else {
            std::optional<R> r;
            try {
                r.emplace(fn(*ctx_, *gateway_));
            } catch (...) {
                after_command();
                throw;
            }
            after_command();
            return std::move(*r);
        }
    }
    void after_command() noexcept;
    void close_callback_gate() noexcept;

    // M5-Fix P2-17: the broker callbacks reach the actor only through this gate; they post under `mu`, so closing it
    // (actor = nullptr) waits out a post in progress.
    struct CallbackGate {
        std::mutex mu;
        AccountActor* actor{nullptr};  // guarded by mu
    };

    asio::strand<asio::any_io_executor> strand_;
    core::BrokerType account_;
    std::unique_ptr<EngineContext> ctx_;
    std::unique_ptr<OrderGateway> gateway_;
    SnapshotCell snapshot_;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::shared_ptr<CallbackGate> gate_ = std::make_shared<CallbackGate>();
    std::uint64_t published_mutations_{~std::uint64_t{0}};
    std::uint64_t version_{0};
};

}  // namespace gt::engine
