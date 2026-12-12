// M4-Fix-1 red-team audit wave 1 regressions, group B (broker / ops):
//   P1-1 brokers connect at startup + the monitor probes / reconnects them + push events trigger an order sync +
//        reload / manual reconnect really re-logs in;  P1-2 a stale session_down of an older login never takes the
//        fresh login down, lost streams are re-subscribed (subscription epoch);  P1-3 changed credentials build a new
//        adapter;  P1-4 `--eval-mode event` refused;  P1-5 JSON-lines log sink + notifier stats in /api/health;
//   P1-6 critical alerts (broker health, CA, reconcile texts, corrupt rows, bot eval errors, ...) reach Telegram.
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"
#include "m3_env.hpp"

#include "api/server_args.hpp"
#include "broker/broker_factory.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "core/log.hpp"
#include "engine/account_manager.hpp"
#include "engine/bot_evaluate.hpp"
#include "engine/broker_health.hpp"
#include "engine/monitor.hpp"
#include "engine/subscriptions.hpp"
#include "notify/format.hpp"
#include "notify/telegram_notifier.hpp"
#include "storage/sqlite.hpp"

#include <asio/thread_pool.hpp>

#include <sstream>
#include <thread>

using namespace m4b;
using core::BrokerType;

namespace {

// A scriptable non-paper broker (MockBroker is final): connection health, reconnect, re-login and sync-trigger seams.
class OpsBroker final : public broker::IBroker {
public:
    explicit OpsBroker(BrokerType t) : type_(t) {}
    [[nodiscard]] BrokerType broker_type() const noexcept override { return type_; }
    broker::BrokerConnectionStatus connect() override {
        ++connects;
        relogin_at_connect.push_back(relogin_pending.exchange(false));
        healthy = connect_ok.load();
        return get_status();
    }
    void disconnect() override { ++disconnects; }
    broker::BrokerConnectionStatus get_status() override {
        broker::BrokerConnectionStatus s;
        s.broker_type = type_;
        s.connected = healthy.load();
        s.degraded = !healthy.load();
        s.account_id = "OPS-1";
        s.message = healthy ? "ok" : "session lost";
        s.market = core::market_of(type_);
        s.ca_expiry_warning = ca_warning;
        s.ca_expired = ca_expired;
        s.ca_expire_at = "2026-12-01";
        s.ca_days_left = -6;
        return s;
    }
    bool is_healthy() override { return healthy.load(); }
    bool check_session_health() override {
        ++probes;
        if (!probe_ok) healthy = false;
        return healthy.load();
    }
    bool ensure_connected() override {
        ++ensures;
        healthy = reconnect_ok.load();
        return healthy.load();
    }
    void request_relogin() override { relogin_pending = true; }
    [[nodiscard]] std::uint64_t subscription_epoch() const override { return epoch.load(); }
    feeds::Quote get_quote(const std::string& symbol) override {
        feeds::Quote q;
        q.symbol = symbol;
        return q;
    }
    feeds::KbarsResult get_kbars_with_source(const std::string&, int, bool, bool, const std::string&) override { return {}; }
    broker::BrokerOrderResult place_order(const broker::BrokerOrderRequest&) override { return {}; }
    std::map<std::string, broker::BrokerTradeStatus> sync_open_orders(const std::vector<std::string>&, bool) override {
        ++syncs;
        return {};
    }
    std::int64_t sync_subscriptions(const std::vector<std::string>& s, const std::vector<std::string>&,
                                    const std::vector<std::string>&) override {
        ++sub_calls;
        return static_cast<std::int64_t>(s.size());
    }
    void set_sync_trigger(std::function<void()> t) override {
        const std::lock_guard<std::mutex> lock(mu);
        trigger = std::move(t);
    }
    std::function<void()> get_trigger() {
        const std::lock_guard<std::mutex> lock(mu);
        return trigger;
    }

    BrokerType type_;
    std::atomic<bool> healthy{true}, probe_ok{true}, reconnect_ok{true}, connect_ok{true}, relogin_pending{false};
    bool ca_warning{false}, ca_expired{false};
    std::atomic<int> connects{0}, disconnects{0}, probes{0}, ensures{0}, syncs{0}, sub_calls{0};
    std::atomic<std::uint64_t> epoch{0};
    std::vector<bool> relogin_at_connect;
    std::mutex mu;
    std::function<void()> trigger;
};

// m4a::Env on a Shioaji sim account with an OpsBroker and saved API keys.
struct OpsEnv {
    m4a::Env e{BrokerType::ShioajiSim, ny("2026-12-07", 11), false};
    std::shared_ptr<OpsBroker> ops = std::make_shared<OpsBroker>(BrokerType::ShioajiSim);
    explicit OpsEnv(bool keys = true) {
        e.mock = nullptr;
        e.broker = ops;
        if (keys) {
            e.settings.shioaji_api_key = "KEY";
            e.settings.shioaji_secret_key = "SECRET";
        }
        rebuild();
    }
    // m4a::Env::rebuild with a settings provider that can fail on demand (an isolated evaluate_bot failure)
    std::atomic<bool> settings_throw{false};
    void rebuild() {
        engine::EngineDeps d;
        d.account = e.settings.broker_type;
        d.ledger = e.ledger.get();
        d.broker = e.broker;
        d.clock = &e.clock;
        d.calendar = &e.cal;
        d.calendar_rw = &e.cal;
        d.settings = [this] {
            if (settings_throw) throw std::runtime_error("settings read failed (injected)");
            return e.settings;
        };
        d.marker_dir = e.dir.path();
        d.on_event = [this](const engine::EngineEvent& ev) { e.events.push_back(ev); };
        d.on_notify = [this](const std::vector<engine::EngineEvent>& v) { e.notified.insert(e.notified.end(), v.begin(), v.end()); };
        e.gw.reset();
        e.ctx = std::make_unique<engine::EngineContext>(std::move(d));
        e.ctx->set_recovery_complete(true);
        e.gw = std::make_unique<engine::OrderGateway>(*e.ctx);
    }
    [[nodiscard]] std::ptrdiff_t count_notified(const std::string& type) const {
        return std::count_if(e.notified.begin(), e.notified.end(), [&](const auto& ev) { return ev.type == type; });
    }
};

// AccountManager over a real DataStore with ONE Shioaji sim account served by OpsBrokers.
struct ManagerRig {
    m4a::TempDir dir;
    core::ManualClock clock{ny("2026-12-07", 11), 1'000'000};
    market::TwseCalendarRegistry cal;
    std::unique_ptr<storage::DataStore> store;
    std::vector<std::shared_ptr<OpsBroker>> made;
    std::atomic<std::size_t> serve{0};
    asio::thread_pool pool{2};
    std::unique_ptr<engine::AccountManager> mgr;
    explicit ManagerRig(bool keys) {
        storage::DataStoreOptions o;
        o.data_dir = dir.path();
        o.mode = storage::OpenMode::ReadWrite;
        store = std::make_unique<storage::DataStore>(o);
        if (keys) store->secrets().save_all({{"shioaji_api_key", "K"}, {"shioaji_secret_key", "S"}}, "shioaji_sim");
        for (int i = 0; i < 2; ++i) made.push_back(std::make_shared<OpsBroker>(BrokerType::ShioajiSim));
        engine::AccountManagerDeps d;
        d.store = store.get();
        d.brokers = [this](BrokerType) { return std::shared_ptr<broker::IBroker>(made.at(std::min<std::size_t>(serve.load(), 1))); };
        d.executor = pool.get_executor();
        d.clock = &clock;
        d.calendar = &cal;
        d.marker_dir = dir.path();
        d.accounts = {BrokerType::ShioajiSim};
        mgr = std::make_unique<engine::AccountManager>(std::move(d));
        mgr->start();
    }
    ~ManagerRig() {
        mgr.reset();
        pool.join();
    }
};

// Real ShioajiTW / US brokers on the fake sidecar (sim tier), sharing ONE session.
struct SidecarEnv {
    m3test::MockHttp http;
    core::SystemClock clock;
    market::TwseCalendarRegistry cal;
    market::QuoteBoard board;
    broker::SessionPool pool;
    feeds::MarketDataProvider md_tw{feeds::MdpOptions{core::Market::TW, 60'000, true, false}, http, clock, cal};
    feeds::MarketDataProvider md_us{feeds::MdpOptions{core::Market::US, 60'000, true, false}, http, clock, cal};
    std::shared_ptr<broker::SidecarSupervisor> sup;
    broker::ShioajiCredentials creds{"FAKE-KEY-FIXB", "FAKE-SECRET", "", "", "", true};
    SidecarEnv() : sup(std::make_shared<broker::SidecarSupervisor>(m3test::sim_supervisor(300), clock)) {
        const auto hello = sup->start();
        REQUIRE_MESSAGE(hello.has_value(), (hello ? std::string() : hello.error()));
    }
    broker::ShioajiDeps tw_deps() { return broker::ShioajiDeps{sup, md_tw, board, clock, cal, pool}; }
    broker::ShioajiDeps us_deps() { return broker::ShioajiDeps{sup, md_us, board, clock, cal, pool}; }
    broker::FeedJson state() { return sup->call("fake.state", broker::FeedJson::object()).value(); }
    void inject(broker::FeedJson f) { REQUIRE(sup->call("fake.inject", std::move(f)).has_value()); }
};

broker::FeedJson session_down(const std::string& sid, std::optional<std::int64_t> login) {
    broker::FeedJson f = broker::FeedJson::object();
    f["fault"] = "session_down";
    f["session_id"] = sid;
    if (login) f["login_id"] = *login;
    return f;
}

std::vector<std::string> args(std::initializer_list<const char*> a) {
    std::vector<std::string> v{"gridtrader_cpp"};
    for (const char* s : a) v.emplace_back(s);
    return v;
}

const storage::EnvLookup kNoEnv = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };

// Telegram Bot API stand-in: records every sendMessage body, answers 200 ok.
class RecordingHttp final : public feeds::IHttpClient {
public:
    feeds::HttpResult perform(const feeds::HttpRequestSpec& r) override {
        const std::lock_guard<std::mutex> lock(mu_);
        bodies_.push_back(r.body);
        feeds::HttpResult res;
        res.outcome = feeds::HttpOutcome::Ok;
        res.status = 200;
        res.body = R"({"ok":true,"result":{}})";
        return res;
    }
    std::vector<std::string> texts() const {
        const std::lock_guard<std::mutex> lock(mu_);
        std::vector<std::string> out;
        for (const auto& b : bodies_) out.push_back(nlohmann::json::parse(b).value("text", std::string()));
        return out;
    }

private:
    mutable std::mutex mu_;
    std::vector<std::string> bodies_;
};

}  // namespace

TEST_SUITE("m4.fix1.broker.p1_1") {
    TEST_CASE("P1-1: the monitor probes a healthy broker and ensure_connected()s an unhealthy one (stage broker_health)") {
        OpsEnv o;
        engine::MonitorOptions mo;
        mo.subscriptions = false;
        auto rep = engine::run_account_cycle(*o.e.ctx, *o.e.gw, mo);
        CHECK(std::find(rep.stages.begin(), rep.stages.end(), "broker_health") != rep.stages.end());
        CHECK(o.ops->probes == 1);   // healthy: check_session_health() (old code: never called)
        CHECK(o.ops->ensures == 0);
        o.ops->healthy = false;      // the session died
        const std::int64_t prev_recon = o.e.ctx->mono_ms();
        o.e.ctx->runtime().last_reconcile_mono = prev_recon;
        o.e.clock.advance_ms(1'000);  // well below the periodic reconcile interval
        auto rep2 = engine::run_account_cycle(*o.e.ctx, *o.e.gw, mo);
        CHECK(o.ops->ensures == 1);  // auto-reconnect (old code: a dead broker stayed dead until restart)
        CHECK(o.ops->healthy.load());
        // reconnected -> broker_health cleared last_reconcile_mono so reconcile ran immediately in this same cycle
        CHECK(std::find(rep2.stages.begin(), rep2.stages.end(), "reconcile") != rep2.stages.end());
        CHECK(o.e.ctx->runtime().last_reconcile_mono == o.e.ctx->mono_ms());
        o.ops->probe_ok = false;     // healthy-looking but the probe finds it dead -> reconnect in the same pass
        (void)engine::monitor_broker_health(*o.e.ctx);
        CHECK(o.ops->ensures == 2);
        CHECK_FALSE(o.e.ctx->runtime().last_reconcile_mono.has_value());

        // Offline broker (reconnect_ok = false): periodic due-reconcile cycle skips sync_open_orders silently
        // without spamming sync_open_orders_failed / monitor_stage_failed errors every poll cycle.
        o.ops->healthy = false;
        o.ops->reconnect_ok = false;
        o.e.ctx->runtime().last_reconcile_mono.reset();
        const int syncs_before = o.ops->syncs.load();
        const auto rep_down = engine::run_account_cycle(*o.e.ctx, *o.e.gw, mo);
        CHECK(rep_down.errors.empty());
        CHECK(o.ops->syncs.load() == syncs_before);
    }

    TEST_CASE("P1-1: no keys and never connected -> nothing to probe; paper is never probed") {
        OpsEnv o(false);
        o.ops->healthy = false;
        CHECK_FALSE(engine::monitor_broker_health(*o.e.ctx).probed);
        CHECK(o.ops->ensures == 0);
        m4a::Env paper(BrokerType::Paper, ny("2026-12-07", 11), true);
        CHECK_FALSE(engine::monitor_broker_health(*paper.ctx).probed);
    }

    TEST_CASE("P1-1: startup connect logs in only accounts with saved keys, without blocking the caller") {
        ManagerRig with_keys(true);
        CHECK(with_keys.mgr->connect_configured_brokers() == 1);
        REQUIRE(m3test::wait_for([&] { return with_keys.made[0]->connects.load() == 1; }));
        ManagerRig no_keys(false);
        (void)no_keys.mgr->connect_configured_brokers();
        no_keys.mgr->actor(BrokerType::ShioajiSim).post_sync([](engine::EngineContext&, engine::OrderGateway&) {});  // drain
        CHECK(no_keys.made[0]->connects == 0);
    }

    TEST_CASE("P1-1: a push order event triggers an immediate order sync of THAT account (set_sync_trigger wired)") {
        ManagerRig r(true);
        auto trigger = r.made[0]->get_trigger();
        REQUIRE(trigger);  // old code: never wired, the push path only marked trades dirty
        r.mgr->actor(BrokerType::ShioajiSim).post_sync([](engine::EngineContext& ctx, engine::OrderGateway&) {
            storage::OrderRecord o;
            o.id = "ord-fixb0001";
            o.broker_order_id = "B-1";
            o.symbol = "AAPL";
            o.quantity = Shares::of(1);
            o.limit_price = px("100");
            o.notional_usd = money("100");
            o.status = core::OrderStatus::Submitted;
            o.created_at = ctx.now_iso();
            ctx.db().save_order(o);
        });
        const int before = r.made[0]->syncs.load();
        trigger();  // what ShioajiBrokerBase::schedule_async_sync runs on evt.order / evt.trades
        CHECK(m3test::wait_for([&] { return r.made[0]->syncs.load() > before; }));
    }

    TEST_CASE("P1-1: reload_broker / manual reconnect asks for a real re-login and re-wires the sync trigger") {
        ManagerRig r(true);
        (void)r.mgr->reload_broker(BrokerType::ShioajiSim, true);  // same adapter (credentials unchanged)
        REQUIRE(r.made[0]->relogin_at_connect.size() == 1);
        CHECK(r.made[0]->relogin_at_connect[0]);  // old code: connect() reused the (possibly dead) shared login
        r.serve = 1;                               // credentials changed: the provider hands out a new adapter
        (void)r.mgr->reload_broker(BrokerType::ShioajiSim, true);
        CHECK(r.made[1]->connects == 1);
        CHECK(r.made[0]->disconnects >= 1);
        CHECK(r.made[1]->get_trigger());           // the new adapter's pushes reach the account strand
        CHECK_FALSE(r.made[0]->get_trigger());     // the replaced one is unhooked
        CHECK(r.mgr->broker_of(BrokerType::ShioajiSim).get() == r.made[1].get());
    }
}

TEST_SUITE("m4.fix1.broker.p1_2") {
    TEST_CASE("P1-2: a late session_down of the OLDER login never marks the fresh shared login disconnected") {
        SidecarEnv e;
        broker::ShioajiTWBroker tw(e.tw_deps(), e.creds);
        broker::ShioajiUSBroker us(e.us_deps(), e.creds);
        REQUIRE(tw.connect().connected);
        REQUIRE(us.connect().connected);
        const std::string sid = tw.session_id();
        const std::int64_t old_login = tw.login_id();
        const std::uint64_t us_epoch = us.subscription_epoch();
        tw.request_relogin();
        REQUIRE(tw.connect().connected);  // forced re-login of the SHARED session (CAS on the old login)
        REQUIRE(tw.login_id() > old_login);
        REQUIRE(m3test::wait_for([&] { return us.subscription_epoch() > us_epoch; }));  // the peer's streams died
        e.inject(session_down(sid, old_login));  // the logout of the replaced login fires late
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        CHECK(tw.is_healthy());  // old code: degraded + disconnected the fresh login
        CHECK(us.is_healthy());
        e.inject(session_down(sid, tw.login_id()));  // control: the CURRENT login going down still counts
        CHECK(m3test::wait_for([&] { return !tw.is_healthy() && !us.is_healthy(); }));
    }

    TEST_CASE("P1-2: an unstamped session_down (pre-M4 sidecar) still degrades (backward compatible)") {
        SidecarEnv e;
        broker::ShioajiTWBroker tw(e.tw_deps(), e.creds);
        REQUIRE(tw.connect().connected);
        e.inject(session_down(tw.session_id(), 0));
        CHECK(m3test::wait_for([&] { return !tw.is_healthy(); }));
    }

    TEST_CASE("P1-2: the engine re-subscribes the SAME symbol set when the broker lost its streams (epoch moved)") {
        OpsEnv o;
        const auto plan = engine::plan_subscriptions(*o.e.ctx, {"AAPL", "MSFT"});
        CHECK(engine::apply_subscriptions(*o.e.ctx, plan) == 2);
        CHECK(o.ops->sub_calls == 1);
        const auto same = engine::plan_subscriptions(*o.e.ctx, {"AAPL", "MSFT"});
        CHECK_FALSE(same.changed());
        CHECK_FALSE(engine::subscription_apply_needed(*o.e.ctx, same));
        (void)engine::apply_subscriptions(*o.e.ctx, same);
        CHECK(o.ops->sub_calls == 1);  // diffed: nothing to do
        o.ops->epoch += 1;             // the peer broker re-logged in the shared session
        CHECK(engine::subscription_apply_needed(*o.e.ctx, same));
        (void)engine::apply_subscriptions(*o.e.ctx, same);
        CHECK(o.ops->sub_calls == 2);  // old code: never re-applied while the desired set was unchanged
        CHECK(o.e.ctx->runtime().applied_subscription_epoch == 1);
    }
}

TEST_SUITE("m4.fix1.broker.p1_3") {
    TEST_CASE("P1-3: changed credentials build a NEW adapter; identical ones reuse it; the old one stays valid") {
        m3test::MockHttp http;
        core::SystemClock clock;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        broker::BrokerFactoryConfig cfg;
        cfg.python = m3test::python();
        cfg.sidecar_script = m3test::real_script();
        cfg.sim_script_override = m3test::fake_script();
        cfg.watchdog = false;
        broker::BrokerFactory f(cfg, clock, cal, http, board);
        const broker::ShioajiCredentials a{"KEY-P13", "SECRET", "", "", "", true};
        auto first = f.shared_broker(BrokerType::ShioajiTwSim, a);
        REQUIRE_MESSAGE(first.has_value(), (first ? std::string() : first.error()));
        CHECK(f.shared_broker(BrokerType::ShioajiTwSim, a).value() == *first);
        auto changed = a;
        changed.secret_key = "SECRET-2";
        const auto second = f.shared_broker(BrokerType::ShioajiTwSim, changed).value();
        CHECK(second != *first);  // old code: the cached adapter with the OLD secret came back until restart
        CHECK((*first)->broker_type() == BrokerType::ShioajiTwSim);  // still alive for whoever holds it
        CHECK(f.shared_broker(BrokerType::ShioajiTwSim).value() == second);  // no credentials: keep the current one
        const auto fp = broker::BrokerFactory::credentials_fingerprint(a);
        for (int field = 0; field < 5; ++field) {
            auto c = a;
            std::string* fields[] = {&c.api_key, &c.secret_key, &c.ca_path, &c.ca_password, &c.person_id};
            *fields[field] += "x";
            CHECK(broker::BrokerFactory::credentials_fingerprint(c) != fp);
        }
        CHECK(fp.find("SECRET") == std::string::npos);
    }

    TEST_CASE("P1-3: the production provider follows the saved secrets of the account") {
        m4a::TempDir dir;
        storage::DataStoreOptions o;
        o.data_dir = dir.path();
        o.mode = storage::OpenMode::ReadWrite;
        storage::DataStore store(o);
        store.secrets().save_all({{"shioaji_api_key", "K"}, {"shioaji_secret_key", "S1"}}, "shioaji_tw_sim");
        m3test::MockHttp http;
        core::SystemClock clock;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        broker::BrokerFactoryConfig cfg;
        cfg.python = m3test::python();
        cfg.sidecar_script = m3test::real_script();
        cfg.sim_script_override = m3test::fake_script();
        cfg.watchdog = false;
        broker::BrokerFactory f(cfg, clock, cal, http, board);
        const auto provide = engine::factory_broker_provider(f, store);
        const auto b1 = provide(BrokerType::ShioajiTwSim);
        CHECK(provide(BrokerType::ShioajiTwSim) == b1);
        store.secrets().save_all({{"shioaji_api_key", "K"}, {"shioaji_secret_key", "S2"}}, "shioaji_tw_sim");
        CHECK(provide(BrokerType::ShioajiTwSim) != b1);
    }
}

TEST_SUITE("m4.fix1.broker.p1_4") {
    TEST_CASE("P1-4 / M5: --eval-mode event and poll10s are accepted; any other value exits 2 with a clear message") {
        // M5 wired the quote-push loop: event is now a real mode (EvalMode::Event), no longer refused
        const auto ev = api::parse_server_args(args({"--eval-mode", "event", "--port", "0", "--offline"}), kNoEnv);
        REQUIRE(std::holds_alternative<api::ServerArgs>(ev));
        CHECK(std::get<api::ServerArgs>(ev).eval_mode == core::EvalMode::Event);
        CHECK(std::get<api::ServerArgs>(ev).monitor);
        const auto bad = api::parse_server_args(args({"--eval-mode", "fast"}), kNoEnv);
        REQUIRE(std::holds_alternative<api::ServerArgsError>(bad));
        const auto& err = std::get<api::ServerArgsError>(bad);
        CHECK(err.exit_code == 2);
        CHECK(err.message.find("--eval-mode must be poll10s or event") != std::string::npos);
        for (const char* v : {"EVENT", "poll_10s", "", "events"}) {
            const auto r = api::parse_server_args(args({"--eval-mode", v}), kNoEnv);
            REQUIRE(std::holds_alternative<api::ServerArgsError>(r));
            CHECK(std::get<api::ServerArgsError>(r).exit_code == 2);
        }
        const auto ok = api::parse_server_args(args({"--eval-mode", "poll10s", "--port", "0", "--offline", "--no-monitor"}), kNoEnv);
        REQUIRE(std::holds_alternative<api::ServerArgs>(ok));
        const auto& a = std::get<api::ServerArgs>(ok);
        CHECK(a.eval_mode == core::EvalMode::Poll10s);
        CHECK(a.port == 0);
        CHECK(a.offline);
        CHECK_FALSE(a.monitor);
        CHECK(std::holds_alternative<api::ServerArgsError>(api::parse_server_args(args({"--eval-mode", "fast"}), kNoEnv)));
        CHECK(std::holds_alternative<api::ServerArgsError>(api::parse_server_args(args({"--eval-mode"}), kNoEnv)));
        CHECK(std::holds_alternative<api::ServerArgsError>(api::parse_server_args(args({"--bogus"}), kNoEnv)));
        CHECK(std::get<api::ServerArgs>(api::parse_server_args(args({"--help"}), kNoEnv)).help);
        CHECK(std::string(api::server_usage_text()).find("[--eval-mode poll10s|event]") != std::string::npos);
        CHECK(std::get<api::ServerArgs>(api::parse_server_args(args({}), kNoEnv)).eval_mode == core::EvalMode::Poll10s);
    }

    TEST_CASE("P1-4: environment fallbacks, flags win") {
        const storage::EnvLookup env = [](std::string_view k) -> std::optional<std::string> {
            if (k == "GRIDTRADER_PORT") return std::string("9001");
            if (k == "GRIDTRADER_DATA_DIR") return std::string(" /tmp/gt ");
            return std::nullopt;
        };
        const auto a = std::get<api::ServerArgs>(api::parse_server_args(args({}), env));
        CHECK(a.port == 9001);
        CHECK(a.data_dir == "/tmp/gt");
        CHECK(std::get<api::ServerArgs>(api::parse_server_args(args({"--port", "8123"}), env)).port == 8123);
    }
}

TEST_SUITE("m4.fix1.broker.p1_5") {
    TEST_CASE("P1-5: every log line is one valid JSON object (escaping, invalid UTF-8, secrets redacted)") {
        const std::string line = core::format_log_line(
            1, core::LogLevel::Warn, "ev\"t\n",
            {{"msg", std::string("a\"b\\c\nd\te\x01 永豐")}, {"raw", std::string("bad\xff\xfe utf8")}, {"api_key", "K-123"}, {"n", 7}, {"ok", true}});
        CHECK(line.find('\n') == std::string::npos);
        const auto j = nlohmann::json::parse(line);  // old code: the raw 0xFF byte made the line invalid JSON
        CHECK(j["event"] == "ev\"t\n");
        CHECK(j["msg"] == "a\"b\\c\nd\te\x01 永豐");
        CHECK(j["api_key"] == "***");
        CHECK(j["n"] == 7);
        CHECK(j["level"] == "warn");
        CHECK(j["raw"].get<std::string>().rfind("bad", 0) == 0);
    }

    TEST_CASE("P1-5: the stream sink is thread-safe - concurrent writers never interleave inside a line") {
        std::ostringstream out;
        const auto logger = std::make_shared<const core::Logger>(std::make_shared<core::StreamLogSink>(out), core::LogLevel::Info);
        std::vector<std::thread> ts;
        for (int t = 0; t < 8; ++t) {
            ts.emplace_back([&logger, t] {
                for (int i = 0; i < 200; ++i) {
                    logger->log(i, core::LogLevel::Info, "tick", {{"thread", t}, {"pad", std::string(300, static_cast<char>('a' + t))}});
                }
            });
        }
        for (auto& th : ts) th.join();
        logger->log(0, core::LogLevel::Debug, "below_min_level");
        std::istringstream in(out.str());
        std::string l;
        int n = 0;
        bool all_json = true;
        while (std::getline(in, l)) {
            ++n;
            try {
                const auto j = nlohmann::json::parse(l);
                all_json = all_json && j["pad"].get<std::string>().size() == 300;
            } catch (const std::exception&) {
                all_json = false;
            }
        }
        CHECK(n == 1600);
        CHECK(all_json);
    }

    TEST_CASE("P1-5: GET /api/health exposes the Telegram notifier health / queue / sent / dropped / error counters") {
        m4capi::Rig rig;
        const auto r = rig.call("GET", "/api/health", "", "");
        REQUIRE(r.status == 200);
        REQUIRE(r.json.contains("notifier"));
        const auto& n = r.json["notifier"];
        for (const char* k : {"alive", "queue", "enqueued", "sent", "dropped", "failed", "errors", "deduped", "last_error"}) {
            CHECK_MESSAGE(n.contains(k), k);
        }
        CHECK(n["alive"] == true);
        CHECK(r.json["telegram_worker_alive"] == true);  // the Python field is unchanged
    }
}

TEST_SUITE("m4.fix1.broker.p1_6") {
    TEST_CASE("P1-6: broker_unhealthy_alert once on the transition (10 min repeat), broker_recovered_alert once") {
        OpsEnv o;
        o.ops->healthy = false;
        o.ops->reconnect_ok = false;
        (void)engine::monitor_broker_health(*o.e.ctx);
        (void)engine::monitor_broker_health(*o.e.ctx);
        CHECK(o.count_notified("broker_unhealthy_alert") == 1);
        o.e.clock.advance_ms(601'000);
        (void)engine::monitor_broker_health(*o.e.ctx);
        CHECK(o.count_notified("broker_unhealthy_alert") == 2);
        o.ops->reconnect_ok = true;
        (void)engine::monitor_broker_health(*o.e.ctx);
        (void)engine::monitor_broker_health(*o.e.ctx);
        CHECK(o.count_notified("broker_recovered_alert") == 1);
        CHECK(o.e.saw("broker_recovered_alert"));  // WebSocket too
    }

    TEST_CASE("P1-6: ca_expired_alert is pushed (once per 6 h window)") {
        OpsEnv o;
        o.ops->ca_warning = true;
        o.ops->ca_expired = true;
        (void)engine::monitor_broker_health(*o.e.ctx);
        (void)engine::monitor_broker_health(*o.e.ctx);
        CHECK(o.count_notified("ca_expired_alert") == 1);
        const auto& ev = o.e.notified.back();
        CHECK(ev.payload.value("reason", std::string()).find("2026-12-01") != std::string::npos);
    }

    TEST_CASE("P1-6: reconcile mismatch (de-duplicated), recovered and cash auto-sync texts reach Telegram") {
        OpsEnv o;
        engine::Json recon = {{"status", "mismatch"}, {"message", "⚠️ 券商 API 對帳異常：庫存不符 1 檔"},
                              {"mismatches", engine::Json::array({{{"symbol", "AAPL"}, {"local_shares", 1}, {"broker_shares", 2}, {"diff_shares", 1}}})},
                              {"cash", {{"status", "matched"}, {"supported", true}, {"diff_usd", 0}}}};
        CHECK(engine::route_reconcile_alerts(*o.e.ctx, recon).size() == 1);
        CHECK(engine::route_reconcile_alerts(*o.e.ctx, recon).empty());  // same signature: no repeat
        REQUIRE(o.count_notified("reconcile_mismatch_alert") == 1);
        const auto html = notify::format_event_telegram_html(o.e.notified.back(), BrokerType::ShioajiSim, "");
        REQUIRE(html);
        CHECK(*html == notify::format_reconcile_mismatch_html(BrokerType::ShioajiSim, "", recon));
        CHECK(html->find("[⚠️ 券商 API 定期對帳異常]") != std::string::npos);
        engine::Json ok = {{"status", "matched"}, {"message", "ok"},
                           {"cash", {{"status", "synced"}, {"supported", true}, {"auto_synced", true}, {"message", "已自動對齊券商美元餘額 $10.00"}}}};
        (void)engine::route_reconcile_alerts(*o.e.ctx, ok);
        CHECK(o.count_notified("reconcile_recovered_alert") == 1);
        REQUIRE(o.count_notified("cash_reconciled") == 1);
        const auto cash_html = notify::format_event_telegram_html(o.e.notified.back(), BrokerType::ShioajiSim, "");
        REQUIRE(cash_html);
        CHECK(*cash_html == notify::format_cash_auto_synced_html(BrokerType::ShioajiSim, "", "已自動對齊券商美元餘額 $10.00"));
        (void)engine::route_reconcile_alerts(*o.e.ctx, ok);
        CHECK(o.count_notified("reconcile_recovered_alert") == 1);  // once
        m4a::Env paper(BrokerType::Paper, ny("2026-12-07", 11), true);
        CHECK(engine::route_reconcile_alerts(*paper.ctx, recon).empty());  // main.py reconciles non-paper only
    }

    TEST_CASE("P1-6: critical kinds are routed to Telegram by emit(); non-critical ones are not; never twice") {
        OpsEnv o;
        engine::Json p = {{"bot_id", "bot-x"}, {"symbol", "PCHIPS/NVDA"}, {"reason", "R"}};
        o.e.ctx->emit(engine::make_event("trailing_stop_unfilled_alert", p));
        o.e.ctx->emit(engine::make_event("compensation_expired", {{"item", {{"symbol", "AAPL"}}}}));
        o.e.ctx->emit(engine::make_event("bot_created", p));
        o.e.ctx->emit_and_notify(engine::make_event("broker_unhealthy_alert", {{"message", "m"}}));
        CHECK(o.count_notified("trailing_stop_unfilled_alert") == 1);  // old code: WebSocket only
        CHECK(o.count_notified("compensation_expired") == 1);
        CHECK(o.count_notified("bot_created") == 0);
        CHECK(o.count_notified("broker_unhealthy_alert") == 1);
        CHECK(o.e.saw("bot_created"));
        for (const char* k : {"account_mismatch", "order_submitted", "subscriptions_synced"}) CHECK_FALSE(engine::is_telegram_critical_kind(k));
    }

    TEST_CASE("P1-6: corrupt ledger rows are pushed once each") {
        OpsEnv o;
        (void)holding_bot(o.e, "AAPL", 1, "100", "110");
        {  // corrupt the stored JSON of the bot row behind the ledger's back
            auto raw = storage::SqliteDb::open(o.e.dir.path() / "grid_trader_test.db");
            raw.exec("UPDATE bots SET data = '{broken'");
        }
        REQUIRE(o.e.ctx->db().list_bots_safe().corrupt.size() == 1);
        CHECK(engine::report_corrupt_rows(*o.e.ctx).size() == 1);
        CHECK(engine::report_corrupt_rows(*o.e.ctx).empty());
        CHECK(o.count_notified("corrupt_bot_row_detected") == 1);  // old code: never reported in C++
    }

    TEST_CASE("P1-6: an isolated evaluate_bot failure alerts from the 2nd consecutive failure; recovery is pushed") {
        OpsEnv o;
        (void)holding_bot(o.e, "AAPL", 1, "100", "110");
        o.settings_throw = true;
        (void)engine::evaluate_bots(*o.e.ctx, *o.e.gw);
        CHECK(o.count_notified("bot_eval_error") == 0);  // a single failure is retried silently
        (void)engine::evaluate_bots(*o.e.ctx, *o.e.gw);
        CHECK(o.count_notified("bot_eval_error") == 1);  // old code: only a log line
        (void)engine::evaluate_bots(*o.e.ctx, *o.e.gw);
        CHECK(o.count_notified("bot_eval_error") == 1);  // 10-minute repeat window
        const auto& ev = o.e.notified.back();
        CHECK(ev.payload.value("reason", std::string()).find("連續 2 次評估異常") != std::string::npos);
        o.settings_throw = false;
        (void)engine::evaluate_bots(*o.e.ctx, *o.e.gw);
        CHECK(o.count_notified("bot_eval_recovered") == 1);
        (void)engine::evaluate_bots(*o.e.ctx, *o.e.gw);
        CHECK(o.count_notified("bot_eval_recovered") == 1);
    }

    TEST_CASE("P1-6: end to end - a critical engine event becomes a Telegram sendMessage") {
        auto http = std::make_shared<RecordingHttp>();
        notify::TelegramNotifier n(http, [] { return notify::TelegramCredentials{"123:TOKEN", "42"}; });
        OpsEnv o;
        o.e.ctx->emit(engine::make_event("ca_expired_alert", {{"event", "ca_expired_alert"}, {"reason", "CA 已過期"}}));
        REQUIRE(o.count_notified("ca_expired_alert") == 1);
        CHECK(n.enqueue_events(o.e.notified, BrokerType::ShioajiLive, "") == 1);
        REQUIRE(n.wait_idle(std::chrono::milliseconds(10'000)));
        const auto texts = http->texts();
        REQUIRE(texts.size() == 1);
        CHECK(texts[0].find("永豐 CA 憑證已過期") != std::string::npos);
        CHECK(n.stats().sent == 1);
        n.stop();
    }
}
