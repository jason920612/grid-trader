// M5-Fix group OPS test fixtures (P1-F P2-3 P2-6 P2-9 P2-17: cross-engine instance lock, dispatcher wake-ups, CLI clamp,
// startup / shutdown order).  Everything here is header-only (inline / templates) in namespace m5fix_ops so the group's
// P1 block can be moved verbatim into test_m5_audit_fix.cpp next to the other groups' blocks.
#pragma once

#include "m2_http_client.hpp"
#include "m5_support.hpp"

#include "api/app_server.hpp"
#include "api/server_args.hpp"
#include "broker/sidecar_process.hpp"
#include "storage/instance_lock.hpp"
#include "storage/sqlite.hpp"

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace m5fix_ops {

using namespace m5;

// ------------------------------------------------------------------------------------------------------- P1-F
// A quiet live AppServer configuration on `data_dir`: loopback :0, offline, no monitor / sidecars / seed, mock HTTP.
inline api::AppServerConfig ops_config(const std::filesystem::path& data_dir) {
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

// The file names of `dir`, sorted (empty when it does not exist).
inline std::vector<std::string> dir_files(const std::filesystem::path& dir) {
    std::vector<std::string> out;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        out.push_back(storage::utf8_path(it->path().filename()));
    }
    std::sort(out.begin(), out.end());
    return out;
}

// What the Python backend does to a data dir: ANOTHER process (GT_PYTHON) holding an SQLite connection open on `db`
// (created if missing).  Spawned through broker::SidecarProcess (Job Object / process group: the child never
// outlives the test); the script opens + reads the DB BEFORE it prints the ready line, then parks on stdin until
// stop() closes it.
class DbHolder {
public:
    explicit DbHolder(const std::filesystem::path& db) : proc_(config(script_dir_.path(), db)) {
        auto ep = proc_.start();
        if (ep) {
            pid_ = ep->pid;
        } else {
            error_ = ep.error();
        }
    }
    ~DbHolder() { stop(); }
    DbHolder(const DbHolder&) = delete;
    DbHolder& operator=(const DbHolder&) = delete;
    [[nodiscard]] bool ready() const noexcept { return pid_ > 0; }
    [[nodiscard]] std::int64_t pid() const noexcept { return pid_; }
    [[nodiscard]] const std::string& error() const noexcept { return error_; }
    void stop() { proc_.stop(3000); }

private:
    static broker::SidecarConfig config(const std::filesystem::path& dir, const std::filesystem::path& db) {
        const auto script = dir / "hold_db.py";
        std::ofstream(script) << "import json, os, socket, sqlite3, sys\n"
                                 "sys.stdin.readline()\n"
                                 "args = sys.argv[1:]\n"
                                 "db = sqlite3.connect(args[-1])\n"
                                 "db.execute('select count(*) from sqlite_master').fetchone()\n"
                                 "ready = {'event': 'ready', 'tier': 'sim', 'pid': os.getpid()}\n"
                                 "if '--unix-socket' in args:\n"
                                 "    path = args[args.index('--unix-socket') + 1]\n"
                                 "    s = socket.socket(socket.AF_UNIX)\n"
                                 "    s.bind(path)\n"
                                 "    os.chmod(path, 0o600)\n"
                                 "    ready.update(transport='unix', path=path)\n"
                                 "else:\n"
                                 "    ready.update(transport='tcp', host='127.0.0.1', port=1)\n"
                                 "print(json.dumps(ready), flush=True)\n"
                                 "sys.stdin.read()\n";
        broker::SidecarConfig c;
        c.tier = broker::SidecarTier::Sim;
        c.python = storage::path_from_utf8(GT_PYTHON);
        c.script = script;
        c.extra_args = {storage::utf8_path(db)};
        c.ready_timeout_ms = 30'000;
        return c;
    }
    TempDir script_dir_;
    broker::SidecarProcess proc_;
    std::int64_t pid_{0};
    std::string error_;
};

// A loopback TCP port held by a listening acceptor (no SO_REUSEADDR): binding it again fails.
struct BusyPort {
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor{io};
    BusyPort() {
        const asio::ip::tcp::endpoint ep(asio::ip::make_address("127.0.0.1"), 0);
        acceptor.open(ep.protocol());
        acceptor.bind(ep);
        acceptor.listen();
    }
    [[nodiscard]] std::uint16_t port() const { return acceptor.local_endpoint().port(); }
};

// ------------------------------------------------------------------------------------------------------- P2-9
// A Shioaji-like broker whose login (connect(), posted onto its account strand by connect_configured_brokers at
// startup) hangs until release() - at most 60 s, so a regression can never hang the suite.
class SlowLoginBroker final : public broker::IBroker {
public:
    explicit SlowLoginBroker(core::BrokerType t) : type_(t) {}
    [[nodiscard]] core::BrokerType broker_type() const noexcept override { return type_; }
    broker::BrokerConnectionStatus connect() override {
        std::unique_lock<std::mutex> lock(mu_);
        in_login_ = true;
        cv_.notify_all();
        cv_.wait_for(lock, std::chrono::seconds(60), [this] { return released_; });
        in_login_ = false;
        return status_locked();
    }
    void disconnect() override {}
    broker::BrokerConnectionStatus get_status() override {
        const std::lock_guard<std::mutex> lock(mu_);
        return status_locked();
    }
    feeds::Quote get_quote(const std::string& symbol) override {
        feeds::Quote q;
        q.symbol = symbol;
        return q;
    }
    feeds::KbarsResult get_kbars_with_source(const std::string&, int, bool, bool, const std::string&) override { return {}; }
    broker::BrokerOrderResult place_order(const broker::BrokerOrderRequest&) override {
        broker::BrokerOrderResult r;
        r.status = broker::OrderOutcome::Rejected;
        r.message = "slow login broker";
        return r;
    }
    bool wait_in_login(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, timeout, [this] { return in_login_; });
    }
    [[nodiscard]] bool in_login() {
        const std::lock_guard<std::mutex> lock(mu_);
        return in_login_;
    }
    void release() {
        {
            const std::lock_guard<std::mutex> lock(mu_);
            released_ = true;
        }
        cv_.notify_all();
    }

private:
    broker::BrokerConnectionStatus status_locked() const {
        broker::BrokerConnectionStatus s;
        s.broker_type = type_;
        s.connected = released_;
        s.message = released_ ? "logged in" : "login in progress";
        s.market = core::market_of(type_);
        return s;
    }
    core::BrokerType type_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool in_login_{false};
    bool released_{false};
};

// ------------------------------------------------------------------------------------------------------ P2-17
// A live-account broker that keeps its push callbacks (order callback + sync trigger) so a test can fire them from
// any thread, exactly like ShioajiBrokerBase's sync thread invoking a copied trigger.  `unwired` = the actor reset
// both callbacks; a sync_open_orders call after that is a sync running on an actor that is being torn down.
class PushBroker final : public broker::IBroker {
public:
    explicit PushBroker(core::BrokerType t) : type_(t) {}
    [[nodiscard]] core::BrokerType broker_type() const noexcept override { return type_; }
    broker::BrokerConnectionStatus connect() override { return get_status(); }
    void disconnect() override {}
    broker::BrokerConnectionStatus get_status() override {
        broker::BrokerConnectionStatus s;
        s.broker_type = type_;
        s.connected = true;
        s.message = "push broker";
        s.market = core::market_of(type_);
        return s;
    }
    feeds::Quote get_quote(const std::string& symbol) override {
        feeds::Quote q;
        q.symbol = symbol;
        return q;
    }
    feeds::KbarsResult get_kbars_with_source(const std::string&, int, bool, bool, const std::string&) override { return {}; }
    broker::BrokerOrderResult place_order(const broker::BrokerOrderRequest&) override {
        broker::BrokerOrderResult r;
        r.status = broker::OrderOutcome::Rejected;
        r.message = "push broker";
        return r;
    }
    std::map<std::string, broker::BrokerTradeStatus> sync_open_orders(const std::vector<std::string>&, bool) override {
        std::unique_lock<std::mutex> lock(mu_);
        // armed: give a racing teardown the time to unwire first, so a late sync is caught deterministically
        if (hold_) cv_.wait_for(lock, std::chrono::milliseconds(800), [this] { return unwired_; });
        ++syncs_;
        if (unwired_) ++late_syncs_;
        return {};
    }
    void set_order_callback(std::function<void(const broker::BrokerTradeStatus&)> cb) override {
        const std::lock_guard<std::mutex> lock(mu_);
        order_cb_ = std::move(cb);
    }
    void set_sync_trigger(std::function<void()> trigger) override {
        {
            const std::lock_guard<std::mutex> lock(mu_);
            if (!trigger && !order_cb_) unwired_ = true;  // AccountActor::unwire_broker_callbacks: order cb, then trigger
            trigger_ = std::move(trigger);
        }
        cv_.notify_all();
    }
    std::function<void()> trigger() {
        const std::lock_guard<std::mutex> lock(mu_);
        return trigger_;
    }
    std::function<void(const broker::BrokerTradeStatus&)> order_callback() {
        const std::lock_guard<std::mutex> lock(mu_);
        return order_cb_;
    }
    void hold_syncs_until_unwired() {
        const std::lock_guard<std::mutex> lock(mu_);
        hold_ = true;
    }
    int syncs() {
        const std::lock_guard<std::mutex> lock(mu_);
        return syncs_;
    }
    int late_syncs() {
        const std::lock_guard<std::mutex> lock(mu_);
        return late_syncs_;
    }

private:
    core::BrokerType type_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::function<void(const broker::BrokerTradeStatus&)> order_cb_;
    std::function<void()> trigger_;
    bool hold_{false};
    bool unwired_{false};
    int syncs_{0};
    int late_syncs_{0};
};

// ONE live account (shioaji_live on a PushBroker) under a real AccountManager, with an order that needs a broker sync
// (so every sync trigger reaches PushBroker::sync_open_orders).
struct PushRig {
    TempDir dir;
    core::ManualClock clock{ny("2026-12-07", 11), 1'000'000};
    market::TwseCalendarRegistry cal;
    std::unique_ptr<storage::DataStore> store;
    std::shared_ptr<PushBroker> brk = std::make_shared<PushBroker>(BrokerType::ShioajiLive);
    asio::thread_pool pool{2};
    std::unique_ptr<engine::AccountManager> mgr;

    PushRig() {
        storage::DataStoreOptions o;
        o.data_dir = dir.path();
        o.mode = storage::OpenMode::ReadWrite;
        store = std::make_unique<storage::DataStore>(o);
        engine::AccountManagerDeps d;
        d.store = store.get();
        d.brokers = [b = brk](BrokerType) { return std::shared_ptr<broker::IBroker>(b); };
        d.executor = pool.get_executor();
        d.clock = &clock;
        d.calendar = &cal;
        d.marker_dir = dir.path();
        d.accounts = {BrokerType::ShioajiLive};
        mgr = std::make_unique<engine::AccountManager>(std::move(d));
        mgr->start();
        mgr->actor(BrokerType::ShioajiLive).post_sync([](engine::EngineContext& ctx, engine::OrderGateway&) {
            storage::OrderRecord r;
            r.id = "ord-p2170001";
            r.broker_order_id = "B-217";
            r.symbol = "AAPL";
            r.quantity = Shares::of(1);
            r.limit_price = px("100");
            r.notional_usd = money("100");
            r.status = core::OrderStatus::Submitted;
            r.created_at = ctx.now_iso();
            ctx.db().save_order(r);
        });
    }
    ~PushRig() {
        mgr.reset();
        pool.join();
    }
    PushRig(const PushRig&) = delete;
    PushRig& operator=(const PushRig&) = delete;
};

// Parks an actor's strand on one command until release() (or 30 s).
class StrandPark {
public:
    explicit StrandPark(engine::AccountActor& a) {
        a.post_async([s = st_](engine::EngineContext&, engine::OrderGateway&) {
            std::unique_lock<std::mutex> lock(s->mu);
            s->entered = true;
            s->cv.notify_all();
            s->cv.wait_for(lock, std::chrono::seconds(30), [&s] { return s->open; });
        });
    }
    ~StrandPark() { release(); }
    StrandPark(const StrandPark&) = delete;
    StrandPark& operator=(const StrandPark&) = delete;
    bool wait_parked() {
        std::unique_lock<std::mutex> lock(st_->mu);
        return st_->cv.wait_for(lock, std::chrono::seconds(10), [this] { return st_->entered; });
    }
    void release() {
        {
            const std::lock_guard<std::mutex> lock(st_->mu);
            st_->open = true;
        }
        st_->cv.notify_all();
    }

private:
    struct State {
        std::mutex mu;
        std::condition_variable cv;
        bool entered{false};
        bool open{false};
    };
    std::shared_ptr<State> st_ = std::make_shared<State>();
};

// GET / POST on loopback with the headers the API guard expects (Host, JSON, the account header when given).
inline m2test::Resp local_call(std::uint16_t port, const std::string& method, const std::string& target, const std::string& body,
                               const std::string& account) {
    m2test::Headers h = {{"Content-Type", "application/json"}, {"Host", "127.0.0.1"}};
    if (!account.empty()) h.emplace_back("X-Account-Id", account);
    return m2test::request(port, method, target, h, body);
}

}  // namespace m5fix_ops
