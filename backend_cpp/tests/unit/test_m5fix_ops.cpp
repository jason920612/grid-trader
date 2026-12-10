// M5-Fix group OPS regressions (P1-F P2-3 P2-6 P2-9 P2-17: cross-engine instance lock, dispatcher wake-ups, CLI clamp,
// startup / shutdown order).
//   P1-F   InstanceLock::acquire also refuses a data dir whose engine DB (grid_trader.db, a ledger, the K-bar cache the
//          Python backend keeps open) ANOTHER process holds, releasing the lock; AppServer binds its port before the
//          DataStore, so a port collision leaves no DB file behind.  A DB held by this very process does not count.
//   P2-9   AppServer::start() serves HTTP right after recovery, before the broker logins and the monitor.
//   P2-6   --eval-mode event refuses --poll-interval-ms > 60000 (exit 2); poll10s keeps 100..86400000.
//   P2-3   a drain post that throws leaves no symbol dirty: the next tick of that symbol schedules + is evaluated.
//   P2-17  AccountManager::shutdown quiesces each actor (callback gate closed, strand drained, callbacks unwired on
//          the strand) before destroying it: a broker push racing the shutdown never runs on a dying actor.
#include "m5fix_ops_support.hpp"

#include <atomic>
#include <future>
#include <thread>
#include <variant>

// >>> M5-Fix P1-F
namespace m5fix_p1f {
using namespace m5fix_ops;

TEST_CASE("M5-Fix P1-F: a data dir whose DB another process holds is refused; a port collision fails before any DB file") {
    SUBCASE("another process (the Python backend) holds grid_trader.db / a ledger / the K-bar cache open") {
        for (const char* name : {"grid_trader.db", "grid_trader_shioaji_live.db", "market_kbar_cache.sqlite3"}) {
            CAPTURE(name);
            TempDir dir;
            DbHolder py(dir.path() / name);
            REQUIRE_MESSAGE(py.ready(), py.error());
            std::string first;
            std::string second;
            try {
                (void)storage::InstanceLock::acquire(dir.path());  // pre-fix: acquired (the lock file alone was checked)
            } catch (const storage::InstanceLockBusy& e) {
                first = e.what();
            }
            CHECK(first.find("PID=" + std::to_string(py.pid())) != std::string::npos);
            CHECK(first.find("請先停止 Python 或既有 GridTrader 服務") != std::string::npos);
            // the refusal released .gridtrader.lock: a retry meets the DB holder again, never "lock is held"
            try {
                (void)storage::InstanceLock::acquire(dir.path());
            } catch (const storage::InstanceLockBusy& e) {
                second = e.what();
            }
            CHECK(second == first);
            CHECK_THROWS_AS((void)api::AppServer(ops_config(dir.path())), storage::InstanceLockBusy);  // the engine too
            py.stop();  // the holder exits: the directory is free again
            const auto lock = storage::InstanceLock::acquire(dir.path());
            CHECK(lock.held());
        }
    }
    SUBCASE("a port collision throws before the DataStore opens or creates any SQLite file") {
        BusyPort busy;
        TempDir dir;
        const auto data = dir.path() / "fresh";
        auto cfg = ops_config(data);
        cfg.port = busy.port();
        CHECK_THROWS([&cfg] {
            api::AppServer srv(cfg);  // pre-fix: the constructor created grid_trader.db + the K-bar cache ...
            srv.start();              // ... and only start() hit the bind
        }());
        CHECK(dir_files(data) == std::vector<std::string>{storage::InstanceLock::kFileName});
        const auto lock = storage::InstanceLock::acquire(data);  // the failed constructor released the lock
        CHECK(lock.held());
    }
}

}  // namespace m5fix_p1f
// <<< M5-Fix P1-F

namespace {

using namespace m5fix_ops;

TEST_CASE("M5-Fix P1-F: DBs held by THIS process (an in-process engine restart) do not count; a free dir locks") {
    TempDir dir;
    {
        auto a = std::make_unique<api::AppServer>(ops_config(dir.path()));
        a->start();
        a->stop();  // releases the lock; the stopped object still holds its DataStore (every DB file open)
        REQUIRE(dir_files(dir.path()).size() > 2);
        api::AppServer b(ops_config(dir.path()));  // same process: skipped (Linux own pid / Windows kernel holder list)
        b.start();
        CHECK(b.port() != 0);
        b.stop();
    }
    const auto lock = storage::InstanceLock::acquire(dir.path());  // nothing open any more
    CHECK(lock.held());
}

// ------------------------------------------------------------------------------------------------------- P2-9
TEST_CASE("M5-Fix P2-9: HTTP answers (health + the emergency kill latch) while a startup broker login still blocks") {
    TempDir dir;
    auto slow = std::make_shared<SlowLoginBroker>(BrokerType::ShioajiLive);
    auto cfg = ops_config(dir.path());
    cfg.monitor = true;  // start() then waits in monitored_accounts() behind the login on the live strand
    cfg.poll_interval_ms = 60'000;
    cfg.broker_override = [slow](BrokerType a) -> std::shared_ptr<broker::IBroker> {
        if (a == BrokerType::ShioajiLive) return slow;
        return std::make_shared<MockBroker>(a);
    };
    api::AppServer srv(cfg);
    srv.context().store.secrets().save_all({{"shioaji_api_key", "K"}, {"shioaji_secret_key", "S"}}, "shioaji_live");
    auto starting = std::async(std::launch::async, [&srv] { srv.start(); });
    REQUIRE(slow->wait_in_login(std::chrono::seconds(20)));
    const std::uint16_t port = srv.port();
    auto health = std::async(std::launch::async, [port] { return local_call(port, "GET", "/api/health", "", ""); });
    auto kill = std::async(std::launch::async, [port] { return local_call(port, "POST", "/api/kill-switch", R"({"enabled":true})", "shioaji_live"); });
    // pre-fix: http_->start() ran only after start_monitor + monitored_accounts(), i.e. after the login returned -
    // both requests sat in the listen backlog for the whole login
    const bool health_served = health.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    CHECK(health_served);
    const bool latched = eventually([&] { return srv.manager().actor(BrokerType::ShioajiLive).kill_latched(); }, 10'000);
    CHECK(latched);
    CHECK(slow->in_login());  // ... all of it while the login still blocked start()
    if (health_served) CHECK(health.get().status == 200);
    slow->release();
    starting.get();
    CHECK(kill.get().status == 200);  // the strand sweep ran once the login returned
    CHECK(srv.context().monitor_running());
    srv.stop();
}

// ------------------------------------------------------------------------------------------------------- P2-6
TEST_CASE("M5-Fix P2-6: --eval-mode event caps --poll-interval-ms at 60000 (exit 2); poll10s keeps 100..86400000") {
    const storage::EnvLookup no_env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
    const auto parse = [&no_env](std::vector<std::string> v) {
        v.insert(v.begin(), "gridtrader_cpp");
        return api::parse_server_args(v, no_env);
    };
    for (const auto& args : {std::vector<std::string>{"--eval-mode", "event", "--poll-interval-ms", "60001"},
                             std::vector<std::string>{"--poll-interval-ms", "86400000", "--eval-mode", "event"}}) {
        const auto r = parse(args);
        const auto* err = std::get_if<api::ServerArgsError>(&r);
        REQUIRE(err != nullptr);  // pre-fix: accepted - a safety-net cycle up to 24 h apart in event mode
        CHECK(err->exit_code == 2);
        CHECK(err->message.find("100..60000") != std::string::npos);
    }
    for (const long long ms : {100LL, 60'000LL}) {  // test_m5_event_live passes 60000: still valid
        const auto r = parse({"--eval-mode", "event", "--poll-interval-ms", std::to_string(ms)});
        REQUIRE(std::holds_alternative<api::ServerArgs>(r));
        CHECK(std::get<api::ServerArgs>(r).poll_ms == ms);
    }
    const auto poll = parse({"--poll-interval-ms", "86400000"});  // poll10s keeps its full range
    REQUIRE(std::holds_alternative<api::ServerArgs>(poll));
    CHECK(std::get<api::ServerArgs>(poll).poll_ms == 86'400'000);
    CHECK(std::holds_alternative<api::ServerArgsError>(parse({"--eval-mode", "event", "--poll-interval-ms", "99"})));
}

// ------------------------------------------------------------------------------------------------------- P2-3
TEST_CASE("M5-Fix P2-3: a failed drain post never strands a dirty symbol - its next tick is evaluated") {
    EventRig rig(ny("2026-12-07", 11), {BrokerType::Paper});
    rig.mgr->start();
    rig.set_cash(BrokerType::Paper, "100000");
    (void)rig.make_bot(BrokerType::Paper, "SMH", "3000", "120");  // watches SMH; T1 = 114 (the prices below never buy)
    rig.start_monitor();                                          // EvalMode::Event, 60 s safety-net poll
    auto& ev = rig.events();
    REQUIRE(eventually([&] {
        const auto w = rig.actor(BrokerType::Paper).watchers();
        return w && w->watches("SMH");
    }, 5'000));
    const auto reached = [&] {  // drains that reached evaluate_symbol for SMH (evaluated or isolated failure)
        const auto s = ev.stats(BrokerType::Paper);
        return s.symbols_evaluated + s.evaluation_errors;
    };
    const auto base = reached();
    const auto batches = ev.stats(BrokerType::Paper).batches_dispatched;
    ev.fail_next_posts_for_test(1);
    REQUIRE(push_tick(rig.board, "SMH", "118", rig.now()));  // marked dirty, then posting its drain throws
    CHECK(ev.stats(BrokerType::Paper).batches_dispatched == batches + 1);
    CHECK(ev.backlog() == 0);  // pre-fix: SMH stayed dirty with no drain queued
    REQUIRE(push_tick(rig.board, "SMH", "119", rig.now() + 1));
    // pre-fix: the tick hit "already dirty" (coalesced) and never scheduled - SMH was never evaluated again
    CHECK(eventually([&] { return reached() > base; }, 5'000));
    CHECK(eventually([&] { return ev.backlog() == 0; }, 5'000));
    CHECK(ev.stats(BrokerType::Paper).batches_dispatched == batches + 2);
}

// ------------------------------------------------------------------------------------------------------ P2-17
TEST_CASE("M5-Fix P2-17: a broker push racing AccountManager::shutdown never runs on an actor being destroyed") {
    SUBCASE("a sync trigger fired while the shutdown waits on the account strand") {
        PushRig r;
        const auto trigger = r.brk->trigger();
        REQUIRE(trigger);
        StrandPark park(r.mgr->actor(BrokerType::ShioajiLive));
        REQUIRE(park.wait_parked());
        r.brk->hold_syncs_until_unwired();
        auto stopping = std::async(std::launch::async, [&r] { r.mgr->shutdown(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(200));  // the shutdown now waits behind the parked command
        // the broker's sync thread fires mid-shutdown.  Pre-fix: it posted behind the drain and its sync ran while
        // ~AccountActor unwired + freed the context (a late sync, then a use-after-free)
        trigger();
        park.release();
        stopping.get();
        CHECK(r.brk->late_syncs() == 0);
        trigger();  // a callback copy the broker still holds after the shutdown: inert
        CHECK(r.brk->late_syncs() == 0);
    }
    SUBCASE("stress (meant for TSan / ASan): pushes from a broker thread during every shutdown") {
        for (int round = 0; round < 10; ++round) {
            PushRig r;
            const auto trigger = r.brk->trigger();
            const auto order_cb = r.brk->order_callback();
            REQUIRE(trigger);
            REQUIRE(order_cb);
            std::atomic<bool> go{true};
            std::thread pusher([&] {
                broker::BrokerTradeStatus st;
                st.broker_order_id = "B-217";
                st.status = broker::TradeStatus::Submitted;
                st.order_qty = Shares::of(1);
                while (go.load()) {
                    trigger();
                    order_cb(st);
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                }
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            r.mgr->shutdown();
            go.store(false);
            pusher.join();
            CHECK(r.brk->late_syncs() == 0);
        }
    }
}

}  // namespace
