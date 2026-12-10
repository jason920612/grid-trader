// M4-B multi-account manager + monitor scenarios on a real read-write DataStore (7 ledgers), 2 PaperBrokers + 5
// fault-injecting brokers on an asio thread pool: 7-account isolation, broker cross-wiring refused, global live cash
// breakdown (live only, TWD at one FX rate), the global kill switch, a Poll10s monitor cycle + the per-symbol event
// hook, the strict shutdown order, subscriptions diffing under the stream cap, watchlist CRUD, K-bars and the
// dashboard snapshot with Phase 20 TW / US market-semantic wording.
#include "m4b_support.hpp"

#include "broker/broker_factory.hpp"
#include "engine/account_manager.hpp"
#include "engine/account_snapshot.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/comp_queue.hpp"
#include "engine/dashboard.hpp"
#include "engine/kbars.hpp"
#include "engine/monitor.hpp"
#include "engine/subscriptions.hpp"
#include "engine/watchlist.hpp"

#include <asio/thread_pool.hpp>

#include <chrono>
#include <set>
#include <thread>
#include <tuple>

using namespace m4b;
using core::BrokerType;

namespace {

struct Rig {
    TempDir dir;
    core::ManualClock clock{ny("2026-12-07", 11), 1'000'000};
    market::TwseCalendarRegistry cal;
    m3test::MockHttp http;
    std::unique_ptr<storage::DataStore> store;
    std::unique_ptr<feeds::MarketDataProvider> md_us;
    std::unique_ptr<feeds::MarketDataProvider> md_tw;
    std::map<BrokerType, std::shared_ptr<broker::IBroker>> brokers;
    std::map<BrokerType, MockBroker*> mocks;
    std::mutex mu;
    std::vector<engine::EngineEvent> events;
    std::vector<std::string> sidecar_log;
    asio::thread_pool pool{2};
    std::unique_ptr<engine::AccountManager> mgr;

    explicit Rig(BrokerType swap_wrong = BrokerType::Paper, bool wire_wrong = false) {
        storage::DataStoreOptions o;
        o.data_dir = dir.path();
        o.mode = storage::OpenMode::ReadWrite;
        store = std::make_unique<storage::DataStore>(o);
        md_us = std::make_unique<feeds::MarketDataProvider>(feeds::MdpOptions{core::Market::US, 60'000, true, true}, http, clock, cal);
        md_tw = std::make_unique<feeds::MarketDataProvider>(feeds::MdpOptions{core::Market::TW, 60'000, true, true}, http, clock, cal);
        brokers[BrokerType::Paper] = std::make_shared<broker::PaperBroker>(broker::PaperOptions{core::Market::US, Ratio::from_raw(80'000), {}}, *md_us, clock, cal);
        brokers[BrokerType::PaperTw] = std::make_shared<broker::PaperBroker>(broker::PaperOptions{core::Market::TW, Ratio::from_raw(80'000), {}}, *md_tw, clock, cal);
        for (const auto t : {BrokerType::ShioajiSim, BrokerType::ShioajiLive, BrokerType::Ibkr, BrokerType::ShioajiTwSim, BrokerType::ShioajiTwLive}) {
            auto m = std::make_shared<MockBroker>(wire_wrong && t == swap_wrong ? BrokerType::ShioajiSim : t);
            mocks[t] = m.get();
            brokers[t] = m;
        }
        engine::AccountManagerDeps d;
        d.store = store.get();
        d.brokers = [this](BrokerType t) { return brokers.at(t); };
        d.executor = pool.get_executor();
        d.clock = &clock;
        d.calendar = &cal;
        d.marker_dir = dir.path();
        d.on_event = [this](const engine::EngineEvent& e) {
            const std::lock_guard<std::mutex> lock(mu);
            events.push_back(e);
        };
        d.stop_sidecars = [this] { sidecar_log.emplace_back("stopped"); };
        mgr = std::make_unique<engine::AccountManager>(std::move(d));
    }
    ~Rig() {
        mgr.reset();
        pool.join();
    }
    void set_cash(BrokerType a, const char* cash) {
        mgr->actor(a).post_sync([cash](engine::EngineContext& ctx, engine::OrderGateway&) {
            auto p = ctx.pools();
            p.broker_cash_usd = money(cash);
            p.emergency_cash_usd = Money{};
            p.skimmed_cash_pool_usd = Money{};
            p.sgov_parked_usd = Money{};
            ctx.save_pools(p, true);
            ctx.touch();
        });
    }
};

}  // namespace

TEST_SUITE("m4b.manager") {
    TEST_CASE("7 isolated accounts: own ledger / broker / market, cross-wired broker refused, events tagged per account") {
        Rig rig;
        const auto reports = rig.mgr->start();
        CHECK(reports.size() == 7);
        CHECK(rig.mgr->accounts().size() == 7);
        std::set<std::string> ledgers;
        std::set<const broker::IBroker*> seen;
        for (const auto a : rig.mgr->accounts()) {
            const auto info = rig.mgr->actor(a).post_sync([](engine::EngineContext& ctx, engine::OrderGateway&) {
                return std::make_tuple(storage::utf8_path(ctx.db().path().filename()), ctx.market(), ctx.account(), ctx.recovery_complete());
            });
            ledgers.insert(std::get<0>(info));
            CHECK(std::get<1>(info) == core::market_of(a));
            CHECK(std::get<2>(info) == a);
            CHECK(std::get<3>(info));
            CHECK(rig.mgr->broker_of(a)->broker_type() == a);
            seen.insert(rig.mgr->broker_of(a).get());
        }
        CHECK(ledgers.size() == 7);
        CHECK(seen.size() == 7);
        CHECK(ledgers.count("grid_trader_shioaji_tw_live.db") == 1);
        // live and simulation accounts land on different sidecar tiers
        CHECK((broker::BrokerFactory::tier_of(BrokerType::ShioajiLive) != broker::BrokerFactory::tier_of(BrokerType::ShioajiSim)));
        CHECK((broker::BrokerFactory::tier_of(BrokerType::ShioajiTwLive) == broker::BrokerFactory::tier_of(BrokerType::ShioajiLive)));
        CHECK((broker::BrokerFactory::tier_of(BrokerType::ShioajiTwSim) == broker::BrokerFactory::tier_of(BrokerType::ShioajiSim)));
        // events carry the account they came from
        rig.mgr->actor(BrokerType::ShioajiTwLive).post_sync([](engine::EngineContext& ctx, engine::OrderGateway&) {
            ctx.emit(engine::make_event("probe_event"));
        });
        {
            const std::lock_guard<std::mutex> lock(rig.mu);
            REQUIRE_FALSE(rig.events.empty());
            CHECK(rig.events.back().payload["account_id"] == "shioaji_tw_live");
        }
        // entering a live account needs the explicit confirmation
        CHECK_THROWS_AS(rig.mgr->switch_account(BrokerType::ShioajiLive, false), engine::EngineError);
        const auto sw = rig.mgr->switch_account(BrokerType::ShioajiLive, true);
        CHECK(sw["active_account_id"] == "shioaji_live");
        CHECK(rig.mgr->active_account() == BrokerType::ShioajiLive);
        CHECK(rig.store->active_account() == BrokerType::ShioajiLive);
        // a broker whose type is not the account is never wired in
        Rig wrong(BrokerType::ShioajiLive, true);
        CHECK_THROWS_AS(wrong.mgr->start(), engine::EngineError);
    }

    TEST_CASE("global live cash breakdown counts live accounts only, TWD converted at one FX rate") {
        Rig rig;
        rig.mgr->start();
        rig.set_cash(BrokerType::ShioajiLive, "10000");
        rig.set_cash(BrokerType::ShioajiTwLive, "325000");
        rig.set_cash(BrokerType::ShioajiSim, "999999");
        const auto g = rig.mgr->global_live_summary(px("32.5"));
        CHECK(g.included.size() == 2);
        CHECK(g.us_live_net_worth_usd == money("10000"));
        CHECK(g.tw_live_net_worth_twd == money("325000"));
        CHECK(g.total_net_worth_usd == money("20000"));
        CHECK(g.total_net_worth_twd == money("650000"));
        CHECK(g.broker_cash_usd == money("20000"));
        REQUIRE(g.live_accounts.size() == 2);
        for (const auto& r : g.live_accounts) CHECK(r.share_pct == std::optional<Ratio>(Ratio::from_units(50)));
        CHECK(std::find(g.excluded_simulation.begin(), g.excluded_simulation.end(), BrokerType::ShioajiSim) != g.excluded_simulation.end());
        CHECK(std::find(g.excluded_simulation.begin(), g.excluded_simulation.end(), BrokerType::Paper) != g.excluded_simulation.end());
        CHECK(g.excluded_non_live == std::vector<BrokerType>{BrokerType::Ibkr});
        const auto j = g.to_json();
        CHECK(j["live_accounts"].size() == 2);
        CHECK(j["included_account_ids"][0] == "shioaji_live");
    }

    TEST_CASE("global kill switch: every non-paper account latched + persisted; paper only when asked") {
        Rig rig;
        rig.mgr->start();
        const auto r = rig.mgr->kill_all_accounts(false);
        CHECK(r["ok"] == true);
        CHECK(r["accounts"].size() == 5);
        for (const auto a : {BrokerType::ShioajiLive, BrokerType::ShioajiTwLive, BrokerType::ShioajiSim, BrokerType::ShioajiTwSim, BrokerType::Ibkr}) {
            const bool flag = rig.mgr->actor(a).post_sync([](engine::EngineContext& ctx, engine::OrderGateway&) { return ctx.db().kill_switch_flag(); });
            CHECK(flag);
            CHECK(rig.mgr->actor(a).snapshot()->kill_switch_active);
        }
        CHECK_FALSE(rig.mgr->actor(BrokerType::Paper).snapshot()->kill_switch_active);
        const auto all = rig.mgr->kill_all_accounts(true);
        CHECK(all["accounts"].size() == 7);
        CHECK(rig.mgr->actor(BrokerType::Paper).snapshot()->kill_switch_active);
    }

    TEST_CASE("Poll10s monitor cycle over every monitored account, per-symbol event hook, strict shutdown order") {
        Rig rig;
        rig.mgr->start();
        rig.md_us->set_override("SMH", px("100"));
        rig.set_cash(BrokerType::Paper, "10000");
        const auto bot = rig.mgr->actor(BrokerType::Paper).post_sync([](engine::EngineContext& ctx, engine::OrderGateway& gw) {
            engine::CreateBotRequest r;
            r.symbol = "SMH";
            r.budget_usd = money("3000");
            r.reference_high = px("120");
            r.buy_drops_pct = {Ratio::from_units(5), Ratio::from_units(10), Ratio::from_units(20)};
            return engine::create_bot(ctx, gw, r).bot;
        });
        const auto monitored = rig.mgr->monitored_accounts();
        CHECK(std::find(monitored.begin(), monitored.end(), BrokerType::Paper) != monitored.end());  // the foreground account
        CHECK(std::find(monitored.begin(), monitored.end(), BrokerType::PaperTw) == monitored.end());  // background paper idles
        const auto reports = rig.mgr->monitor().run_cycle();
        CHECK(reports.size() == monitored.size());
        for (const auto& rep : reports) {
            CHECK(rep.errors.empty());
            CHECK(std::find(rep.stages.begin(), rep.stages.end(), "bots") != rep.stages.end());
            CHECK(std::find(rep.stages.begin(), rep.stages.end(), "compensation") != rep.stages.end());
            CHECK(std::find(rep.stages.begin(), rep.stages.end(), "typhoon") != rep.stages.end());
            CHECK(std::find(rep.stages.begin(), rep.stages.end(), "subscriptions") != rep.stages.end());
        }
        // eval_mode = Event: the same per-symbol logic, straight onto the account strand
        rig.md_us->set_override("SMH", px("94.9"));
        const auto t0 = std::chrono::steady_clock::now();
        const auto evs = rig.mgr->monitor().evaluate_symbol_event(BrokerType::Paper, "SMH");
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
        MESSAGE("evaluate_symbol_event latency (incl. a paper fill + SQLite commit): " << us << " us");
        CHECK(has_event(evs, "order_filled"));
        const auto snap = rig.mgr->actor(BrokerType::Paper).snapshot();
        CHECK(snap->dashboard.positions == 1);
        bool found = false;
        for (const auto& b : snap->bots) found = found || (b.id == bot.id && b.total_shares.is_positive());
        CHECK(found);
        // background loop starts and stops cleanly; shutdown runs monitor -> actors -> sidecars
        engine::MonitorOptions mo;
        mo.interval_ms = 20;
        rig.mgr->start_monitor(mo);
        for (int i = 0; i < 200 && rig.mgr->monitor().cycles() < 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK(rig.mgr->monitor().cycles() >= 2);
        rig.mgr->shutdown();
        CHECK(rig.mgr->shutdown_log() == std::vector<std::string>{"monitor_stopped", "actors_stopped", "sidecars_stopped"});
        CHECK(rig.sidecar_log.size() == 1);
        CHECK_FALSE(rig.mgr->monitor().running());
    }

    TEST_CASE("subscriptions: priority / held / watch order, odd-lot streams cost 3, capped by the stream budget, diffed") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.set_cash(money("10000000"));
        e.mock->limits = {px("900"), px("1100")};
        set_quote(e, "2330", "1000");
        engine::CreateBotRequest r;
        r.symbol = "2330";
        r.budget_usd = money("3000000");
        r.reference_high = px("1100");
        engine::create_bot(*e.ctx, *e.gw, r);
        storage::ManualPosition p;
        p.symbol = "2317";
        p.shares = Shares::of(1500);
        p.avg_cost = px("100");
        e.ledger->save_manual_position(p, e.ctx->now_iso());
        const auto wl = engine::watchlist_symbols(*e.ctx);
        auto plan = engine::plan_subscriptions(*e.ctx, wl, 8);
        CHECK(plan.streams <= 8);
        CHECK(plan.symbols.front() == "2330");  // the active bot first
        CHECK(std::find(plan.odd_lot.begin(), plan.odd_lot.end(), "2330") != plan.odd_lot.end());
        CHECK(std::find(plan.symbols.begin(), plan.symbols.end(), "2317") != plan.symbols.end());  // held (odd 1,500)
        CHECK_FALSE(plan.dropped.empty());  // the budget is exhausted before the whole watchlist
        CHECK(plan.changed());
        engine::apply_subscriptions(*e.ctx, plan);
        CHECK(e.mock->sub_calls.size() == 1);
        plan = engine::plan_subscriptions(*e.ctx, wl, 8);
        CHECK_FALSE(plan.changed());
        engine::apply_subscriptions(*e.ctx, plan);
        CHECK(e.mock->sub_calls.size() == 1);  // unchanged: the broker is not called again
        const auto full = engine::plan_subscriptions(*e.ctx, wl, 150);
        CHECK(full.dropped.empty());
        CHECK(full.removed.empty());
        CHECK(full.added.size() > 0);
    }

    TEST_CASE("watchlist CRUD persisted per account, K-bars, dashboard snapshot with Phase 20 market wording") {
        Env us(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        CHECK(engine::watchlist_symbols(*us.ctx).front() == "SMH");
        engine::watchlist_add(*us.ctx, "NVDA", "輝達");
        CHECK(engine::watchlist_remove(*us.ctx, "SMH"));
        CHECK_FALSE(engine::watchlist_remove(*us.ctx, "SMH"));
        CHECK_THROWS_AS(engine::watchlist_add(*us.ctx, "2330"), engine::EngineError);  // never a TW code on a US account
        us.rebuild();
        auto syms = engine::watchlist_symbols(*us.ctx);
        CHECK(std::find(syms.begin(), syms.end(), "NVDA") != syms.end());
        CHECK(std::find(syms.begin(), syms.end(), "SMH") == syms.end());
        engine::watchlist_add(*us.ctx, "SMH");
        syms = engine::watchlist_symbols(*us.ctx);
        CHECK(std::find(syms.begin(), syms.end(), "SMH") != syms.end());
        CHECK(engine::watchlist_json(*us.ctx).size() == syms.size());
        Env tw(core::BrokerType::PaperTw, tpe("2026-12-08", 10), true);
        const auto tsyms = engine::watchlist_symbols(*tw.ctx);
        CHECK(std::find(tsyms.begin(), tsyms.end(), "2330") != tsyms.end());
        CHECK(std::find(tsyms.begin(), tsyms.end(), "SMH") == tsyms.end());
        // K-bars: recent window from the broker (paper: deterministic synthetic), long range falls back to the KbarStore
        us.md->set_override("SMH", px("100"));
        const auto k = engine::load_symbol_kbars(*us.ctx, us.md.get(), nullptr, "SMH", 60);
        CHECK_FALSE(k.bars.empty());
        CHECK(k.bars.size() <= 60);
        CHECK_FALSE(k.data_source.empty());
        storage::KbarStore store(us.dir.path() / "market_kbar_cache.sqlite3");
        std::vector<storage::KBar> bars;
        for (int d = 1; d <= 5; ++d) {
            storage::KBar b;
            b.time = "2026-11-0" + std::to_string(d);
            b.open = b.high = b.low = b.close = px("90");
            b.volume = 100;
            bars.push_back(b);
        }
        store.save("US", "QQQM", bars, "yahoo", "2026-11-05", "", us.ctx->now_iso());
        const auto longk = engine::load_symbol_kbars(*us.ctx, us.md.get(), &store, "QQQM", 600);
        CHECK(longk.data_source == "cache");
        CHECK(longk.bars.size() >= 5);
        CHECK(longk.to_json()["history"]["bar_count"] == longk.bars.size());
        // dashboard: holdings valued from cached quotes (cost fallback flagged), net worth = cash pools + holdings
        us.set_cash(money("5000"));
        storage::ManualPosition p;
        p.symbol = "SMH";
        p.shares = Shares::of(10);
        p.avg_cost = px("90");
        p.total_cost_basis = money("900");
        us.ledger->save_manual_position(p, us.ctx->now_iso());
        const auto snap = engine::build_snapshot(*us.ctx, 1);
        const auto& v = snap->dashboard;
        CHECK(v.positions == 1);
        CHECK(v.currency == "USD");
        CHECK(v.settlement == "T+1");
        CHECK(v.net_worth == engine::r2(v.pools.broker_cash_usd + v.pools.emergency_cash_usd + v.pools.skimmed_cash_pool_usd + v.pools.sgov_parked_usd + v.holdings_value));
        CHECK(v.to_json()["holdings"].size() == 1);
        CHECK(wording_violations(engine::dashboard_texts(v), core::Market::US).empty());
        const auto tv = engine::build_dashboard_view(*tw.ctx);
        CHECK(tv.currency == "TWD");
        CHECK(tv.currency_symbol == "NT$");
        CHECK(tv.settlement == "T+2");
        CHECK(wording_violations(engine::dashboard_texts(tv), core::Market::TW).empty());
        CHECK_FALSE(wording_violations({"美股帳號 交割 T+1 $100"}, core::Market::TW).empty());  // the checker itself bites
        CHECK_FALSE(wording_violations({"台股 08:30 ROD NT$950"}, core::Market::US).empty());
    }
}
