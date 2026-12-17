// GridTrader route C - M4-A per-account actor (see account_actor.hpp).
#include "engine/account_actor.hpp"

#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/recovery.hpp"

namespace gt::engine {

AccountActor::AccountActor(asio::any_io_executor executor, EngineDeps deps)
    : strand_(asio::make_strand(std::move(executor))), account_(deps.account) {
    ctx_ = std::make_unique<EngineContext>(std::move(deps));
    gateway_ = std::make_unique<OrderGateway>(*ctx_);
    gate_->actor = this;  // M5-Fix P2-17: opened once the actor is complete (no broker callback is wired yet)
    wire_broker_callbacks();
}

AccountActor::~AccountActor() {
    close_callback_gate();  // M5-Fix P2-17: a broker push still posting finishes before any member goes away
    alive_->store(false, std::memory_order_release);
    ctx_->kill().set_change_listener({});
    unwire_broker_callbacks(ctx_->broker());
}

void AccountActor::wire_broker_callbacks() {
    // Broker push callbacks arrive on broker threads: hop onto the strand (never mutate the ledger concurrently).
    // M5-Fix P2-17: only through the gate - the post runs under its mutex, and once it is closed (quiesce /
    // destruction) a push is a no-op, even from a callback copy the broker still holds or is invoking right now.
    ctx_->broker().set_order_callback([gate = gate_](const broker::BrokerTradeStatus& upd) {
        const std::lock_guard<std::mutex> lock(gate->mu);
        if (gate->actor == nullptr) return;
        gate->actor->post_async([upd](EngineContext& ctx, OrderGateway&) {
            // P1-4: never process live broker pushes before startup recovery completes (protects V-P0-01 sequence).
            if (!ctx.recovery_complete()) return;
            handle_broker_order_callback(ctx, upd);
        });
    });
    ctx_->broker().set_sync_trigger([gate = gate_]() {
        const std::lock_guard<std::mutex> lock(gate->mu);
        if (gate->actor == nullptr) return;
        gate->actor->post_async([](EngineContext& ctx, OrderGateway&) {
            // P1-4 + P1-04 + REG-P1-01: before startup recovery completes, drive full run_startup_recovery() once the
            // broker session is connected (even while resync_pending_ is set) so SQLite settles and unlocks resync_pending_!
            if (!ctx.recovery_complete()) {
                if (ctx.broker().session_connected_for_recovery()) (void)run_startup_recovery(ctx);
                return;
            }
            const std::int64_t gen = ctx.broker().session_generation();
            bool had_err = false;
            try {
                (void)sync_broker_orders(ctx, false, true, &had_err);
            } catch (const std::exception&) {
                had_err = true;
            }
            if (!had_err) ctx.broker().complete_strand_resync(gen);
        });
    });
    // P1-01 + M01: expose lock-free KillSwitch latch + monotonic sequenced gate push to BOTH native & Python Order lanes.
    ctx_->broker().set_kill_latch_handle(ctx_->kill().latch_handle());
    std::weak_ptr<broker::IBroker> wb = ctx_->broker_ptr();
    ctx_->kill().set_change_listener([wb = std::move(wb)](bool active, std::uint64_t seq) noexcept {
        if (auto sp = wb.lock()) sp->notify_kill_state(active, seq);
    });
    ctx_->broker().notify_kill_state(ctx_->kill().latched(), ctx_->kill().notify_seq());
}

void AccountActor::close_callback_gate() noexcept {
    const std::lock_guard<std::mutex> lock(gate_->mu);
    gate_->actor = nullptr;
}

void AccountActor::quiesce() {
    close_callback_gate();  // 1. no broker push can post from here on (one in progress finished under the mutex)
    ctx_->kill().set_change_listener({});
    post_sync([this](EngineContext& ctx, OrderGateway&) {
        // 2. on the strand, after every command queued so far: unwire, and make later queued async work skip
        unwire_broker_callbacks(ctx.broker());
        alive_->store(false, std::memory_order_release);
    });
}

void AccountActor::unwire_broker_callbacks(broker::IBroker& b) noexcept {
    try {
        b.set_order_callback({});
        b.set_sync_trigger({});
        b.set_kill_latch_handle({});
    } catch (const std::exception&) {
    }
}

RecoveryReport AccountActor::start() {
    return post_sync([](EngineContext& ctx, OrderGateway&) {
        RecoveryReport r = run_startup_recovery(ctx);
        (void)refresh_watchers(ctx);  // M5: the hot path watches the recovered state from the first tick
        return r;
    });
}

void AccountActor::engage_kill_latch_now() noexcept {
    ctx_->kill().engage();  // atomic latch: valid from any thread, blocks the gateway immediately
}

bool AccountActor::engage_kill_and_mark_now() noexcept {
    return ctx_->kill().engage_and_mark();
}

void AccountActor::after_command() noexcept {
    const std::uint64_t m = ctx_->mutations();
    if (m != published_mutations_) {
        try {
            snapshot_.publish(build_snapshot(*ctx_, ++version_));
            published_mutations_ = m;
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Error, "snapshot_publish_failed", {{"error", std::string(e.what())}});
        }
    }
    // M5: a bot / comp / ETF mutation (create, pause, resume, delete, fill ...) re-publishes what the hot path watches
    const auto w = ctx_->watchers().load();
    if (w && w->built_at_mutations == ctx_->mutations()) return;
    try {
        (void)refresh_watchers(*ctx_);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "watcher_index_refresh_failed", {{"error", std::string(e.what())}});
    }
}

}  // namespace gt::engine
