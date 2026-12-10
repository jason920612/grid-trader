// GridTrader route C - M4-B monitor (main.py background loops + strategy_engine.py evaluate_all_bots ordering).
//
//   cycle      every monitored account, eval_mode = Poll10s (every 10 s by default), on its own strand:
//                0 broker health (M4 P1-1: check_session_health / ensure_connected, unhealthy / recovered / CA alerts)
//                1 deferred unsent rollbacks          2 reconcile (every reconcile_interval_minutes, 60 s while a
//                  mismatch is open; Telegram mismatch / recovered / cash auto-sync texts) + corrupt-row alerts
//                3 broker order sync (+ session close-out, cancel retries, vanished orders)
//                4 linked intent orders (expired / closure-cancelled manual orders roll forward)
//                5 protections: TW open facts (typhoon), disposition holds, 13:35 close capture + corporate actions
//                6 bots (TW resting / US touch / trailing exit), 7 compensation queue (intents, spot, comp tasks)
//                8 quote subscriptions (diffed, stream-capped)          -> the actor republishes the snapshot
//              Each stage is isolated: one failing stage never stops the next one (errors reported per cycle).
//   event      evaluate_symbol_event(account, symbol) runs exactly the per-symbol part (bots + queued intents of that
//              symbol) on the account strand.  M5 eval_mode = Event: start() also starts an EventDispatcher on the
//              manager's QuoteBoard - every accepted tick / bidask of a watched symbol is coalesced per account and
//              evaluated on that account's strand within the same millisecond (event_dispatcher.hpp) - while the
//              periodic cycle KEEPS running every interval_ms as the safety net (broker health, reconcile, order
//              sync, close-out, 08:30 resting, typhoon, disposition, corporate actions, subscriptions, and a full bot
//              / queue pass).  stop() stops the dispatcher FIRST (no tick reaches a strand afterwards).
//   M4-Fix-2 P1-19  per-account cycles are DISPATCHED concurrently (post_async onto each account's own strand; the
//              monitored check runs there too), so a slow account (simulation login / sync) never delays a live
//              account's exits.  A per-account in-flight guard skips an account whose previous cycle is still running
//              (counted + reported skipped_in_flight).  The background loop only dispatches; run_cycle() dispatches
//              and waits (bounded by cycle_wait_ms) for the reports.  Dispatched tasks capture shared state only
//              (never the Monitor): stop() / destruction never leaves a task pointing into freed Monitor memory, and
//              a task queued after stop() skips its cycle.  account_ticks() exposes per-account last-tick atomics.
#pragma once

#include "engine/order_gateway.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace gt::engine {

class AccountManager;
class EventDispatcher;

struct MonitorOptions {
    core::EvalMode eval_mode{core::EvalMode::Poll10s};  // Event: + the quote-push dispatcher (the poll keeps running)
    std::int64_t interval_ms{10'000};
    bool subscriptions{true};
    bool broker_health{true};  // M4 P1-1: probe / ensure_connected non-paper brokers every cycle (main.py step 0)
    std::int64_t cycle_wait_ms{30'000};  // M4-Fix-2 P1-19: run_cycle()'s bounded wait for the dispatched cycles
};

struct AccountCycleReport {
    core::BrokerType account{core::BrokerType::Paper};
    std::vector<std::string> stages;  // stages that ran, in order
    std::vector<std::string> errors;  // "stage: error" of isolated failures
    std::int64_t events{0};
    std::int64_t elapsed_ms{0};
    bool skipped_in_flight{false};  // M4-Fix-2: the previous cycle of this account was still running - not dispatched
    bool timed_out{false};          // M4-Fix-2: dispatched, still running when run_cycle()'s wait ended
};

// M4-Fix-2 P1-19: per-account last-tick info (atomics, cheap to read from any thread).  Wall-clock Unix ms, 0 = never.
struct AccountTickInfo {
    core::BrokerType account{core::BrokerType::Paper};
    bool in_flight{false};
    std::int64_t last_dispatch_ms{0};
    std::int64_t last_done_ms{0};
    std::int64_t last_elapsed_ms{0};
    std::uint64_t cycles_done{0};
    std::uint64_t skipped_in_flight{0};
};

// One full Poll10s pass over ONE account (must run on its strand).
AccountCycleReport run_account_cycle(EngineContext& ctx, OrderGateway& gw, const MonitorOptions& options);
// The per-symbol core shared by the poll loop and eval_mode = Event.
std::vector<EngineEvent> evaluate_symbol(EngineContext& ctx, OrderGateway& gw, const std::string& symbol);

class Monitor {
public:
    Monitor(AccountManager& manager, MonitorOptions options);
    ~Monitor();
    Monitor(const Monitor&) = delete;
    Monitor& operator=(const Monitor&) = delete;

    // Dispatches one cycle per account and waits (<= options().cycle_wait_ms) for them: one report per monitored
    // account that finished, plus skipped_in_flight / timed_out reports.  Ordered like AccountManager::accounts().
    std::vector<AccountCycleReport> run_cycle();
    std::vector<AccountCycleReport> run_cycle_for(std::chrono::milliseconds wait);
    // Fire-and-forget dispatch (the background loop); returns the number of accounts dispatched.
    std::size_t dispatch_cycle();
    std::vector<EngineEvent> evaluate_symbol_event(core::BrokerType account, const std::string& symbol);
    void start();
    void stop();
    [[nodiscard]] bool running() const noexcept { return running_.load(); }
    [[nodiscard]] std::uint64_t cycles() const noexcept { return cycles_.load(); }
    [[nodiscard]] const MonitorOptions& options() const noexcept { return options_; }
    [[nodiscard]] std::vector<AccountTickInfo> account_ticks() const;
    // M5: the quote-push dispatcher of eval_mode = Event (nullptr in Poll10s / before start()); kept after stop() for
    // its counters.
    [[nodiscard]] EventDispatcher* event_dispatcher() noexcept { return events_.get(); }

    struct TickCell {
        std::atomic<bool> in_flight{false};
        std::atomic<std::int64_t> last_dispatch_ms{0};
        std::atomic<std::int64_t> last_done_ms{0};
        std::atomic<std::int64_t> last_elapsed_ms{0};
        std::atomic<std::uint64_t> cycles_done{0};
        std::atomic<std::uint64_t> skipped_in_flight{0};
    };
    static constexpr std::size_t kTickCells = 7;  // core::BrokerType values 0..6
    struct Shared {
        std::atomic<bool> stopped{false};
        std::array<TickCell, kTickCells> cells;
    };
    struct Batch;

private:
    void loop();
    // (account, dispatched) in accounts() order; dispatched == false: skipped by the in-flight guard.  batch may be null.
    std::vector<std::pair<core::BrokerType, bool>> dispatch(const std::shared_ptr<Batch>& batch);
    AccountManager& manager_;
    MonitorOptions options_;
    std::shared_ptr<Shared> shared_ = std::make_shared<Shared>();
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> cycles_{0};
    std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_requested_{false};
    std::thread thread_;
    std::unique_ptr<EventDispatcher> events_;  // M5 eval_mode = Event
};

}  // namespace gt::engine
