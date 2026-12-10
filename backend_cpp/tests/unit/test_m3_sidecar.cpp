// M3 sidecar process + NDJSON JSON-RPC + supervisor against the REAL broker_sidecar/fake_sidecar.py child process
// (Windows: loopback TCP + Job Object; Linux: 0600 Unix socket + PDEATHSIG + process group):
//   stdin one-time token, ready.pid == hello.pid, live-tier firewall (script name AND hello sdk "fake-shioaji"),
//   unsolicited evt.tick / evt.order / evt.trades, order.place timeout -> outcome unknown and NEVER re-sent,
//   ValidationError -> unknown, pre-SDK refusals -> not sent, watchdog restart of a frozen / killed sidecar,
//   zero orphan processes (incl. a grandchild) after stop / destruction.
#include "doctest_include.hpp"

#include "broker/sidecar_process.hpp"
#include "broker/sidecar_rpc.hpp"
#include "broker/sidecar_supervisor.hpp"
#include "core/clock.hpp"
#include "m3_env.hpp"

#include <atomic>
#include <fstream>
#include <mutex>
#include <random>
#include <vector>

using namespace gt;
using namespace gt::broker;

namespace {

struct Events {
    std::mutex mu;
    std::vector<std::pair<std::string, FeedJson>> list;
    void add(const std::string& m, const FeedJson& p) {
        const std::lock_guard<std::mutex> lock(mu);
        list.emplace_back(m, p);
    }
    bool has(const std::function<bool(const std::string&, const FeedJson&)>& pred) {
        const std::lock_guard<std::mutex> lock(mu);
        for (const auto& [m, p] : list) {
            if (pred(m, p)) return true;
        }
        return false;
    }
};

FeedJson order(const std::string& sid, std::int64_t qty = 1, const char* lot = "Common") {
    FeedJson p = FeedJson::object();
    p["session_id"] = sid;
    p["code"] = "2330";
    p["action"] = "Buy";
    p["price_type"] = "LMT";
    p["time_in_force"] = "ROD";
    p["order_lot"] = lot;
    p["order_cond"] = "Cash";
    p["price"] = "2255";
    p["quantity"] = qty;
    return p;
}

FeedJson obj(std::initializer_list<std::pair<const char*, FeedJson>> kv) {
    FeedJson j = FeedJson::object();
    for (const auto& [k, v] : kv) j[k] = v;
    return j;
}

std::int64_t place_calls(SidecarRpc& rpc) { return rpc.call("fake.state", FeedJson::object())->at("place_calls").get<std::int64_t>(); }

}  // namespace

TEST_SUITE("m3.sidecar.process") {
    TEST_CASE("live-tier firewall: never fake_sidecar.py, never extra arguments") {
        SidecarConfig live = m3test::sim_config();
        live.tier = SidecarTier::Live;
        const auto refused = SidecarProcess::check_live_firewall(live);
        REQUIRE(refused.has_value());
        CHECK(refused->find("fake_sidecar.py") != std::string::npos);
        SidecarProcess p(live);
        const auto r = p.start();
        REQUIRE_FALSE(r.has_value());
        CHECK(p.pid() == 0);  // refused before anything was spawned
        live.script = m3test::real_script();
        live.extra_args = {"--scenario", "fill"};
        CHECK(SidecarProcess::check_live_firewall(live).has_value());
        live.extra_args.clear();
        CHECK_FALSE(SidecarProcess::check_live_firewall(live).has_value());
        CHECK_FALSE(SidecarProcess::check_live_firewall(m3test::sim_config()).has_value());
        CHECK(SidecarProcess::new_token().size() == 43U);  // 256-bit urlsafe base64
        CHECK(SidecarProcess::new_token() != SidecarProcess::new_token());
    }

    TEST_CASE("handshake, unsolicited events, timeout = outcome unknown never re-sent, error mapping") {
        SidecarProcess proc(m3test::sim_config());
        const auto ep = proc.start();
        REQUIRE_MESSAGE(ep.has_value(), (ep ? std::string() : ep.error()));
        CHECK(ep->tier == "sim");
        Events ev;
        SidecarRpc rpc;
        rpc.set_event_handler([&ev](const std::string& m, const FeedJson& p) { ev.add(m, p); });
        const auto hello = rpc.connect(*ep, "test_m3_sidecar");
        REQUIRE_MESSAGE(hello.has_value(), (hello ? std::string() : hello.error()));
        CHECK((*hello)["pid"].get<std::int64_t>() == ep->pid);  // ready.pid == hello.pid
        CHECK((*hello)["protocol_version"] == "1.1");
        CHECK((*hello)["sdk"]["name"] == "fake-shioaji");
        CHECK_FALSE(SidecarSupervisor::validate_hello(SidecarTier::Sim, *hello, ep->pid).has_value());
        const auto live_refusal = SidecarSupervisor::validate_hello(SidecarTier::Live, *hello, ep->pid);
        REQUIRE(live_refusal.has_value());
        CHECK(SidecarSupervisor::validate_hello(SidecarTier::Sim, *hello, ep->pid + 1).has_value());
        const auto opened = rpc.call("session.open", obj({{"api_key", "K"}, {"secret_key", "S"}, {"simulation", true}}));
        REQUIRE(opened.has_value());
        const std::string sid = (*opened)["session_id"].get<std::string>();
        CHECK((*opened)["us_account"]["account_id"] == "H000001");
        REQUIRE(rpc.call("fake.configure", obj({{"tick_interval_ms", 5}})).has_value());
        REQUIRE(rpc.call("quote.subscribe", obj({{"session_id", sid}, {"code", "2330"}})).has_value());
        CHECK(m3test::wait_for([&] { return ev.has([](const std::string& m, const FeedJson& p) { return m == "evt.tick" && p["simtrade"] == false; }); }));
        const auto placed = rpc.call("order.place", order(sid, 2));
        REQUIRE(placed.has_value());
        const std::string oid = (*placed)["order_id"].get<std::string>();
        CHECK(m3test::wait_for([&] {
            return ev.has([&](const std::string& m, const FeedJson& p) { return m == "evt.trades" && p["event"]["quantity"] == 2; }) &&
                   ev.has([&](const std::string& m, const FeedJson& p) { return m == "evt.order" && p["event"]["order"]["id"] == oid; });
        }));
        CHECK(place_calls(rpc) == 1);
        // order.place without a reply: per-call deadline, outcome UNKNOWN, never re-sent
        REQUIRE(rpc.call("fake.configure", obj({{"order_mode", "timeout"}})).has_value());
        const auto t0 = std::chrono::steady_clock::now();
        const auto timed_out = rpc.call("order.place", order(sid), 1'500);
        REQUIRE_FALSE(timed_out.has_value());
        CHECK(timed_out.error().timeout);
        CHECK(timed_out.error().outcome_unknown());
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
        std::this_thread::sleep_for(std::chrono::milliseconds(1'500));
        CHECK(place_calls(rpc) == 2);  // exactly one more request reached the sidecar
        CHECK(rpc.stats().timeouts == 1U);
        // pydantic ValidationError (not an SDK class) -> unknown; SystemMaintenance (SDK) -> not sent
        REQUIRE(rpc.call("fake.configure", obj({{"order_mode", "sdk_validation_error"}})).has_value());
        auto e = rpc.call("order.place", order(sid));
        REQUIRE_FALSE(e.has_value());
        CHECK(e.error().exc_type() == "ValidationError");
        CHECK(e.error().outcome_unknown());
        REQUIRE(rpc.call("fake.configure", obj({{"order_mode", "sdk_maintenance"}})).has_value());
        e = rpc.call("order.place", order(sid));
        REQUIRE_FALSE(e.has_value());
        CHECK_FALSE(e.error().outcome_unknown());
        e = rpc.call("order.place", order(sid, 500));  // 500 lots: refused before the SDK
        REQUIRE_FALSE(e.has_value());
        CHECK(e.error().code == -32602);
        CHECK_FALSE(e.error().outcome_unknown());
        // stdin EOF / destruction: the sidecar and its grandchild are gone
        const std::int64_t child_pid =
            m3test::spawn_grandchild([&](const FeedJson& p) { return rpc.call("fake.inject", p).has_value(); });
        REQUIRE(child_pid > 0);
        const std::int64_t pid = proc.pid();
        CHECK(SidecarProcess::process_alive(child_pid));
        rpc.close();
        proc.stop();
        CHECK(m3test::wait_for([&] { return !SidecarProcess::process_alive(pid) && !SidecarProcess::process_alive(child_pid); }));
        CHECK_FALSE(rpc.call("sys.ping", FeedJson::object()).has_value());
    }

    TEST_CASE("hello firewall end to end: a LIVE tier refuses fake-shioaji even disguised as sidecar.py") {
        std::random_device rd;
        const auto dir = std::filesystem::temp_directory_path() / ("gt_m3_disguise_" + std::to_string(rd()));
        std::filesystem::create_directories(dir);
        {
            std::ofstream w(dir / "sidecar.py", std::ios::binary);
            const auto fake = m3test::fake_script().generic_u8string();
            w << "import runpy, sys\nFAKE = r'" << std::string(fake.begin(), fake.end())
              << "'\nsys.argv[0] = FAKE\nrunpy.run_path(FAKE, run_name='__main__')\n";
        }
        core::SystemClock clock;
        SupervisorOptions o = m3test::sim_supervisor();
        o.process.tier = SidecarTier::Live;
        o.process.script = dir / "sidecar.py";
        SidecarSupervisor sup(o, clock);
        const auto r = sup.start();
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().find("fake-shioaji") != std::string::npos);
        CHECK_FALSE(sup.ready());
        sup.stop();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
}

TEST_SUITE("m3.sidecar.supervisor") {
    TEST_CASE("watchdog: a frozen sidecar is killed and restarted; restart hooks run; zero orphans") {
        core::SystemClock clock;
        SidecarSupervisor sup(m3test::sim_supervisor(300), clock);
        std::atomic<int> restarted{0};
        sup.add_restart_handler("t", [&](int) { restarted.fetch_add(1); });
        const auto hello = sup.start();
        REQUIRE_MESSAGE(hello.has_value(), (hello ? std::string() : hello.error()));
        const std::int64_t pid1 = sup.pid();
        const std::int64_t child_pid =
            m3test::spawn_grandchild([&](const FeedJson& p) { return sup.call("fake.inject", p).has_value(); });
        REQUIRE(child_pid > 0);
        CHECK(SidecarProcess::process_alive(child_pid));
        REQUIRE(sup.call("fake.inject", obj({{"fault", "freeze"}})).has_value());  // even sys.ping stops answering
        REQUIRE(m3test::wait_for([&] { return restarted.load() >= 1 && sup.ready(); }, 30'000));
        CHECK(sup.generation() == 2);
        CHECK(sup.pid() != pid1);
        CHECK(m3test::wait_for([&] { return !SidecarProcess::process_alive(pid1) && !SidecarProcess::process_alive(child_pid); }));
        CHECK(sup.call("sys.ping", FeedJson::object()).has_value());
        const std::int64_t pid2 = sup.pid();
        sup.kill_process_for_test();  // crash
        REQUIRE(m3test::wait_for([&] { return restarted.load() >= 2 && sup.ready(); }, 30'000));
        CHECK(sup.restarts() == 2);
        const std::int64_t pid3 = sup.pid();
        CHECK(pid3 != pid2);
        sup.stop();
        CHECK(m3test::wait_for([&] { return !SidecarProcess::process_alive(pid3); }));
        CHECK_FALSE(sup.ready());
    }
}
