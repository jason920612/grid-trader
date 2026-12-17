// M3 red-team fix regressions against the REAL fake_sidecar.py child process (sim tier):
//   P1-1 supervisor lifetime (shared_ptr; never replaced mid-restart), P1-2 oversized replies / lines never drop the
//   connection, P1-3 forced re-login of a SHARED dead session exactly once, P1-4 crash-loop guards (stability window,
//   hourly cap, restart hook through the broker back-off), P1-7 US tick session / stale, P1-8 OrderType::Atc on the
//   Shioaji brokers, P1-9 the async order-sync worker is joined before the broker dies, P1-10 US quota savers.
#include "doctest_include.hpp"

#include "broker/broker_factory.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "core/civil_time.hpp"
#include "m3_env.hpp"
#include "m3_mock_http.hpp"

#include <atomic>

using namespace gt;
using namespace gt::broker;

namespace {

core::Px px(const char* s) { return core::parse_px(s).value(); }

// Fixed non-maintenance Taipei wall clock (10:00 CST) with live monotonic time so watchdog restart tests never
// stall on the real 06:00-08:00 CST SinoPac maintenance window regardless of when CI runs.
class FixedWallClock final : public core::IClock {
public:
    explicit FixedWallClock(std::int64_t utc_ms =
                                core::from_taipei({core::parse_iso_date("2026-12-08").value(), {10, 0, 0, 0}})) noexcept
        : utc_ms_(utc_ms) {}
    [[nodiscard]] std::int64_t now_utc_ms() const override { return utc_ms_; }
    [[nodiscard]] std::int64_t now_mono_ms() const override { return sys_.now_mono_ms(); }

private:
    std::int64_t utc_ms_;
    core::SystemClock sys_;
};

FeedJson obj(std::initializer_list<std::pair<const char*, FeedJson>> kv) {
    FeedJson j = FeedJson::object();
    for (const auto& [k, v] : kv) j[k] = v;
    return j;
}

BrokerOrderRequest order(const char* sym, core::Action a, std::int64_t qty, const char* limit, core::OrderType ot,
                         TifType tif) {
    BrokerOrderRequest r;
    r.symbol = core::Symbol(sym);
    r.action = a;
    r.quantity = core::Shares::of(qty);
    r.order_type = ot;
    r.tif = tif;
    if (limit != nullptr) r.limit_price = core::OrderPx::snap(px(limit), px("0.01"), core::Round::HalfEven).value();
    return r;
}

struct Env {
    m3test::MockHttp http;
    core::SystemClock clock;
    market::TwseCalendarRegistry cal;
    market::QuoteBoard board;
    SessionPool pool;
    feeds::MarketDataProvider md_tw{feeds::MdpOptions{core::Market::TW, 60'000, true, false}, http, clock, cal};
    feeds::MarketDataProvider md_us{feeds::MdpOptions{core::Market::US, 60'000, true, false}, http, clock, cal};
    std::shared_ptr<SidecarSupervisor> sup;
    ShioajiCredentials creds{"FAKE-KEY", "FAKE-SECRET", "", "", "", true};
    explicit Env(SupervisorOptions o = m3test::sim_supervisor(300)) : sup(std::make_shared<SidecarSupervisor>(o, clock)) {
        const auto hello = sup->start();
        REQUIRE_MESSAGE(hello.has_value(), (hello ? std::string() : hello.error()));
    }
    ShioajiDeps tw_deps() { return ShioajiDeps{sup, md_tw, board, clock, cal, pool}; }
    ShioajiDeps us_deps() { return ShioajiDeps{sup, md_us, board, clock, cal, pool}; }
    FeedJson state() { return sup->call("fake.state", FeedJson::object()).value(); }
    void configure(FeedJson cfg) { REQUIRE(sup->call("fake.configure", std::move(cfg)).has_value()); }
    void inject(FeedJson f) { REQUIRE(sup->call("fake.inject", std::move(f)).has_value()); }
};

}  // namespace

TEST_SUITE("m3.fixes.lifetime") {
    TEST_CASE("P1-1: a broker keeps its supervisor alive (shared_ptr), no matter who else drops it") {
        core::SystemClock clock;
        auto sup = std::make_shared<SidecarSupervisor>(m3test::sim_supervisor(), clock);
        REQUIRE(sup->start().has_value());
        m3test::MockHttp http;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        SessionPool pool;
        feeds::MarketDataProvider md{feeds::MdpOptions{core::Market::TW, 60'000, true, false}, http, clock, cal};
        const std::weak_ptr<SidecarSupervisor> weak = sup;
        auto tw = std::make_unique<ShioajiTWBroker>(ShioajiDeps{sup, md, board, clock, cal, pool},
                                                    ShioajiCredentials{"K", "S", "", "", "", true});
        sup.reset();  // the creator lets go: the broker's reference keeps it alive
        REQUIRE_FALSE(weak.expired());
        CHECK(tw->connect().connected);
        CHECK(tw->get_status().shioaji_installed);
        tw.reset();
        CHECK(weak.expired());  // the last owner (the broker) released it: stopped and freed, no leak
    }

    TEST_CASE("P1-1: the factory never replaces a supervisor that is mid-restart (ready() == false)") {
        m3test::MockHttp http;
        FixedWallClock clock;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        BrokerFactoryConfig cfg;
        cfg.python = m3test::python();
        cfg.sidecar_script = m3test::real_script();
        cfg.sim_script_override = m3test::fake_script();
        cfg.watchdog = true;
        cfg.ping_interval_ms = 200;
        BrokerFactory f(cfg, clock, cal, http, board);
        const ShioajiCredentials sim{"KEY-P11", "SECRET", "", "", "", true};
        const auto tw = f.broker(core::BrokerType::ShioajiTwSim, sim);
        REQUIRE(tw.has_value());
        auto* tw_broker = static_cast<ShioajiTWBroker*>(*tw);
        REQUIRE(tw_broker->connect().connected);
        const auto before = f.supervisor(SidecarTier::Sim);
        REQUIRE(before != nullptr);
        before->kill_process_for_test();
        REQUIRE(m3test::wait_for([&] { return !before->ready(); }, 10'000));  // the watchdog tore it down
        const auto us = f.broker(core::BrokerType::ShioajiSim, sim);  // asked for WHILE the sidecar restarts
        REQUIRE_MESSAGE(us.has_value(), (us ? std::string() : us.error()));
        CHECK(f.supervisor(SidecarTier::Sim) == before);  // the very same supervisor: nothing was freed / replaced
        REQUIRE(m3test::wait_for([&] { return before->ready() && tw_broker->resync_count() >= 1; }, 30'000));
        CHECK(before->restarts() == 1);
        CHECK(tw_broker->get_status().connected);
        CHECK((*us)->connect().connected);
    }
}

TEST_SUITE("m3.fixes.rpc") {
    TEST_CASE("P1-2: replies above the cap become errors; an over-long raw line is skipped; the link survives") {
        SidecarProcess proc(m3test::sim_config());
        const auto ep = proc.start();
        REQUIRE_MESSAGE(ep.has_value(), (ep ? std::string() : ep.error()));
        SidecarRpc rpc;
        const auto hello = rpc.connect(*ep, "test_m3_fixes");
        REQUIRE_MESSAGE(hello.has_value(), (hello ? std::string() : hello.error()));
        CHECK((*hello)["max_line_bytes"] == 16 * 1024 * 1024);
        CHECK(rpc.max_line_bytes() == std::size_t{16} << 20U);
        // a 17 MiB result: the sidecar answers INTERNAL_ERROR instead of writing an unframeable line
        const auto big = rpc.call("fake.inject", obj({{"fault", "big_reply"}, {"bytes", 17 * 1024 * 1024}}), 120'000);
        REQUIRE_FALSE(big.has_value());
        CHECK(big.error().code == -32603);
        CHECK(big.error().message.find("max_line_bytes") != std::string::npos);
        CHECK(rpc.connected());
        // a raw 20 MiB line (bypassing every sidecar guard): discarded up to its newline, the connection stays up
        const auto raw = rpc.call("fake.inject", obj({{"fault", "oversize_line"}, {"bytes", 20 * 1024 * 1024}}), 120'000);
        REQUIRE_MESSAGE(raw.has_value(), (raw ? std::string() : raw.error().message));
        CHECK(rpc.stats().oversize_lines == 1U);
        CHECK(rpc.call("sys.ping", FeedJson::object()).has_value());
        CHECK(proc.running());
        // a request above the cap is refused locally: provably never sent
        const auto huge = rpc.call("fake.configure", obj({{"reject_msg", std::string(std::size_t{17} << 20U, 'r')}}));
        REQUIRE_FALSE(huge.has_value());
        CHECK(huge.error().code == -32600);
        CHECK_FALSE(huge.error().outcome_unknown());
        CHECK(rpc.call("sys.ping", FeedJson::object()).has_value());
        rpc.close();
        proc.stop();
    }
}

TEST_SUITE("m3.fixes.session") {
    TEST_CASE("P1-3: a dead SHARED session (TW + US) is re-logged in exactly once (force + expect_login_id)") {
        Env e;
        ShioajiTWBroker tw(e.tw_deps(), e.creds);
        ShioajiUSBroker us(e.us_deps(), e.creds);
        REQUIRE(tw.connect().connected);
        REQUIRE(us.connect().connected);
        const std::string sid = tw.session_id();
        REQUIRE(e.pool.refcount(sid) == 2);
        CHECK(e.state()["logins"][sid] == 1);
        CHECK(tw.login_id() == us.login_id());
        e.inject(obj({{"fault", "session_down"}, {"session_id", sid}}));
        REQUIRE(m3test::wait_for([&] { return !tw.is_healthy() && !us.is_healthy(); }));
        REQUIRE(tw.ensure_connected());  // the old code re-opened with "reused" and stayed on the dead login
        CHECK(e.state()["logins"][sid] == 2);
        REQUIRE(us.ensure_connected());  // CAS: the fresh login is reused, no second re-login
        CHECK(e.state()["logins"][sid] == 2);
        CHECK(e.pool.refcount(sid) == 2);
        CHECK(tw.login_id() == us.login_id());
        CHECK(tw.login_id() > 1);
    }

    TEST_CASE("P1-4: a crash-looping sidecar never turns into a login storm (restart hook uses the back-off)") {
        Env e;
        ShioajiTWBroker tw(e.tw_deps(), e.creds);
        REQUIRE(tw.connect().connected);
        e.sup->kill_process_for_test();
        REQUIRE(m3test::wait_for([&] { return tw.resync_count() == 1 && tw.get_status().connected; }, 30'000));
        e.sup->kill_process_for_test();  // crashes again right away
        REQUIRE(m3test::wait_for([&] { return e.sup->restarts() == 2 && e.sup->ready(); }, 30'000));
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
        CHECK(tw.resync_count() == 1);                    // no second immediate re-login
        CHECK_FALSE(tw.get_status().connected);
        CHECK(e.state()["sessions"].empty());              // the fresh sidecar never saw a session.open
        CHECK_FALSE(tw.ensure_connected());                // and ensure_connected honours the same back-off
        CHECK(e.state()["sessions"].empty());
        CHECK(e.sup->restart_attempt() == 2);             // the supervisor's own step did not reset either
    }

    TEST_CASE("P1-4: supervisor stability window resets the back-off step; the hourly cap holds restarts back") {
        FixedWallClock clock;
        SupervisorOptions o = m3test::sim_supervisor(150);
        o.backoff_ms = {100, 300};
        o.stable_reset_ms = 600;
        SidecarSupervisor sup(o, clock);
        REQUIRE(sup.start().has_value());
        sup.kill_process_for_test();
        REQUIRE(m3test::wait_for([&] { return sup.restarts() == 1 && sup.ready(); }, 30'000));
        CHECK(sup.restart_attempt() == 1);
        REQUIRE(m3test::wait_for([&] { return sup.restart_attempt() == 0; }, 10'000));  // stayed healthy >= 600 ms
        sup.stop();
        SupervisorOptions capped = m3test::sim_supervisor(150);
        capped.backoff_ms = {100};
        capped.max_restarts_per_hour = 1;
        capped.maintenance_backoff_ms = 120'000;
        SidecarSupervisor cap(capped, clock);
        REQUIRE(cap.start().has_value());
        cap.kill_process_for_test();
        REQUIRE(m3test::wait_for([&] { return cap.restarts() == 1 && cap.ready(); }, 30'000));
        cap.kill_process_for_test();
        REQUIRE(m3test::wait_for([&] { return cap.restarts_capped(); }, 10'000));
        std::this_thread::sleep_for(std::chrono::milliseconds(1'000));
        CHECK(cap.restarts() == 1);  // the second restart waits the maintenance interval
        CHECK_FALSE(cap.ready());
        const auto t0 = std::chrono::steady_clock::now();
        cap.stop();  // never blocked by the long wait
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10));
    }

    TEST_CASE("P1-9: destroying a broker joins its async order-sync worker (no raw `this` survives it)") {
        Env e;
        auto tw = std::make_unique<ShioajiTWBroker>(e.tw_deps(), e.creds);
        REQUIRE(tw->connect().connected);
        ShioajiTWBroker* raw = tw.get();
        std::atomic<bool> started{false}, finished{false};
        tw->set_sync_trigger([&] {
            started.store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            (void)raw->get_status();  // touches the broker: a UAF if the broker were already gone
            finished.store(true);
        });
        e.inject(obj({{"fault", "sdk_event"}, {"session_id", tw->session_id()}}));  // event 13 -> async sync
        REQUIRE(m3test::wait_for([&] { return started.load(); }));
        tw.reset();
        CHECK(finished.load());  // the destructor waited for the worker
    }
}

TEST_SUITE("m3.fixes.orders_quotes") {
    TEST_CASE("P1-8: OrderType::Atc - TW refuses before the wire, US sends LMT + ATC (never DAY)") {
        Env e;
        ShioajiTWBroker tw(e.tw_deps(), e.creds);
        ShioajiUSBroker us(e.us_deps(), e.creds);
        REQUIRE(tw.connect().connected);
        REQUIRE(us.connect().connected);
        const auto calls = e.state()["place_calls"].get<std::int64_t>();
        const auto t = tw.place_order(order("2330", core::Action::Buy, 1000, "2255", core::OrderType::Atc, TifType::Day));
        CHECK(t.status == OrderOutcome::Rejected);
        CHECK(t.message.find("ATC") != std::string::npos);
        CHECK(e.state()["place_calls"].get<std::int64_t>() == calls);  // never reached the sidecar
        const auto u = us.place_order(order("AAPL", core::Action::Buy, 2, "190", core::OrderType::Atc, TifType::Day));
        REQUIRE_MESSAGE(u.status == OrderOutcome::Submitted, u.message);
        CHECK(u.message.find("(LMT/ATC)") != std::string::npos);
        const auto synced = e.sup->call("order.sync", obj({{"session_id", us.session_id()}, {"account", "us"}}));
        REQUIRE(synced.has_value());
        bool atc_on_wire = false;
        for (const auto& tr : synced->at("trades")) {
            if (tr["order_id"] == u.broker_order_id) {
                atc_on_wire = tr["trade"]["order"]["time_in_force"] == "ATC" && tr["trade"]["order"]["price_type"] == "LMT";
            }
        }
        CHECK(atc_on_wire);
        CHECK(us.place_order(order("AAPL", core::Action::Sell, 1, nullptr, core::OrderType::Mkt, TifType::Atc)).status ==
              OrderOutcome::Rejected);  // ATC + MKT stays refused
    }

    TEST_CASE("P1-7: US ticks honour `session` (extended hours) and `stale` before the cache / QuoteBoard") {
        Env e;
        ShioajiUSBroker us(e.us_deps(), e.creds);
        REQUIRE(us.connect().connected);
        const std::string sid = us.session_id();
        const auto cached_at = [&](const char* price) {
            return m3test::wait_for([&] {
                const auto q = us.get_cached_quote_with_age("AAPL").first;
                return q && q->price == px(price);
            });
        };
        e.inject(obj({{"fault", "push_tick"}, {"session_id", sid}, {"region", "US"}, {"code", "AAPL"}, {"close", "191"},
                      {"session", "PreMarket"}}));
        REQUIRE(cached_at("191"));
        CHECK_FALSE(us.get_cached_quote_with_age("AAPL").first->rth_session_ready);
        CHECK_FALSE(e.board.snapshot(core::Symbol("AAPL"), core::OrderLot::Common).has_value());  // not a board trade
        e.inject(obj({{"fault", "push_tick"}, {"session_id", sid}, {"region", "US"}, {"code", "AAPL"}, {"close", "192"}}));
        REQUIRE(cached_at("192"));
        CHECK(us.get_cached_quote_with_age("AAPL").first->rth_session_ready);
        REQUIRE(e.board.snapshot(core::Symbol("AAPL"), core::OrderLot::Common).has_value());
        CHECK(e.board.snapshot(core::Symbol("AAPL"), core::OrderLot::Common)->last == px("192"));
        e.inject(obj({{"fault", "push_tick"}, {"session_id", sid}, {"region", "US"}, {"code", "AAPL"}, {"close", "193"},
                      {"stale", true}}));
        // Wait for the next tick on the same stream before checking the protected AAPL cache.
        REQUIRE_FALSE(us.get_cached_quote_with_age("MSFT").first.has_value());
        e.inject(obj({{"fault", "push_tick"}, {"session_id", sid}, {"region", "US"}, {"code", "MSFT"}, {"close", "194"},
                      {"stale", true}}));
        REQUIRE(m3test::wait_for([&] {
            const auto q = us.get_cached_quote_with_age("MSFT").first;
            return q && q->price == px("194") && q->is_stale;
        }));
        CHECK_FALSE(e.board.snapshot(core::Symbol("MSFT"), core::OrderLot::Common));
        const auto cached = us.get_cached_quote_with_age("AAPL").first;
        REQUIRE(cached.has_value());
        CHECK(cached->price == px("192"));
        CHECK(cached->rth_session_ready);
        CHECK_FALSE(cached->is_stale);
        const auto board = e.board.snapshot(core::Symbol("AAPL"), core::OrderLot::Common);
        REQUIRE(board.has_value());
        CHECK(board->last == px("192"));
    }

    TEST_CASE("P1-10: US quiet hold on a closed market + ONE batched prefetch (Python quota savers)") {
        Env e;
        // Saturday noon New York: the US market is price-frozen; the snapshot is Friday's confirmed close.
        core::ManualClock mclock(core::from_new_york({core::parse_iso_date("2026-12-05").value(), {12, 0, 0, 0}}), 5'000'000);
        feeds::MarketDataProvider md{feeds::MdpOptions{core::Market::US, 60'000, true, false}, e.http, mclock, e.cal};
        ShioajiUSBroker us(ShioajiDeps{e.sup, md, e.board, mclock, e.cal, e.pool}, e.creds);
        REQUIRE(us.connect().connected);
        const std::int64_t friday_close_ns =
            core::from_new_york({core::parse_iso_date("2026-12-04").value(), {16, 0, 0, 0}}) * 1'000'000;
        e.configure(obj({{"us_snapshot_ts_ns", friday_close_ns}}));
        CHECK(us.get_quote("AAPL").price == px("190.5"));
        CHECK(us.quota_stats().snapshot_requests == 1);
        mclock.advance_ms(600'000);  // 10 min later (the plain TTL would have been 15 s)
        CHECK(us.get_quote("AAPL").price == px("190.5"));
        CHECK(us.quota_stats().snapshot_requests == 1);  // held: zero quota on a closed market
        CHECK(us.quota_stats().quiet_hold_hits >= 1);
        us.prefetch_quotes({"AAPL", "SMH", "TSLA", "ZZZZ", "smh"});  // AAPL is held; SMH, TSLA, ZZZZ in ONE call
        CHECK(us.quota_stats().snapshot_requests == 2);
        CHECK(us.quota_stats().snapshot_symbols_requested == 4);
        CHECK(us.get_quote("SMH").price == px("449.22"));
        CHECK(us.get_quote("TSLA").price == px("414"));
        CHECK(us.quota_stats().snapshot_requests == 2);  // served from the batch
    }

    TEST_CASE("Non-blocking reconnect avoids freezing strand on session.open") {
        Env e;
        ShioajiUSBroker us(e.us_deps(), e.creds);
        REQUIRE(us.connect().connected);
        const std::string sid = us.session_id();
        const std::int64_t login1 = us.login_id();
        e.inject(obj({{"fault", "session_down"}, {"session_id", sid}}));
        REQUIRE(m3test::wait_for([&] { return !us.is_healthy(); }));
        const auto t0 = std::chrono::steady_clock::now();
        CHECK_FALSE(us.ensure_connected_nonblocking());
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(elapsed < 2'000);
        REQUIRE(m3test::wait_for([&] { return us.is_healthy() && us.login_id() > login1; }, 10'000));
    }
}
