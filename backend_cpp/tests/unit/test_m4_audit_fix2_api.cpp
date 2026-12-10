// M4-Fix-2 red-team audit wave 2, HTTP / process group - regression tests:
//   P1-18  GET /api/health is computed from the published AccountSnapshot + the kill-latch marker (never posts to a
//          strand): it answers fast with every engine thread / strand blocked.  The emergency kill routes run on
//          HttpServer's reserved priority lane: accepted + latched (marker on disk) while every regular worker is
//          saturated, and the PIN guard still applies there.
//   P1-20  storage::InstanceLock (<data_dir>/.gridtrader.lock): second acquire refused, separate dirs fine, release
//          -> re-acquire, CJK path; AppServer refuses a second engine on a locked data dir before opening any
//          ledger; a port conflict throws from the constructor before any SQLite file is opened (M5-Fix P1-F).
//   P2-27  ws::FrameParser keeps its buffer bounded across many frames that straddle reads.
//   P2-28  HEAD: accurate content-length, no body bytes.
//   P2-30  ledger CSV: free-text cells starting with = + - @ TAB CR are neutralized; numeric cells are untouched.
#include "m4c_api_support.hpp"

#include "api/app_router.hpp"
#include "api/dto.hpp"
#include "api/http_server.hpp"
#include "api/ws.hpp"
#include "storage/instance_lock.hpp"
#include "storage/kill_marker.hpp"
#include "storage/sqlite.hpp"

#include <asio.hpp>

#include <array>
#include <condition_variable>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

using namespace m4capi;
using namespace std::chrono_literals;
namespace api = gt::api;
namespace core = gt::core;
namespace storage = gt::storage;
namespace engine = gt::engine;
using core::BrokerType;

namespace {

// Blocks every engine thread: one parked task per account strand (the pool has 4 threads, so the remaining strands
// cannot run either).  open() releases them; the destructor always does.
struct StrandGate {
    struct State {
        std::mutex mu;
        std::condition_variable cv;
        bool open{false};
        std::atomic<int> entered{0};
    };
    std::shared_ptr<State> st = std::make_shared<State>();
    explicit StrandGate(api::AppServer& srv) {
        for (const auto a : storage::kAccountIds) {
            if (!srv.manager().has(a)) continue;
            srv.manager().actor(a).post_async([s = st](engine::EngineContext&, engine::OrderGateway&) {
                s->entered.fetch_add(1);
                std::unique_lock<std::mutex> lock(s->mu);
                s->cv.wait_for(lock, 90s, [&s] { return s->open; });
            });
        }
    }
    bool wait_parked(int n) const {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (st->entered.load() < n) {
            if (std::chrono::steady_clock::now() > deadline) return false;
            std::this_thread::sleep_for(5ms);
        }
        return true;
    }
    void open() {
        {
            const std::lock_guard<std::mutex> lock(st->mu);
            st->open = true;
        }
        st->cv.notify_all();
    }
    ~StrandGate() { open(); }
    StrandGate(const StrandGate&) = delete;
    StrandGate& operator=(const StrandGate&) = delete;
};

template <class Pred>
bool eventually(Pred p, std::chrono::milliseconds limit) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!p()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

long long ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
}

// One request on a fresh connection, every byte until the server closes (Connection: close).
std::string raw_exchange(std::uint16_t port, const std::string& request) {
    asio::io_context io;
    asio::ip::tcp::socket sock(io);
    sock.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
    asio::write(sock, asio::buffer(request));
    std::string out;
    std::array<char, 4096> buf{};
    for (;;) {
        std::error_code ec;
        const std::size_t n = sock.read_some(asio::buffer(buf), ec);
        out.append(buf.data(), n);
        if (ec) break;
    }
    return out;
}

std::string header_of(const std::string& head, const std::string& lower_name) {
    std::string low = head;
    for (auto& c : low) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    const auto at = low.find("\r\n" + lower_name + ":");
    if (at == std::string::npos) return {};
    const auto start = at + 3 + lower_name.size();
    const auto end = head.find("\r\n", start);
    std::string v = head.substr(start, end - start);
    while (!v.empty() && v.front() == ' ') v.erase(0, 1);
    return v;
}

// A masked client frame (the parser rejects unmasked ones).
std::string client_frame(std::uint8_t op, const std::string& payload) {
    std::string f;
    f.push_back(static_cast<char>(0x80U | op));
    if (payload.size() < 126) {
        f.push_back(static_cast<char>(0x80U | payload.size()));
    } else {
        f.push_back(static_cast<char>(0x80U | 126U));
        f.push_back(static_cast<char>((payload.size() >> 8) & 0xFFU));
        f.push_back(static_cast<char>(payload.size() & 0xFFU));
    }
    const char mask[4] = {0x1, 0x2, 0x3, 0x4};
    f.append(mask, 4);
    for (std::size_t i = 0; i < payload.size(); ++i) f.push_back(static_cast<char>(payload[i] ^ mask[i % 4]));
    return f;
}

std::filesystem::path unique_dir(const std::string& utf8_tag) {
    static std::atomic<int> n{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::filesystem::temp_directory_path() /
           storage::path_from_utf8("gt_fix2api_" + utf8_tag + "_" + std::to_string(stamp) + "_" + std::to_string(++n));
}

struct DirGuard {
    std::filesystem::path p;
    ~DirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(p, ec);
    }
};

api::AppServerConfig quiet_config(const std::filesystem::path& data_dir) {
    api::AppServerConfig c;
    c.host = "127.0.0.1";
    c.port = 0;
    c.data_dir = data_dir;
    c.monitor = false;
    c.offline = true;
    c.sidecars = false;
    c.seed_demo = false;
    c.http_workers = 4;
    c.engine_threads = 2;
    c.market_http = std::make_shared<m3test::MockHttp>();
    c.telegram_http = std::make_shared<m3test::MockHttp>();
    c.env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
    return c;
}

void construct(const std::filesystem::path& data_dir) { const api::AppServer s(quiet_config(data_dir)); }

}  // namespace

TEST_SUITE("m4.fix2.api") {
    // ------------------------------------------------------------------------------------------------- P1-18
    TEST_CASE("P1-18 GET /api/health answers lock-free while every account strand is blocked") {
        Rig rig;
        const auto before = rig.call("GET", "/api/health", {}, "");
        REQUIRE(before.status == 200);
        StrandGate gate(*rig.srv);
        REQUIRE(gate.wait_parked(4));  // the 4 engine threads are parked: no strand can run
        auto t0 = std::chrono::steady_clock::now();
        const auto during = rig.call("GET", "/api/health", {}, "");
        const auto took = ms_since(t0);
        CHECK(took < 700);  // was >= 1.5 s per busy account (7 bounded strand reads)
        REQUIRE(during.status == 200);
        CHECK(during.json["monitor_tasks"].size() == 7);
        CHECK(during.json["monitor_tasks"] == before.json["monitor_tasks"]);  // identical predicate output
        CHECK(during.json["monitor_tasks"]["paper"]["monitored"] == true);   // the foreground account
        CHECK(during.json["monitor_tasks"]["paper_tw"]["monitored"] == false);
        CHECK(during.json["monitor_tasks"]["shioaji_live"]["monitored"] == false);  // idle, broker not connected
        // a kill latched but not yet persisted (its marker) keeps a non-foreground account monitored - lock-free
        REQUIRE(storage::write_kill_marker(rig.data.path(), BrokerType::ShioajiLive, "2026-12-07T00:00:00+00:00"));
        t0 = std::chrono::steady_clock::now();
        const auto latched = rig.call("GET", "/api/health", {}, "");
        CHECK(ms_since(t0) < 700);
        CHECK(latched.json["monitor_tasks"]["shioaji_live"]["monitored"] == true);
        storage::clear_kill_marker(rig.data.path(), BrokerType::ShioajiLive);
        gate.open();
        const auto after = rig.call("GET", "/api/health", {}, "");
        CHECK(after.json["monitor_tasks"] == before.json["monitor_tasks"]);
    }

    TEST_CASE("P1-18 HttpServer reserved lane: a priority request is served while the regular pool + queue are full") {
        std::mutex mu;
        std::condition_variable cv;
        bool release = false;
        std::atomic<int> latched{0};
        api::ServerHandlers h;
        h.http = [&](const api::HttpRequest& req) {
            if (req.path == "/slow") {
                std::unique_lock<std::mutex> lock(mu);
                cv.wait_for(lock, 60s, [&] { return release; });
                return api::HttpResponse::detail(200, "slow");
            }
            if (req.path == "/api/kill-switch") latched.fetch_add(1);
            return api::HttpResponse::detail(200, "ok");
        };
        h.priority = [](std::string_view m, std::string_view p) { return api::is_emergency_kill_route(m, p); };
        api::ServerConfig cfg;
        cfg.port = 0;
        cfg.worker_threads = 2;
        cfg.max_pending_jobs = 2;
        cfg.priority_threads = 1;
        cfg.max_priority_jobs = 4;
        api::HttpServer srv(cfg, h);
        srv.start();
        const auto port = srv.port();
        std::vector<std::future<int>> slow;
        for (int i = 0; i < 2; ++i) {
            slow.push_back(std::async(std::launch::async, [port] { return m2test::request(port, "GET", "/slow").status; }));
        }
        REQUIRE(eventually([&] { return srv.stats().pending_jobs == 2; }, 5000ms));
        CHECK(m2test::request(port, "GET", "/other").status == 503);  // the regular lane is saturated
        const auto t0 = std::chrono::steady_clock::now();
        const auto kill = m2test::request(port, "POST", "/api/kill-switch", {}, "{}");
        CHECK(ms_since(t0) < 1000);
        CHECK(kill.status == 200);
        CHECK(latched.load() == 1);
        CHECK(srv.stats().priority_dispatched == 1);
        // only the exact kill routes take the lane
        CHECK(m2test::request(port, "GET", "/api/kill-switch").status == 503);
        {
            const std::lock_guard<std::mutex> lock(mu);
            release = true;
        }
        cv.notify_all();
        for (auto& f : slow) CHECK(f.get() == 200);
        srv.stop();
    }

    TEST_CASE("P1-18 POST /api/kill-switch latches + marks while all 16 workers are saturated; PIN still enforced") {
        Rig rig;
        auto set = rig.call("PUT", "/api/settings", Json{{"access_pin", "pin-12345678"}}.dump());
        REQUIRE(set.status == 200);
        const std::string tok = set.json["session_token"].get<std::string>();
        StrandGate gate(*rig.srv);
        REQUIRE(gate.wait_parked(4));
        // saturate the 16 regular workers with reads that wait on the blocked strands
        std::vector<std::future<int>> readers;
        for (int i = 0; i < 20; ++i) {
            readers.push_back(std::async(std::launch::async, [&rig, tok] {
                try {
                    return rig.call("GET", "/api/accounts", {}, "paper", {{"X-Session-Token", tok}}).status;
                } catch (const std::exception&) {
                    return -1;
                }
            }));
        }
        REQUIRE(eventually([&] { return rig.srv->http().stats().pending_jobs >= 16; }, 10'000ms));
        // no bypass of the guard: an unauthenticated kill is refused at once (on the reserved lane)
        auto t0 = std::chrono::steady_clock::now();
        const auto anon = rig.post("/api/kill-switch", Json{{"enabled", true}}, "shioaji_live");
        CHECK(ms_since(t0) < 1500);
        CHECK(anon.status == 401);
        CHECK_FALSE(storage::kill_marker_present(rig.data.path(), BrokerType::ShioajiLive));
        // the authenticated kill: latched + marker on disk immediately, although its strand sweep must wait
        t0 = std::chrono::steady_clock::now();
        auto kill = std::async(std::launch::async, [&rig, tok] {
            return rig.post("/api/kill-switch", Json{{"enabled", true}}, "shioaji_live", {{"X-Session-Token", tok}});
        });
        CHECK(eventually([&] { return storage::kill_marker_present(rig.data.path(), BrokerType::ShioajiLive); }, 2000ms));
        CHECK(ms_since(t0) < 2000);
        CHECK(rig.srv->http().stats().priority_dispatched >= 2);
        CHECK(rig.srv->http().stats().pending_jobs >= 16);  // the regular lane was saturated the whole time
        gate.open();
        const auto res = kill.get();
        CHECK(res.status == 200);
        CHECK(res.json["kill_switch"] == true);
        CHECK(res.json["kill_switch_persisted"] == true);
        CHECK_FALSE(storage::kill_marker_present(rig.data.path(), BrokerType::ShioajiLive));  // cleared once persisted
        for (auto& r : readers) (void)r.get();
        const auto off = rig.post("/api/kill-switch", Json{{"enabled", false}}, "shioaji_live", {{"X-Session-Token", tok}});
        CHECK(off.status == 200);
    }

    TEST_CASE("P1-18 POST /api/accounts/kill-all marks every target before the strand sweep") {
        Rig rig;
        StrandGate gate(*rig.srv);
        REQUIRE(gate.wait_parked(4));
        auto kill = std::async(std::launch::async, [&rig] { return rig.post("/api/accounts/kill-all", Json{{"include_paper", false}}, ""); });
        for (const auto a : {BrokerType::ShioajiLive, BrokerType::ShioajiTwLive, BrokerType::ShioajiSim, BrokerType::ShioajiTwSim, BrokerType::Ibkr}) {
            CHECK(eventually([&] { return storage::kill_marker_present(rig.data.path(), a); }, 2000ms));
        }
        CHECK_FALSE(storage::kill_marker_present(rig.data.path(), BrokerType::Paper));
        gate.open();
        const auto res = kill.get();
        CHECK(res.status == 200);
        CHECK(res.json["failed_persist_accounts"].empty());
        CHECK_FALSE(storage::kill_marker_present(rig.data.path(), BrokerType::ShioajiLive));
    }

    // ------------------------------------------------------------------------------------------------- P1-20
    TEST_CASE("P1-20 InstanceLock: exclusive per dir, independent dirs, release / move / CJK path") {
        DirGuard d1{unique_dir("a")};
        DirGuard d2{unique_dir("b")};
        DirGuard cjk{unique_dir("資料夾_鎖")};
        auto l1 = storage::InstanceLock::acquire(d1.p);
        CHECK(l1.held());
        CHECK(std::filesystem::exists(d1.p / storage::InstanceLock::kFileName));
        CHECK_THROWS_AS((void)storage::InstanceLock::acquire(d1.p), storage::InstanceLockBusy);
        auto l2 = storage::InstanceLock::acquire(d2.p);  // another directory is independent
        CHECK(l2.held());
        storage::InstanceLock moved = std::move(l1);
        CHECK_FALSE(l1.held());  // NOLINT(bugprone-use-after-move): the moved-from state is part of the contract
        CHECK(moved.held());
        CHECK_THROWS_AS((void)storage::InstanceLock::acquire(d1.p), storage::InstanceLockBusy);
        moved.release();
        CHECK_FALSE(moved.held());
        auto again = storage::InstanceLock::acquire(d1.p);
        CHECK(again.held());
        {
            auto c = storage::InstanceLock::acquire(cjk.p);  // creates the CJK directory too
            CHECK(c.held());
            CHECK(std::filesystem::exists(cjk.p / storage::InstanceLock::kFileName));
            CHECK_THROWS_AS((void)storage::InstanceLock::acquire(cjk.p), storage::InstanceLockBusy);
        }
        auto c2 = storage::InstanceLock::acquire(cjk.p);  // the scope end released it
        CHECK(c2.held());
    }

    TEST_CASE("P1-20 AppServer: a second engine on a locked data dir is refused before any ledger is opened") {
        DirGuard d{unique_dir("srv")};
        {
            auto holder = storage::InstanceLock::acquire(d.p);
            CHECK_THROWS_AS(construct(d.p), storage::InstanceLockBusy);
            std::size_t files = 0;
            for (const auto& e : std::filesystem::directory_iterator(d.p)) {
                ++files;
                CHECK(e.path().filename() == std::filesystem::path(storage::InstanceLock::kFileName));
            }
            CHECK(files == 1);  // no config DB, no ledger, no secrets were created
        }
        auto a = std::make_unique<api::AppServer>(quiet_config(d.p));
        a->start();
        CHECK_THROWS_AS(construct(d.p), storage::InstanceLockBusy);
        a->stop();  // releases the directory (the stopped object may still be alive)
        api::AppServer b(quiet_config(d.p));
        b.start();
        CHECK(b.port() != 0);
        b.stop();
        a.reset();
    }

    TEST_CASE("P1-20 AppServer: a port conflict throws from the constructor before any ledger / recovery / monitor") {
        Rig rig;
        DirGuard d{unique_dir("port")};
        auto cfg = quiet_config(d.p);
        cfg.port = rig.port;  // already bound by the rig
        cfg.monitor = true;
        // M5-Fix P1-F: the port is bound right after the instance lock, before the DataStore opens any SQLite file
        CHECK_THROWS(api::AppServer{cfg});
        std::size_t files = 0;
        for (const auto& e : std::filesystem::directory_iterator(d.p)) {
            ++files;
            CHECK(e.path().filename() == std::filesystem::path(storage::InstanceLock::kFileName));
        }
        CHECK(files == 1);  // no config DB, no ledger, no K-bar cache
        CHECK(rig.call("GET", "/api/health", {}, "").status == 200);  // the first server is untouched
    }

    // ------------------------------------------------------------------------------------------------- P2-27
    TEST_CASE("P2-27 ws::FrameParser buffer stays bounded across many frames split over reads") {
        std::string stream;
        const std::string payload(100, 'x');
        constexpr int kFrames = 20'000;
        for (int i = 0; i < kFrames; ++i) stream += client_frame(0x1, payload);
        api::ws::FrameParser p;
        std::size_t max_stored = 0;
        int got = 0;
        for (std::size_t off = 0; off < stream.size(); off += 37) {  // every read ends mid-frame
            p.feed(std::string_view(stream).substr(off, 37));
            while (auto m = p.next()) {
                CHECK(m->payload.size() == payload.size());
                ++got;
            }
            max_stored = std::max(max_stored, p.stored());
        }
        CHECK(got == kFrames);
        CHECK_FALSE(p.error().has_value());
        CHECK(max_stored < 1024);  // was the whole 2.1 MB stream
        // a large frame trickled 1 byte at a time still parses, and the buffer stays within ~2 frames
        api::ws::FrameParser q;
        const std::string big = client_frame(0x1, std::string(40'000, 'y'));
        std::size_t q_max = 0;
        int q_got = 0;
        for (int round = 0; round < 3; ++round) {
            for (const char c : big) {
                q.feed(std::string_view(&c, 1));
                while (q.next()) ++q_got;
                q_max = std::max(q_max, q.stored());
            }
        }
        CHECK(q_got == 3);
        CHECK(q_max <= 2 * big.size());
    }

    // ------------------------------------------------------------------------------------------------- P2-28
    TEST_CASE("P2-28 HEAD carries the GET content-length but no body") {
        Rig rig;
        const auto get = rig.call("GET", "/assets/app.js", {}, "");
        REQUIRE(get.status == 200);
        REQUIRE(!get.raw.body.empty());
        const std::string resp = raw_exchange(rig.port, "HEAD /assets/app.js HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        const auto end = resp.find("\r\n\r\n");
        REQUIRE(end != std::string::npos);
        CHECK(resp.rfind("HTTP/1.1 200", 0) == 0);
        CHECK(header_of(resp.substr(0, end), "content-length") == std::to_string(get.raw.body.size()));
        CHECK(resp.size() == end + 4);  // not one body byte
        // an API answer to HEAD (405 here) follows the same rule
        const std::string api_resp = raw_exchange(rig.port, "HEAD /api/health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        const auto api_end = api_resp.find("\r\n\r\n");
        REQUIRE(api_end != std::string::npos);
        CHECK(api_resp.size() == api_end + 4);
        CHECK(std::stoul(header_of(api_resp.substr(0, api_end), "content-length")) > 0);
        // keep-alive: a HEAD pipelined before a GET on the same connection stays framed correctly
        const std::string both = raw_exchange(rig.port, "HEAD /assets/app.js HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
                                                        "GET /assets/app.js HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        const auto first_end = both.find("\r\n\r\n");
        REQUIRE(first_end != std::string::npos);
        CHECK(both.compare(first_end + 4, 12, "HTTP/1.1 200") == 0);  // the next status line follows immediately
        CHECK(both.size() > first_end + 4);
        CHECK(both.substr(both.size() - get.raw.body.size()) == get.raw.body);
    }

    // ------------------------------------------------------------------------------------------------- P2-30
    TEST_CASE("P2-30 ledger CSV neutralizes formula-looking text cells, numbers stay numbers") {
        storage::CashflowEntry hostile;
        hostile.created_at = "2026-12-07T01:00:00+00:00";
        hostile.bot_name = "=cmd|' /C calc'!A0";
        hostile.symbol = "+x";
        hostile.tier_label = "@x";
        hostile.cycle_count = 2;
        hostile.realized_profit_usd = core::Money::from_raw(-12050 * (core::Money::kScale / 100));
        hostile.fee_usd = core::Money::from_raw(150 * (core::Money::kScale / 100));
        storage::CashflowEntry dash = hostile;
        dash.bot_name = "-x";
        dash.symbol = "\tTAB";
        dash.tier_label = "\rCR";
        storage::CashflowEntry plain = hostile;
        plain.bot_name = "Grid A";
        plain.symbol = "SMH";
        plain.tier_label = "T1";
        const std::string csv = api::dto::ledger_csv({hostile, dash, plain}, BrokerType::Paper);
        CHECK(csv.find("'=cmd|' /C calc'!A0") != std::string::npos);
        CHECK(csv.find(",'+x,") != std::string::npos);
        CHECK(csv.find(",'@x,") != std::string::npos);
        CHECK(csv.find(",'-x,") != std::string::npos);
        CHECK(csv.find(",'\tTAB,") != std::string::npos);
        CHECK(csv.find(",\"'\rCR\",") != std::string::npos);  // CR still forces RFC 4180 quoting
        CHECK(csv.find(",=cmd") == std::string::npos);
        CHECK(csv.find(",-120.5,") != std::string::npos);  // a negative amount is a number, never prefixed
        CHECK(csv.find("'-120.5") == std::string::npos);
        CHECK(csv.find("2026-12-07T01:00:00+00:00,Grid A,SMH,2,T1,") != std::string::npos);  // ordinary rows unchanged
    }
}
