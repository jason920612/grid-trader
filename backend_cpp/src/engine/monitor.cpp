// GridTrader route C - M4-B monitor (see monitor.hpp).
#include "engine/monitor.hpp"

#include "engine/account_manager.hpp"
#include "engine/bot_evaluate.hpp"
#include "engine/broker_health.hpp"
#include "engine/cash_gate.hpp"
#include "engine/comp_exec.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/disposition.hpp"
#include "engine/event_dispatcher.hpp"
#include "engine/intents.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/position_protections.hpp"
#include "engine/reconcile.hpp"
#include "engine/recovery.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/subscriptions.hpp"
#include "engine/typhoon.hpp"
#include "engine/watcher_index.hpp"
#include "engine/watchlist.hpp"

#include <chrono>
#include <map>
#include <optional>

namespace gt::engine {
namespace {

template <class F>
void stage(AccountCycleReport& r, EngineContext& ctx, const char* name, F&& fn) {
    r.stages.emplace_back(name);
    try {
        r.events += static_cast<std::int64_t>(fn());
    } catch (const std::exception& e) {
        r.errors.push_back(std::string(name) + ": " + e.what());
        ctx.runtime().last_eval_errors.push_back(std::string(name) + ": " + e.what());
        log_event(core::LogLevel::Error, "monitor_stage_failed", {{"stage", std::string(name)}, {"error", std::string(e.what())}});
    }
}

}  // namespace

std::vector<EngineEvent> evaluate_symbol(EngineContext& ctx, OrderGateway& gw, const std::string& symbol) {
    // M5 hot path: the watcher index says which halves have work (no bots table decode, no compensation scans for a
    // bot-only symbol); a symbol nobody watches costs one hash lookup.
    const std::string sym = normalize_watch_symbol(ctx.market(), symbol);
    const std::uint8_t why = current_watchers(ctx)->reasons(sym);
    std::vector<EngineEvent> evs;
    if ((why & (kWatchBot | kWatchEtfBot)) != 0) evs = evaluate_bots(ctx, gw, sym);
    if ((why & kWatchPositionProtection) != 0) {
        auto prot = evaluate_position_protections(ctx, gw, sym);
        evs.insert(evs.end(), prot.begin(), prot.end());
    }
    if ((why & kWatchComp) != 0) {
        auto comp = process_compensation_symbol(ctx, gw, sym);
        evs.insert(evs.end(), comp.begin(), comp.end());
    }
    return evs;
}

AccountCycleReport run_account_cycle(EngineContext& ctx, OrderGateway& gw, const MonitorOptions& options) {
    AccountCycleReport r;
    r.account = ctx.account();
    const std::int64_t t0 = ctx.mono_ms();
    ctx.runtime().last_eval_errors.clear();
    // P1-07: retry persisting an in-memory kill latch into SQLite every cycle so a transient DB lock during
    // emergency kill never leaves kill_switch=false in SQLite.
    stage(r, ctx, "kill_persist", [&]() -> std::size_t {
        if (!ctx.kill().latched()) return 0;
        const auto pr = ctx.kill().ensure_persisted();
        std::size_t work = 0;
        if (!pr.ok) {
            (void)ctx.kill().write_marker();
            log_event(core::LogLevel::Error, "kill_persist_retry_failed", {{"error", pr.error}});
            ++work;
        } else if (pr.newly_persisted) {
            ++work;
        }
        // H01: durable background safety net — if Kill Switch is active and any Submitted/PartiallyFilled open order
        // survived (e.g. crash/timeout during kill sweep), sweep & cancel them on the monitor cycle!
        bool has_unstarted_open = false;
        try {
            for (const auto& o : ctx.db().list_open_orders_safe().valid) {
                if (o.status == core::OrderStatus::Submitted || o.status == core::OrderStatus::PartiallyFilled) {
                    has_unstarted_open = true;
                    break;
                }
            }
        } catch (const std::exception&) {
        }
        if (has_unstarted_open && ctx.recovery_complete() && (ctx.profile().paper || ctx.broker().is_healthy())) {
            (void)emergency_cancel_all_open_orders(ctx, "急停背景巡檢自動補撤殘留掛單");
            ++work;
        }
        return work;
    });
    if (options.broker_health) {  // M4 P1-1 main.py step 0: probe / reconnect + health transition + CA alerts
        stage(r, ctx, "broker_health", [&] { return monitor_broker_health(ctx).events.size(); });
    }
    // P1-21 + V-P1-16 + V-P1-17 + REG-P1-01: retry deferred startup recovery once broker session is connected
    // (including resync_pending_ after sidecar restart); NEVER run strategy/protection/comp/reconcile while !recovery_complete()!
    if (!ctx.recovery_complete() && (ctx.profile().paper || ctx.broker().session_connected_for_recovery())) {
        stage(r, ctx, "deferred_recovery", [&] { return run_startup_recovery(ctx).events.size(); });
    }
    stage(r, ctx, "unsent_rollbacks", [&] { return static_cast<std::size_t>(flush_unsent_rollbacks(ctx)); });
    stage(r, ctx, "corrupt_rows", [&] { return report_corrupt_rows(ctx).size(); });
    if (!ctx.recovery_complete()) {
        if (!ctx.profile().paper) invalidate_reconciliation(ctx, "啟動復原尚未完成，暫停庫存對帳。");
        ctx.runtime().monitor_cycles += 1;
        ctx.touch();
        r.elapsed_ms = ctx.mono_ms() - t0;
        return r;
    }
    // D06-P1-7 + V-P1-18: settle broker order fills BEFORE cash/position reconciliation; when reconcile is due,
    // force a fresh non-cached order_sync (throwing on error) and skip reconcile if sync failed or broker unhealthy!
    auto& rt = ctx.runtime();
    std::int64_t recon_every = std::max<std::int64_t>(ctx.settings().reconcile_interval_minutes, 1) * 60'000;
    const std::string prev_cash_st = ctx.last_cash_report().status;
    const bool had_prior_reconcile = rt.last_reconcile_mono.has_value();
    const bool live_bal_check = supports_live_balance_check(ctx);
    const bool cash_unverified =
        !ctx.profile().paper && !ctx.profile().simulated_cash &&
        (prev_cash_st == "unverified" || prev_cash_st == "unavailable" ||
         (live_bal_check && prev_cash_st == "unsupported") || ctx.balance().unverified.has_value() ||
         ctx.balance().settlement_fallback_active);
    if (!rt.last_mismatch_sig.empty()) recon_every = std::min<std::int64_t>(recon_every, 60'000);
    if (cash_unverified) recon_every = std::min<std::int64_t>(recon_every, 30'000);
    const bool due_reconcile = !had_prior_reconcile || (ctx.mono_ms() - *rt.last_reconcile_mono >= recon_every);
    bool order_sync_ok = false;
    stage(r, ctx, "order_sync", [&]() -> std::size_t {
        if (!ctx.profile().paper && !ctx.broker().session_connected_for_recovery()) return 0;
        const std::int64_t sync_gen = ctx.broker().session_generation();
        bool had_err = false;
        auto evs = sync_broker_orders(ctx, !due_reconcile, due_reconcile && !ctx.profile().paper, &had_err);
        std::size_t n = evs.size();
        if (!evs.empty()) ctx.runtime().last_reconcile_mono.reset();
        // V-P1-13: if an event during a non-due periodic sync just scheduled an immediate reconcile_positions(),
        // run a fresh non-cached forced order sync FIRST (and gate reconcile on zero settlement/sync errors)!
        if (!due_reconcile && !evs.empty() && !had_err && !ctx.profile().paper) {
            bool forced_err = false;
            n += sync_broker_orders(ctx, false, true, &forced_err).size();
            had_err = had_err || forced_err;
        }

        // P1-04: recover any pending reconnect resync lock after a clean forced/periodic strand sync.
        if (!had_err && !ctx.profile().paper) ctx.broker().complete_strand_resync(sync_gen);
        order_sync_ok = !had_err;
        return n;
    });
    if (!ctx.profile().paper && (!order_sync_ok || !ctx.broker().is_healthy()))
        invalidate_reconciliation(ctx, "券商連線或委託同步異常，庫存尚未核實。請重新同步。");
    stage(r, ctx, "reconcile", [&]() -> std::size_t {
        if (!order_sync_ok) return 0;  // V-P1-18: never reconcile after failed/degraded order_sync
        if (!ctx.profile().paper && !ctx.broker().is_healthy()) return 0;
        auto& rt2 = ctx.runtime();
        if (rt2.last_reconcile_mono && ctx.mono_ms() - *rt2.last_reconcile_mono < recon_every) return 0;
        rt2.last_reconcile_mono = ctx.mono_ms();
        const bool was_unverified = prev_cash_st == "unverified" || ctx.balance().unverified.has_value() ||
                                    ctx.balance().settlement_fallback_active || (had_prior_reconcile && cash_unverified);
        const Json recon = reconcile_positions(ctx);
        const auto& now_rep = ctx.last_cash_report();
        const bool recovered = was_unverified && now_rep.supported && now_rep.status != "unverified" &&
                               now_rep.status != "unavailable" && now_rep.status != "unsupported" &&
                               !ctx.balance().unverified.has_value() && !ctx.balance().settlement_fallback_active;
        if (recovered) ctx.emit(make_event("settlement_verified_recovered", recon));
        return 1 + route_reconcile_alerts(ctx, recon).size();  // M4 P1-6 main.py step 4 Telegram texts
    });
    // P1-04: on non-paper accounts, NEVER place or reprice automated orders when order_sync failed this cycle!
    const bool sync_allows_exec = ctx.profile().paper || order_sync_ok;
    stage(r, ctx, "open_mkt_reprice", [&]() -> std::size_t { return sync_allows_exec ? drive_open_mkt_reprices(ctx, gw).size() : 0; });
    stage(r, ctx, "intent_orders", [&] { return sync_intent_orders(ctx).size(); });
    stage(r, ctx, "typhoon", [&] { return update_tw_market_open_facts(ctx).size(); });
    stage(r, ctx, "disposition", [&] { return sync_disposition_holds(ctx).size(); });
    stage(r, ctx, "corporate_actions", [&] {
        record_tw_closes(ctx, ctx.session());
        return check_tw_corporate_actions(ctx).size();
    });
    stage(r, ctx, "bots", [&]() -> std::size_t { return sync_allows_exec ? evaluate_bots(ctx, gw).size() : 0; });
    stage(r, ctx, "position_protections", [&]() -> std::size_t { return sync_allows_exec ? evaluate_position_protections(ctx, gw).size() : 0; });
    stage(r, ctx, "etf_resume", [&]() -> std::size_t {
        return order_sync_ok ? etf::resume_pending_baskets(ctx, gw) : 0;
    });
    stage(r, ctx, "compensation", [&]() -> std::size_t { return sync_allows_exec ? process_compensation_queue(ctx, gw).size() : 0; });
    if (options.subscriptions) {
        stage(r, ctx, "subscriptions", [&]() -> std::size_t {
            const auto plan = plan_subscriptions(ctx, watchlist_symbols(ctx));
            if (!subscription_apply_needed(ctx, plan)) return 0;  // M4 P1-2: also after lost streams (epoch)
            apply_subscriptions(ctx, plan);
            return 1;
        });
    }
    ctx.runtime().monitor_cycles += 1;
    ctx.touch();  // the actor republishes the snapshot after the command
    r.elapsed_ms = ctx.mono_ms() - t0;
    return r;
}

// Completion collector of one run_cycle(): shared by the waiting caller and the dispatched strand tasks.
struct Monitor::Batch {
    std::mutex mu;
    std::condition_variable cv;
    std::size_t pending{0};
    std::map<core::BrokerType, std::optional<AccountCycleReport>> done;  // nullopt = not monitored this round

    void add() {
        const std::lock_guard<std::mutex> lock(mu);
        ++pending;
    }
    void complete(core::BrokerType account, std::optional<AccountCycleReport> r) {
        {
            const std::lock_guard<std::mutex> lock(mu);
            done[account] = std::move(r);
            if (pending > 0) --pending;
        }
        cv.notify_all();  // the batch outlives this call: every task holds its own shared_ptr
    }
};

namespace {

std::int64_t unix_ms_now() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

Monitor::TickCell* cell_of(Monitor::Shared& s, core::BrokerType account) {
    const auto idx = static_cast<std::size_t>(account);
    return idx < Monitor::kTickCells ? &s.cells[idx] : nullptr;
}

}  // namespace

Monitor::Monitor(AccountManager& manager, MonitorOptions options) : manager_(manager), options_(options) {}

Monitor::~Monitor() { stop(); }

std::vector<std::pair<core::BrokerType, bool>> Monitor::dispatch(const std::shared_ptr<Batch>& batch) {
    std::vector<std::pair<core::BrokerType, bool>> out;
    const core::BrokerType active = manager_.active_account();
    for (const auto account : manager_.accounts()) {
        TickCell* cell = cell_of(*shared_, account);
        if (cell == nullptr) continue;
        if (cell->in_flight.exchange(true)) {  // the previous cycle of this account is still on its strand
            cell->skipped_in_flight.fetch_add(1);
            log_event(core::LogLevel::Warn, "monitor_cycle_skipped_in_flight", {{"account", std::string(core::to_string(account))}});
            out.emplace_back(account, false);
            continue;
        }
        cell->last_dispatch_ms.store(unix_ms_now());
        if (batch) batch->add();
        auto rep = std::make_shared<std::optional<AccountCycleReport>>();
        auto cycle_ok = std::make_shared<bool>(false);
        auto elapsed = std::make_shared<std::int64_t>(0);
        try {
            // captures shared state + copies only (never `this`): safe to run after the Monitor is gone;
            // post_async_then wakes the waiter AFTER AccountActor::after_command() republishes the snapshot.
            manager_.actor(account).post_async_then(
                [shared = shared_, rep, cycle_ok, elapsed, account, foreground = account == active,
                 opts = options_](EngineContext& ctx, OrderGateway& gw) {
                    const std::int64_t t0 = ctx.mono_ms();
                    if (!shared->stopped.load(std::memory_order_acquire) && account_monitored_on_strand(ctx, foreground)) {
                        try {
                            *rep = run_account_cycle(ctx, gw, opts);
                            *cycle_ok = true;
                        } catch (const std::exception& e) {
                            rep->emplace().account = account;
                            (*rep)->errors.push_back(std::string("cycle: ") + e.what());
                        } catch (...) {
                            rep->emplace().account = account;
                            (*rep)->errors.emplace_back("cycle: unknown error");
                        }
                    } else {
                        *cycle_ok = true;
                    }
                    *elapsed = ctx.mono_ms() - t0;
                },
                [shared = shared_, batch, rep, cycle_ok, elapsed, account]() {
                    TickCell* c = cell_of(*shared, account);
                    if (*cycle_ok) {
                        if (*rep) {
                            c->cycles_done.fetch_add(1);
                            c->last_elapsed_ms.store(*elapsed);
                        }
                        c->last_done_ms.store(unix_ms_now());
                    }
                    c->in_flight.store(false, std::memory_order_release);
                    if (batch) batch->complete(account, std::move(*rep));
                });
            out.emplace_back(account, true);
        } catch (const std::exception& e) {  // the account vanished between accounts() and actor()
            cell->in_flight.store(false, std::memory_order_release);
            AccountCycleReport r;
            r.account = account;
            r.errors.push_back(std::string("cycle: ") + e.what());
            if (batch) batch->complete(account, std::move(r));
            out.emplace_back(account, true);
        }
    }
    cycles_.fetch_add(1);
    return out;
}

std::size_t Monitor::dispatch_cycle() {
    std::size_t n = 0;
    for (const auto& [account, dispatched] : dispatch(nullptr)) n += dispatched ? 1U : 0U;
    return n;
}

std::vector<AccountCycleReport> Monitor::run_cycle() { return run_cycle_for(std::chrono::milliseconds(std::max<std::int64_t>(options_.cycle_wait_ms, 0))); }

std::vector<AccountCycleReport> Monitor::run_cycle_for(std::chrono::milliseconds wait) {
    auto batch = std::make_shared<Batch>();
    const auto plan = dispatch(batch);
    std::map<core::BrokerType, std::optional<AccountCycleReport>> done;
    {
        std::unique_lock<std::mutex> lock(batch->mu);
        batch->cv.wait_for(lock, wait, [&] { return batch->pending == 0; });
        done = batch->done;  // a late task still writes into the batch (its own shared_ptr), never into `done`
    }
    std::vector<AccountCycleReport> out;
    for (const auto& [account, dispatched] : plan) {
        if (!dispatched) {
            AccountCycleReport r;
            r.account = account;
            r.skipped_in_flight = true;
            out.push_back(std::move(r));
            continue;
        }
        const auto it = done.find(account);
        if (it == done.end()) {
            AccountCycleReport r;
            r.account = account;
            r.timed_out = true;
            out.push_back(std::move(r));
        } else if (it->second) {
            out.push_back(*it->second);
        }
    }
    return out;
}

std::vector<AccountTickInfo> Monitor::account_ticks() const {
    std::vector<AccountTickInfo> out;
    for (std::size_t i = 0; i < kTickCells; ++i) {
        const TickCell& c = shared_->cells[i];
        AccountTickInfo t;
        t.account = static_cast<core::BrokerType>(i);
        t.in_flight = c.in_flight.load();
        t.last_dispatch_ms = c.last_dispatch_ms.load();
        t.last_done_ms = c.last_done_ms.load();
        t.last_elapsed_ms = c.last_elapsed_ms.load();
        t.cycles_done = c.cycles_done.load();
        t.skipped_in_flight = c.skipped_in_flight.load();
        out.push_back(t);
    }
    return out;
}

std::vector<EngineEvent> Monitor::evaluate_symbol_event(core::BrokerType account, const std::string& symbol) {
    return manager_.actor(account).post_sync([&symbol](EngineContext& ctx, OrderGateway& gw) {
        const EngineContext::SettingsSnapshot settings_once(ctx);  // same per-evaluation snapshot as the dispatcher
        return evaluate_symbol(ctx, gw, symbol);
    });
}

void Monitor::start() {
    if (running_.exchange(true)) return;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        stop_requested_ = false;
    }
    shared_->stopped.store(false, std::memory_order_release);
    if (options_.eval_mode == core::EvalMode::Event) {
        // M5: quote push -> coalesced per-account strand evaluation (the actors exist: AccountManager::start() ran)
        market::QuoteBoard* board = manager_.quote_board();
        market::QuoteBoard* sim_board = manager_.sim_quote_board();
        auto d = std::make_unique<EventDispatcher>(board, [&m = manager_] { return m.active_account(); }, sim_board);
        for (const auto a : manager_.accounts()) d->add_account(manager_.actor(a));
        d->start();
        log_event(core::LogLevel::Info, "event_dispatcher_started",
                  {{"accounts", static_cast<std::int64_t>(d->accounts())}, {"quote_board", board != nullptr},
                   {"poll_interval_ms", options_.interval_ms}});
        events_ = std::move(d);
    }
    thread_ = std::thread([this] { loop(); });
}

void Monitor::stop() {
    if (events_) events_->stop();  // M5: FIRST - no tick reaches a strand once the actors start to go away
    shared_->stopped.store(true, std::memory_order_release);  // queued cycles skip their work from here on
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        stop_requested_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    running_.store(false);
}

void Monitor::loop() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (stop_requested_) return;
        }
        // Poll10s AND Event: in event mode this periodic cycle is the safety net (health, reconcile, sync, close-out,
        // protections, subscriptions + a full bot / queue pass) while the dispatcher handles ticks between polls
        try {
            (void)dispatch_cycle();  // never waits for a slow account: the next round skips it while in flight
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Error, "monitor_cycle_failed", {{"error", std::string(e.what())}});
        }
        // Audit P1-3: refresh cached live USD/TWD FX rate off-strand & off-HTTP (600 s TTL, no-op when offline).
        manager_.refresh_fx_rates_off_strand(&shared_->stopped);
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_for(lock, std::chrono::milliseconds(std::max<std::int64_t>(options_.interval_ms, 10)), [this] { return stop_requested_; });
        if (stop_requested_) return;
    }
}

}  // namespace gt::engine
