// M5 eval_mode = event (part 2): out-of-order broker fill callbacks interleaved with a tick burst + a kill latch engaged
// mid-burst (zero new orders), the sidecar kill-and-recover drill against the REAL fake_sidecar.py child process
// (watchdog restart, reconnect, re-subscribe through the safety-net cycle, post-recovery tick trades), `--eval-mode
// event` + a real AppServer (HTTP + tick push + passive WAL checkpoint + clean stop), and the ledger WAL policy
// (wal_autocheckpoint = 0, an idle PASSIVE checkpoint never blocks a hot-path write).
#include "m5_support.hpp"

#include "api/app_server.hpp"
#include "api/server_args.hpp"
#include "broker/shioaji_us.hpp"
#include "m2_http_client.hpp"
#include "m3_env.hpp"

#include <atomic>
#include <thread>
#include <variant>

#include <nlohmann/json.hpp>

using namespace m5;

namespace {

std::vector<broker::BrokerOrderRequest> placed_of(MockBroker* m) {
    const std::lock_guard<std::mutex> lock(m->mu);
    return m->placed;
}

broker::BrokerTradeStatus trade(const std::string& id, broker::TradeStatus st, Shares qty, Shares filled) {
    broker::BrokerTradeStatus t;
    t.broker_order_id = id;
    t.symbol = "SMH";
    t.action = core::Action::Buy;
    t.has_action = true;
    t.order_datetime_ms = ny("2026-12-07", 11);
    t.status = st;
    t.order_qty = qty;
    t.filled_qty = filled;
    t.deals_qty = filled;
    if (filled.is_positive()) t.avg_fill_price = px("94.5");  // valid against either burst tick
    return t;
}

const storage::EnvLookup kNoEnv = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };

broker::FeedJson obj(std::initializer_list<std::pair<const char*, broker::FeedJson>> kv) {
    broker::FeedJson j = broker::FeedJson::object();
    for (const auto& [k, v] : kv) j[k] = v;
    return j;
}

}  // namespace

TEST_SUITE("m5.event.live") {
    TEST_CASE("out-of-order fill callbacks during a tick burst stay exact; a kill latch mid-burst blocks 100% of new orders") {
        EventRig rig(ny("2026-12-07", 11), {BrokerType::Paper, BrokerType::ShioajiLive});
        rig.mgr->start();
        MockBroker* mock = rig.mocks[BrokerType::ShioajiLive];
        REQUIRE(push_tick(rig.board, "SMH", "100", rig.now()));
        REQUIRE(push_tick(rig.board, "QQQ", "100", rig.now()));
        rig.set_cash(BrokerType::ShioajiLive, "50000");
        const auto smh = rig.make_bot(BrokerType::ShioajiLive, "SMH", "3000", "120");
        const auto qqq = rig.make_bot(BrokerType::ShioajiLive, "QQQ", "3000", "120");
        const Shares planned = smh.tranches[0].planned_shares;
        REQUIRE(planned.count() >= 2);
        const auto cash = [&rig] {
            return rig.on(BrokerType::ShioajiLive, [](engine::EngineContext& ctx, engine::OrderGateway&) { return ctx.pools().broker_cash_usd; });
        };
        const Money cash0 = cash();
        rig.start_monitor(60'000);
        REQUIRE(rig.wait_first_poll(BrokerType::ShioajiLive));
        // ---- 1. a 3,000+ tick burst below T1 while the broker reports the fill OUT OF ORDER (stale + duplicate pushes)
        const std::int64_t ts = rig.now();
        std::atomic<bool> stop_burst{false};
        std::atomic<int> sent{0};
        std::thread burst([&] {
            while (!stop_burst.load() || sent.load() < 3'000) {
                (void)push_tick(rig.board, "SMH", sent.load() % 2 == 0 ? "94.5" : "94.9", ts);
                sent.fetch_add(1);
            }
        });
        const bool placed_ok = eventually([&] { return !placed_of(mock).empty(); }, 15'000);
        if (!placed_ok) {
            stop_burst = true;
            burst.join();
        }
        REQUIRE(placed_ok);
        const std::string bid = "MOCK-1";  // the mock's id of its first placement
        const Shares half = Shares::of(planned.count() / 2);
        mock->push(trade(bid, broker::TradeStatus::PartiallyFilled, planned, half));
        mock->push(trade(bid, broker::TradeStatus::Filled, planned, planned));
        mock->push(trade(bid, broker::TradeStatus::PartiallyFilled, planned, half));  // stale: older cumulative report
        mock->push(trade(bid, broker::TradeStatus::Filled, planned, planned));         // duplicate final report
        mock->push(trade(bid, broker::TradeStatus::Submitted, planned, Shares{}));     // stale "working" report
        stop_burst = true;
        burst.join();
        rig.flush(BrokerType::ShioajiLive);
        CHECK(placed_of(mock).size() == 1);  // one BUY despite thousands of evaluations + five callbacks
        auto orders = rig.orders(BrokerType::ShioajiLive);
        REQUIRE(orders.size() == 1);
        const auto o = orders.front();
        CHECK(o.status == core::OrderStatus::Filled);
        CHECK(o.filled_quantity == planned);
        const auto fills = rig.on(BrokerType::ShioajiLive, [&o](engine::EngineContext& ctx, engine::OrderGateway&) { return ctx.db().list_order_fills(o.id); });
        REQUIRE(fills.size() == 2);  // cumulative steps half -> planned, each booked exactly once
        Money debit;
        for (const auto& f : fills) debit = debit + f.notional_usd + f.fee_usd;
        CHECK(fills.back().cum_filled_qty == planned);
        CHECK(cash0 - cash() == debit);
        const auto b = *rig.bot(BrokerType::ShioajiLive, smh.id);
        CHECK(b.total_shares == planned);
        CHECK(b.tranches[0].status == core::TrancheStatus::Filled);
        // ---- 2. QQQ burst above T1, kill latch engaged mid-burst, then the burst drops BELOW T1: nothing may be sent
        const auto evaluated_before = rig.events().stats(BrokerType::ShioajiLive).symbols_evaluated;
        std::atomic<bool> killed{false};
        std::thread qburst([&] {
            int after_kill = 0;  // keeps firing BELOW T1 for 2,000 ticks once the latch is engaged
            while (after_kill < 2'000) {
                const bool k = killed.load();
                (void)push_tick(rig.board, "QQQ", k ? "94" : "99", ts);
                if (k) ++after_kill;
            }
        });
        const bool evaluated_ok =
            eventually([&] { return rig.events().stats(BrokerType::ShioajiLive).symbols_evaluated > evaluated_before; }, 15'000);
        rig.actor(BrokerType::ShioajiLive).engage_kill_latch_now();  // mid-burst
        killed = true;
        qburst.join();
        REQUIRE(evaluated_ok);
        rig.flush(BrokerType::ShioajiLive);
        CHECK(rig.actor(BrokerType::ShioajiLive).kill_latched());
        CHECK(placed_of(mock).size() == 1);  // zero new orders after the latch
        const auto st = rig.events().stats(BrokerType::ShioajiLive);
        CHECK(st.ticks_kill_dropped > 0);  // dropped on the feed thread, no strand work wasted
        CHECK(st.evaluation_errors == 0);
        orders = rig.orders(BrokerType::ShioajiLive);
        CHECK(orders.size() == 1);
        CHECK(rig.bot(BrokerType::ShioajiLive, qqq.id)->tranches[0].status == core::TrancheStatus::Waiting);
        // the gateway itself refuses even a direct submission (the latch is the final gate)
        const auto blocked = rig.on(BrokerType::ShioajiLive, [](engine::EngineContext&, engine::OrderGateway& gw) {
            engine::SubmitIntent in;
            in.draft = draft("QQQ", core::Action::Buy, 1, "94");
            in.origin = engine::OrderOrigin::Spot;
            return gw.submit(std::move(in));
        });
        CHECK(blocked.kind == engine::SubmitKind::Blocked);
        CHECK(blocked.block_code == std::optional<engine::BlockCode>(engine::BlockCode::KillSwitch));
        CHECK(placed_of(mock).size() == 1);
    }

    TEST_CASE("sidecar kill-and-recover drill (event mode, fake_sidecar.py): restart, reconnect, re-subscribe, then trade") {
        TempDir dir;
        m3test::MockHttp http;
        ShiftedClock clock(ny("2026-12-07", 11));  // the engine sees Monday 11:00 ET; watchdogs run in real time
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        broker::SessionPool sessions;
        feeds::MarketDataProvider md_us(feeds::MdpOptions{core::Market::US, 60'000, false, false}, http, clock, cal, nullptr, &board);
        auto sup_opts = m3test::sim_supervisor(400);
        sup_opts.process.extra_args = {"--clock-offset-ms", std::to_string(clock.now_utc_ms() - core::SystemClock{}.now_utc_ms())};
        auto sup = std::make_shared<broker::SidecarSupervisor>(sup_opts, clock);
        const auto hello = sup->start();
        REQUIRE_MESSAGE(hello.has_value(), (hello ? std::string() : hello.error()));
        auto us = std::make_shared<broker::ShioajiUSBroker>(broker::ShioajiDeps{sup, md_us, board, clock, cal, sessions},
                                                            broker::ShioajiCredentials{"FAKE-KEY", "FAKE-SECRET", "", "", "", true});
        const auto st = us->connect();
        REQUIRE_MESSAGE(st.connected, st.message);
        storage::DataStoreOptions so;
        so.data_dir = dir.path();
        so.mode = storage::OpenMode::ReadWrite;
        storage::DataStore store(so);
        asio::thread_pool pool(2);
        engine::AccountManagerDeps d;
        d.store = &store;
        d.brokers = [us](BrokerType) -> std::shared_ptr<broker::IBroker> { return us; };
        d.executor = pool.get_executor();
        d.clock = &clock;
        d.calendar = &cal;
        d.marker_dir = dir.path();
        d.quote_board = &board;
        d.accounts = {BrokerType::ShioajiSim};
        auto mgr = std::make_unique<engine::AccountManager>(std::move(d));
        mgr->start();
        auto& actor = mgr->actor(BrokerType::ShioajiSim);
        actor.post_sync([](engine::EngineContext& ctx, engine::OrderGateway&) {
            auto p = ctx.pools();
            p.broker_cash_usd = money("50000");
            ctx.save_pools(p, true);
            ctx.touch();
        });
        const auto bot = actor.post_sync([](engine::EngineContext& ctx, engine::OrderGateway& gw) {
            engine::CreateBotRequest r;
            r.symbol = "SMH";
            r.budget_usd = money("5000");
            r.reference_high = px("500");
            r.buy_drops_pct = {Ratio::from_units(5), Ratio::from_units(10), Ratio::from_units(20)};
            return engine::create_bot(ctx, gw, r).bot;
        });
        const Px t1 = bot.tranches[0].trigger_price;
        REQUIRE(t1.is_positive());
        REQUIRE(t1 < px("440"));  // the fake stream prints 449.20..449.24: never a trigger
        engine::MonitorOptions mo;
        mo.eval_mode = core::EvalMode::Event;
        mo.interval_ms = 300;  // the safety-net cycle re-applies the stream plan after a restart
        mo.subscriptions = true;
        mo.broker_health = true;
        mgr->start_monitor(mo);
        auto* events = mgr->monitor().event_dispatcher();
        REQUIRE(events != nullptr);
        // the sidecar session streaming SMH ("" = none); read from the fake's own state (never the broker's members)
        const auto streaming_session = [&]() -> std::string {
            const auto state = sup->call("fake.state", broker::FeedJson::object());
            if (!state || !state->contains("sessions")) return {};
            for (const auto& [sid, sess] : state->at("sessions").items()) {
                for (const auto& s : sess.at("subscriptions")) {
                    if (s.get<std::string>() == "US|SMH|tick|0") return sid;
                }
            }
            return {};
        };
        const auto subscribed = [&] { return !streaming_session().empty(); };
        // the stream flows through the event path (evaluated, never traded: 449 is far above T1)
        REQUIRE(eventually(subscribed, 30'000));
        REQUIRE(eventually([&] { return events->stats(BrokerType::ShioajiSim).symbols_evaluated >= 3; }, 30'000));
        const auto calls0 = sup->call("fake.state", broker::FeedJson::object())->at("place_calls").get<std::int64_t>();
        // kill the sidecar mid-stream
        sup->kill_process_for_test();
        REQUIRE(eventually([&] { return sup->restarts() >= 1 && sup->ready() && us->resync_count() >= 1; }, 60'000));
        REQUIRE(eventually([&] { return us->get_status().connected; }, 30'000));
        REQUIRE(eventually(subscribed, 30'000));  // the safety-net cycle re-subscribed the new session
        const auto evaluated = events->stats(BrokerType::ShioajiSim).symbols_evaluated;
        REQUIRE(eventually([&] { return events->stats(BrokerType::ShioajiSim).symbols_evaluated > evaluated; }, 30'000));
        CHECK(sup->call("fake.state", broker::FeedJson::object())->at("place_calls").get<std::int64_t>() == calls0);
        // post-recovery: a real tick below T1 trades through the recovered session exactly once
        const std::string below = core::format_scaled_fixed((t1 - px("5")).raw(), Px::kDecimals, 2, core::Round::HalfEven);
        const std::string sid = streaming_session();
        REQUIRE_FALSE(sid.empty());
        const auto t0 = SteadyClock::now();
        REQUIRE(eventually([&] {
            (void)sup->call("fake.inject", obj({{"fault", "push_tick"}, {"session_id", sid}, {"region", "US"}, {"code", "SMH"}, {"close", below}}));
            const auto s = sup->call("fake.state", broker::FeedJson::object());
            return s && s->at("place_calls").get<std::int64_t>() > calls0;
        }, 30'000));
        MESSAGE("post-recovery tick -> BUY at the fake sidecar: " << micros_since(t0) / 1000 << " ms (incl. RPC round trips)");
        actor.post_sync([](engine::EngineContext&, engine::OrderGateway&) {});
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        CHECK(sup->call("fake.state", broker::FeedJson::object())->at("place_calls").get<std::int64_t>() == calls0 + 1);
        const auto orders = actor.post_sync([](engine::EngineContext& ctx, engine::OrderGateway&) { return ctx.db().list_orders(50); });
        REQUIRE(orders.size() == 1);
        CHECK(orders.front().action == core::Action::Buy);
        CHECK(orders.front().bot_id == std::optional<std::string>(bot.id));
        CHECK(events->stats(BrokerType::ShioajiSim).evaluation_errors == 0);
        mgr->shutdown();
        CHECK_FALSE(events->running());
        CHECK(board.listener_count() == 0);
        mgr.reset();
        pool.join();
        us->disconnect();
        sup->stop();
    }

    TEST_CASE("--eval-mode event end to end: CLI, AppServer in EvalMode::Event, HTTP + tick push, passive WAL checkpoint, clean stop") {
        const auto parsed = api::parse_server_args({"gridtrader_cpp", "--eval-mode", "event", "--port", "0", "--offline", "--no-sidecars",
                                                    "--no-seed", "--poll-interval-ms", "60000"},
                                                   kNoEnv);
        REQUIRE(std::holds_alternative<api::ServerArgs>(parsed));
        const auto& args = std::get<api::ServerArgs>(parsed);
        CHECK(args.eval_mode == core::EvalMode::Event);
        CHECK(std::holds_alternative<api::ServerArgsError>(api::parse_server_args({"gridtrader_cpp", "--eval-mode", "fast"}, kNoEnv)));
        TempDir data;
        core::ManualClock clock(ny("2026-12-07", 11), 1'000'000);
        api::AppServerConfig c;
        c.host = "127.0.0.1";
        c.port = static_cast<std::uint16_t>(args.port);
        c.data_dir = data.path();
        c.eval_mode = args.eval_mode;
        c.poll_interval_ms = args.poll_ms;
        c.monitor = args.monitor;
        c.offline = args.offline;
        c.sidecars = args.sidecars;
        c.seed_demo = args.seed;
        c.http_workers = 8;
        c.market_http = std::make_shared<m3test::MockHttp>();
        c.telegram_http = std::make_shared<m3test::MockHttp>();
        c.clock = &clock;
        c.env = kNoEnv;
        api::AppServer srv(c);
        CHECK(srv.eval_mode() == core::EvalMode::Event);
        srv.start();
        auto* events = srv.manager().monitor().event_dispatcher();
        REQUIRE(events != nullptr);
        CHECK(events->running());
        CHECK(events->accounts() == 7);
        CHECK(srv.quote_board().listener_count() == 1);
        const auto call = [&](const std::string& method, const std::string& target, const std::string& body, m2test::Headers extra) {
            m2test::Headers h = {{"Content-Type", "application/json"}, {"Host", "127.0.0.1"}, {"X-Account-Id", "paper"}};
            for (auto& e : extra) h.push_back(std::move(e));
            const auto r = m2test::request(srv.port(), method, target, h, body);
            return std::make_pair(r.status, r.body.empty() ? nlohmann::json() : nlohmann::json::parse(r.body, nullptr, false));
        };
        const auto [hs, health] = call("GET", "/api/health", "", {});
        REQUIRE(hs == 200);
        CHECK(health["status"] == "ok");
        CHECK_FALSE(health.contains("eval_mode"));  // the mode never leaks into a Python-parity body
        // tick push: a bot created over HTTP buys on its strand as soon as the tape crosses T1 (the poll is 60 s)
        REQUIRE(push_tick(srv.quote_board(), "SMH", "100", clock.now_utc_ms()));
        const nlohmann::json create = {{"symbol", "SMH"}, {"budget_usd", 3000}, {"reference_high", 120}, {"buy_drops_pct", {5, 10, 20}}};
        const auto [cs, made] = call("POST", "/api/bots", create.dump(), {{"X-Idempotency-Key", "m5-bot-key-0001"}});
        REQUIRE(cs == 200);
        const std::string id = made["id"].get<std::string>();
        CHECK(made["total_shares"] == 0);
        auto& paper = srv.manager().actor(BrokerType::Paper);
        REQUIRE(eventually([&] { const auto w = paper.watchers(); return w && w->watches("SMH"); }, 5'000));
        REQUIRE(eventually([&] {
            const auto t = srv.manager().monitor().account_ticks()[0];
            return t.cycles_done >= 1 && !t.in_flight;
        }, 60'000));  // the start-up cycle is done; the next one is 60 s away
        const auto polls = srv.manager().monitor().account_ticks()[0].cycles_done;
        REQUIRE(push_tick(srv.quote_board(), "SMH", "94.9", clock.now_utc_ms()));
        REQUIRE(eventually([&] {
            const auto snap = paper.snapshot();  // keep shared_ptr alive across range-for (C++20 temporary lifetime)
            if (!snap) return false;
            for (const auto& b : snap->bots) {
                if (b.id == id && b.total_shares.is_positive()) return true;
            }
            return false;
        }, 10'000));
        CHECK(events->stats(BrokerType::Paper).batches_dispatched >= 1);
        CHECK(srv.manager().monitor().account_ticks()[0].cycles_done == polls);  // the quote push traded, not the poll
        const auto [ds, dash] = call("GET", "/api/dashboard", "", {});
        REQUIRE(ds == 200);
        CHECK_FALSE(dash.contains("eval_mode"));
        bool held = false;
        for (const auto& b : dash["bots"]) held = held || (b["id"] == id && b["total_shares"].get<std::int64_t>() > 0);
        CHECK(held);
        // the 60 s maintenance checkpoint of server_main, while the event loop is live: PASSIVE, never blocking
        CHECK_NOTHROW(srv.context().store.checkpoint_all());
        REQUIRE(push_tick(srv.quote_board(), "SMH", "94.8", clock.now_utc_ms()));
        srv.stop();
        CHECK_FALSE(events->running());
        CHECK(srv.quote_board().listener_count() == 0);  // detached: a late feed tick reaches nobody
        CHECK(push_tick(srv.quote_board(), "SMH", "94.7", clock.now_utc_ms()));
    }

    TEST_CASE("ledger WAL policy: wal_autocheckpoint = 1000, synchronous = FULL; an idle PASSIVE checkpoint never blocks writes") {
        TempDir dir;
        storage::LedgerDb ledger(dir.path() / "grid_trader_paper.db", BrokerType::Paper);
        CHECK(ledger.db().pragma_text("wal_autocheckpoint") == "1000");
        CHECK(ledger.db().pragma_text("journal_mode") == "wal");
        CHECK(ledger.db().pragma_text("synchronous") == "2");
        auto reader = storage::SqliteDb::open(ledger.path());  // an HTTP-side reader holding a WAL snapshot
        reader.exec("BEGIN");
        {
            auto q = reader.prepare("SELECT COUNT(*) FROM orders");
            REQUIRE(q.step());
        }
        std::int64_t worst_us = 0;
        for (int i = 0; i < 60; ++i) {
            auto o = draft("SMH", core::Action::Buy, 1, "100");
            o.id = "ord-wal-" + std::to_string(i);
            o.status = core::OrderStatus::Submitted;
            o.created_at = "2026-12-07T16:00:00Z";
            o.updated_at = o.created_at;
            const auto t0 = SteadyClock::now();
            (void)ledger.save_order(o);
            worst_us = std::max(worst_us, micros_since(t0));
            if (i % 10 == 9) {
                const auto [wal_frames, copied] = ledger.db().checkpoint_passive();  // never waits for the open reader
                CHECK(wal_frames >= copied);
            }
        }
        reader.exec("COMMIT");
        const auto [frames, folded] = ledger.db().checkpoint_passive();  // idle: every frame folds back
        CHECK(frames == folded);
        CHECK(ledger.list_orders(100).size() == 60);
        MESSAGE("worst hot-path write next to a reader + passive checkpoints: " << worst_us << " us");
        CHECK(worst_us < 2'000'000);  // never parked on the 8 s busy timeout
    }
}
