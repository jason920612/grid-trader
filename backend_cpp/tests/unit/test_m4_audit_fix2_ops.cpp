// M4-Fix-2 red-team audit wave 2 - CONCURRENCY / OPS group regressions:
//   P1-17  kill_all_accounts returns by its deadline even with one account strand completely wedged (the old
//          std::async future blocked in its destructor); the wedged account is reported timed_out, its sweep still
//          lands afterwards (no use-after-free: ASan / LSan clean).
//   P1-19  the monitor dispatches per-account cycles concurrently on each account's own strand: a wedged simulation
//          account never delays a live account's cycle, the in-flight guard skips it (recorded), a cycle queued
//          after stop() skips its work, per-account last-tick atomics.
//   P2-34  the Telegram worker has its own condition variable: an enqueue during a send_test back-off still wakes it.
//   P2-35  a 429 retry_after pauses the worker GLOBALLY (a different alert waits too; a send_test during the pause
//          fails at once); every outgoing text is capped at 4096 code points, CJK-safe and HTML-balanced; concurrent
//          send_test beyond the bound fails busy at once.
// Every wait is bounded; a regression shows up as a failed timing check (watchdogs release wedged strands).
#include "m4b_support.hpp"

#include "core/text.hpp"
#include "engine/account_manager.hpp"
#include "engine/monitor.hpp"
#include "notify/telegram.hpp"
#include "notify/telegram_notifier.hpp"

#include <asio/thread_pool.hpp>

#include <condition_variable>
#include <deque>
#include <future>
#include <map>
#include <mutex>
#include <thread>

using namespace m4b;
using namespace std::chrono_literals;
using core::BrokerType;
using Clock = std::chrono::steady_clock;

namespace {

// ------------------------------------------------------------------ account manager rig (as test_m4b_manager.cpp)
struct Rig {
    TempDir dir;
    core::ManualClock clock{ny("2026-12-07", 11), 1'000'000};
    market::TwseCalendarRegistry cal;
    m3test::MockHttp http;
    std::unique_ptr<storage::DataStore> store;
    std::unique_ptr<feeds::MarketDataProvider> md_us;
    std::unique_ptr<feeds::MarketDataProvider> md_tw;
    std::map<BrokerType, std::shared_ptr<broker::IBroker>> brokers;
    asio::thread_pool pool{4};
    std::unique_ptr<engine::AccountManager> mgr;

    Rig() {
        storage::DataStoreOptions o;
        o.data_dir = dir.path();
        o.mode = storage::OpenMode::ReadWrite;
        store = std::make_unique<storage::DataStore>(o);
        md_us = std::make_unique<feeds::MarketDataProvider>(feeds::MdpOptions{core::Market::US, 60'000, true, true}, http, clock, cal);
        md_tw = std::make_unique<feeds::MarketDataProvider>(feeds::MdpOptions{core::Market::TW, 60'000, true, true}, http, clock, cal);
        brokers[BrokerType::Paper] = std::make_shared<broker::PaperBroker>(broker::PaperOptions{core::Market::US, Ratio::from_raw(80'000), {}}, *md_us, clock, cal);
        brokers[BrokerType::PaperTw] = std::make_shared<broker::PaperBroker>(broker::PaperOptions{core::Market::TW, Ratio::from_raw(80'000), {}}, *md_tw, clock, cal);
        for (const auto t : {BrokerType::ShioajiSim, BrokerType::ShioajiLive, BrokerType::Ibkr, BrokerType::ShioajiTwSim, BrokerType::ShioajiTwLive}) {
            brokers[t] = std::make_shared<MockBroker>(t);
        }
        engine::AccountManagerDeps d;
        d.store = store.get();
        d.brokers = [this](BrokerType t) { return brokers.at(t); };
        d.executor = pool.get_executor();
        d.clock = &clock;
        d.calendar = &cal;
        d.marker_dir = dir.path();
        mgr = std::make_unique<engine::AccountManager>(std::move(d));
    }
    ~Rig() {
        mgr.reset();
        pool.join();
    }
};

// A latch posted onto an account strand: the strand is wedged until release() (idempotent).
struct Gate {
    std::mutex mu;
    std::condition_variable cv;
    bool entered{false};
    bool open{false};
    void enter_and_wait() {
        std::unique_lock<std::mutex> lk(mu);
        entered = true;
        cv.notify_all();
        cv.wait(lk, [this] { return open; });
    }
    bool wait_entered(std::chrono::milliseconds t) {
        std::unique_lock<std::mutex> lk(mu);
        return cv.wait_for(lk, t, [this] { return entered; });
    }
    void release() {
        {
            const std::lock_guard<std::mutex> lk(mu);
            open = true;
        }
        cv.notify_all();
    }
    void wait_open_for(std::chrono::milliseconds t) {
        std::unique_lock<std::mutex> lk(mu);
        cv.wait_for(lk, t, [this] { return open; });
    }
};

// Wedges `account`'s strand; the watchdog releases it after 10 s at the latest (so a regression fails a timing check
// instead of hanging) and on destruction (before the Rig drains the strands).
struct Wedge {
    std::shared_ptr<Gate> gate = std::make_shared<Gate>();
    std::thread watchdog;
    Wedge(engine::AccountManager& mgr, BrokerType account) {
        mgr.actor(account).post_async([g = gate](engine::EngineContext&, engine::OrderGateway&) { g->enter_and_wait(); });
        watchdog = std::thread([g = gate] {
            g->wait_open_for(10s);
            g->release();
        });
        REQUIRE(gate->wait_entered(5s));
    }
    ~Wedge() {
        gate->release();
        watchdog.join();
    }
    Wedge(const Wedge&) = delete;
    Wedge& operator=(const Wedge&) = delete;
};

std::int64_t ms_since(Clock::time_point t0) { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count(); }

template <class Pred>
bool eventually(Pred p, std::chrono::milliseconds timeout = 5s) {
    const auto end = Clock::now() + timeout;
    while (Clock::now() < end) {
        if (p()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return p();
}

const engine::AccountCycleReport* report_of(const std::vector<engine::AccountCycleReport>& rs, BrokerType a) {
    for (const auto& r : rs) {
        if (r.account == a) return &r;
    }
    return nullptr;
}

engine::AccountTickInfo tick_of(engine::Monitor& m, BrokerType a) {
    for (const auto& t : m.account_ticks()) {
        if (t.account == a) return t;
    }
    return {};
}

// ------------------------------------------------------------------ Telegram rig
const std::string kToken = "123456789:AAHsecretPartOfTheToken_x-y";
const notify::TelegramCredentials kCreds{kToken, "-100123"};

feeds::HttpResult http(int status, std::string body = "{\"ok\":true}") {
    feeds::HttpResult r;
    r.outcome = feeds::HttpOutcome::Ok;
    r.status = status;
    r.body = std::move(body);
    return r;
}

// Scripted IHttpClient (answers queued results, then 200) recording each request's text + arrival time; a gate can
// hold requests inside perform().
class TimedHttp final : public feeds::IHttpClient {
public:
    struct Seen {
        std::string text;
        Clock::time_point at;
    };
    feeds::HttpResult perform(const feeds::HttpRequestSpec& r) override {
        feeds::HttpResult res = http(200);
        std::unique_lock<std::mutex> lk(mu_);
        seen_.push_back({storage::codec::parse_json(r.body).at("text").get<std::string>(), Clock::now()});
        if (!script_.empty()) {
            res = script_.front();
            script_.pop_front();
        }
        cv_.notify_all();
        cv_.wait(lk, [this] { return open_; });
        return res;
    }
    void push(feeds::HttpResult r) {
        const std::lock_guard<std::mutex> lk(mu_);
        script_.push_back(std::move(r));
    }
    void set_gate(bool open) {
        {
            const std::lock_guard<std::mutex> lk(mu_);
            open_ = open;
        }
        cv_.notify_all();
    }
    bool wait_count(std::size_t n, std::chrono::milliseconds t = 5s) {
        std::unique_lock<std::mutex> lk(mu_);
        return cv_.wait_for(lk, t, [&] { return seen_.size() >= n; });
    }
    std::vector<Seen> seen() const {
        const std::lock_guard<std::mutex> lk(mu_);
        return seen_;
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<feeds::HttpResult> script_;
    std::vector<Seen> seen_;
    bool open_{true};
};

notify::NotifierOptions fast() {
    notify::NotifierOptions o;
    o.min_send_interval = 0ms;
    o.requeue_base = 5ms;
    o.requeue_cap = 20ms;
    o.max_attempts = 1;
    return o;
}

std::size_t cps(std::string_view s) {
    std::size_t n = 0;
    for (const char c : s) n += (static_cast<unsigned char>(c) & 0xC0U) != 0x80U ? 1U : 0U;
    return n;
}

std::string repeat(std::string_view s, int n) {
    std::string out;
    for (int i = 0; i < n; ++i) out += s;
    return out;
}

}  // namespace

TEST_SUITE("m4_fix2_ops.kill_all") {
    TEST_CASE("P1-17: kill-all returns by its deadline with one account strand wedged; the late sweep still lands") {
        Rig rig;
        rig.mgr->start();
        {
            Wedge wedge(*rig.mgr, BrokerType::ShioajiSim);
            const auto t0 = Clock::now();
            const auto r = rig.mgr->kill_all_accounts(false, 1'000);
            const auto took = ms_since(t0);
            MESSAGE("kill_all with a wedged strand returned after " << took << " ms (deadline 1000 ms)");
            CHECK(took >= 900);   // it did wait for the wedged account up to the deadline
            CHECK(took < 4'000);  // ... and no longer (the old std::async future blocked until the 10 s watchdog)
            CHECK(r["ok"] == false);
            REQUIRE(r["accounts"].size() == 5);
            const auto& sim = r["accounts"]["shioaji_sim"];
            CHECK(sim["timed_out"] == true);
            CHECK(sim["kill_switch_persisted"] == false);
            CHECK(sim["kill_switch_in_memory_latched"] == true);
            CHECK(sim["failed"] == 1);
            CHECK(r["failed_persist_accounts"] == engine::Json::array({"shioaji_sim"}));
            for (const char* a : {"shioaji_live", "shioaji_tw_live", "shioaji_tw_sim", "ibkr"}) {
                CHECK(r["accounts"][a]["kill_switch_persisted"] == true);
                CHECK_FALSE(r["accounts"][a].contains("timed_out"));
            }
            wedge.gate->release();
            // the strand runs the queued sweep after the wedge; a post_sync queued behind it observes the persisted flag
            const bool flag = rig.mgr->actor(BrokerType::ShioajiSim).post_sync(
                [](engine::EngineContext& ctx, engine::OrderGateway&) { return ctx.kill().latched() && ctx.db().kill_switch_flag(); });
            CHECK(flag);
        }
        // a second kill-all with nothing wedged is fully green and fast
        const auto t1 = Clock::now();
        const auto again = rig.mgr->kill_all_accounts(false, 1'000);
        CHECK(again["ok"] == true);
        CHECK(ms_since(t1) < 1'000);
        rig.mgr->shutdown();  // drains every strand (incl. the late sweep's after_command) before freeing the actors
    }

    TEST_CASE("P1-17: a manager torn down right after a timed-out kill-all frees nothing under the late sweep") {
        auto rig = std::make_unique<Rig>();
        rig->mgr->start();
        auto wedge = std::make_unique<Wedge>(*rig->mgr, BrokerType::ShioajiTwSim);
        const auto r = rig->mgr->kill_all_accounts(true, 200);
        CHECK(r["accounts"]["shioaji_tw_sim"]["timed_out"] == true);
        CHECK(r["accounts"].size() == 7);
        wedge.reset();  // release, then shutdown drains the strand: the late sweep completes into its own slot
        rig.reset();
        CHECK(true);
    }
}

TEST_SUITE("m4_fix2_ops.monitor") {
    TEST_CASE("P1-19: a wedged simulation account never delays the live accounts' cycles; the in-flight guard skips it") {
        Rig rig;
        rig.mgr->start();
        engine::Monitor& mon = rig.mgr->monitor();
        {
            Wedge wedge(*rig.mgr, BrokerType::ShioajiSim);  // ShioajiSim precedes ShioajiLive in accounts()
            auto t0 = Clock::now();
            auto reps = mon.run_cycle_for(2'000ms);  // waits the full bound: the sim cycle cannot finish
            const auto took = ms_since(t0);
            CHECK(took < 8'000);  // old code: monitored_accounts() blocked on the wedged strand until the 10 s watchdog
            const auto* live = report_of(reps, BrokerType::ShioajiLive);
            REQUIRE(live != nullptr);
            CHECK_FALSE(live->timed_out);
            CHECK(std::find(live->stages.begin(), live->stages.end(), "bots") != live->stages.end());
            REQUIRE(report_of(reps, BrokerType::ShioajiTwLive) != nullptr);
            CHECK_FALSE(report_of(reps, BrokerType::ShioajiTwLive)->timed_out);
            const auto* sim = report_of(reps, BrokerType::ShioajiSim);
            REQUIRE(sim != nullptr);
            CHECK(sim->timed_out);
            CHECK(tick_of(mon, BrokerType::ShioajiSim).in_flight);
            CHECK(tick_of(mon, BrokerType::ShioajiLive).cycles_done == 1);
            CHECK(tick_of(mon, BrokerType::ShioajiLive).last_done_ms > 0);

            // round 2: the sim cycle is still queued behind the wedge -> skipped (not stacked), live runs again
            t0 = Clock::now();
            reps = mon.run_cycle_for(2'000ms);
            CHECK(ms_since(t0) < 1'900);  // nothing waited on the skipped account
            sim = report_of(reps, BrokerType::ShioajiSim);
            REQUIRE(sim != nullptr);
            CHECK(sim->skipped_in_flight);
            CHECK(tick_of(mon, BrokerType::ShioajiSim).skipped_in_flight == 1);
            CHECK(tick_of(mon, BrokerType::ShioajiLive).cycles_done == 2);
            REQUIRE(report_of(reps, BrokerType::ShioajiLive) != nullptr);
            CHECK(report_of(reps, BrokerType::ShioajiLive)->errors.empty());

            // release: the queued sim cycle runs, clears its in-flight flag
            wedge.gate->release();
            REQUIRE(eventually([&] { return !tick_of(mon, BrokerType::ShioajiSim).in_flight; }));
            CHECK(tick_of(mon, BrokerType::ShioajiSim).cycles_done == 1);
        }
        // round 3: everything dispatched again, nothing skipped or timed out
        const auto reps = mon.run_cycle();
        for (const auto& r : reps) {
            CHECK_FALSE(r.skipped_in_flight);
            CHECK_FALSE(r.timed_out);
        }
        REQUIRE(report_of(reps, BrokerType::ShioajiSim) != nullptr);
        CHECK(mon.cycles() == 3);
    }

    TEST_CASE("P1-19: a cycle still queued when the monitor stops skips its work; the loop only dispatches") {
        Rig rig;
        rig.mgr->start();
        engine::Monitor& mon = rig.mgr->monitor();
        {
            Wedge wedge(*rig.mgr, BrokerType::ShioajiLive);
            const auto reps = mon.run_cycle_for(50ms);
            REQUIRE(report_of(reps, BrokerType::ShioajiLive) != nullptr);
            CHECK(report_of(reps, BrokerType::ShioajiLive)->timed_out);
            mon.stop();
            wedge.gate->release();
            REQUIRE(eventually([&] { return !tick_of(mon, BrokerType::ShioajiLive).in_flight; }));
            CHECK(tick_of(mon, BrokerType::ShioajiLive).cycles_done == 0);  // stopped: the queued cycle did nothing
        }
        // the background loop keeps dispatching while one account is wedged, and shutdown stays clean
        engine::MonitorOptions mo;
        mo.interval_ms = 20;
        rig.mgr->start_monitor(mo);
        {
            Wedge wedge(*rig.mgr, BrokerType::ShioajiSim);
            engine::Monitor& bg = rig.mgr->monitor();
            const auto live0 = tick_of(bg, BrokerType::ShioajiLive).cycles_done;
            const auto sim0 = tick_of(bg, BrokerType::ShioajiSim).cycles_done;
            REQUIRE(eventually([&] { return tick_of(bg, BrokerType::ShioajiLive).cycles_done >= live0 + 3; }));
            CHECK(tick_of(bg, BrokerType::ShioajiSim).cycles_done <= sim0 + 1);  // at most the one already running
            CHECK(tick_of(bg, BrokerType::ShioajiSim).skipped_in_flight >= 1);
        }
        rig.mgr->shutdown();
        CHECK(rig.mgr->shutdown_log() == std::vector<std::string>{"monitor_stopped", "actors_stopped", "sidecars_stopped"});
    }
}

TEST_SUITE("m4_fix2_ops.telegram") {
    TEST_CASE("P2-35: a 429 retry_after pauses the worker for EVERY later alert, not only the retried one") {
        auto h = std::make_shared<TimedHttp>();
        notify::TelegramNotifier n(h, [] { return kCreds; }, fast());
        h->push(http(429, "{\"ok\":false,\"parameters\":{\"retry_after\":0.4}}"));
        CHECK(n.enqueue_html("<b>A</b> first"));
        REQUIRE(h->wait_count(1));
        CHECK(n.enqueue_html("<b>B</b> a different alert"));
        REQUIRE(n.wait_idle(5s));
        const auto seen = h->seen();
        REQUIRE(seen.size() == 3);  // A (429), then B and the A retry
        bool b_sent = false;
        for (std::size_t i = 1; i < seen.size(); ++i) {
            const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(seen[i].at - seen[0].at).count();
            MESSAGE("send " << i << " " << gap << " ms after the 429");
            CHECK(gap >= 390);  // before the fix B went out immediately
            b_sent = b_sent || seen[i].text == "<b>B</b> a different alert";
        }
        CHECK(b_sent);
        CHECK(n.stats().sent == 2);
    }

    TEST_CASE("P2-35: a 429 on a test ping pauses the worker; a test ping during the pause fails at once") {
        auto h = std::make_shared<TimedHttp>();
        notify::TelegramNotifier n(h, [] { return kCreds; }, fast());
        h->push(http(429, "{\"parameters\":{\"retry_after\":30}}"));
        const auto first = n.send_test(BrokerType::Paper, "");
        CHECK_FALSE(first.ok);
        CHECK(first.retry_after_ms == 30'000);
        const auto t0 = Clock::now();
        const auto second = n.send_test(BrokerType::Paper, "");
        CHECK(ms_since(t0) < 500);
        CHECK_FALSE(second.ok);
        CHECK(second.retryable);
        CHECK(second.message.starts_with(std::string(notify::TelegramNotifier::kRateLimitedPrefix)));
        CHECK(second.retry_after_ms > 29'000);
        CHECK(n.enqueue_html("held by the pause"));
        std::this_thread::sleep_for(100ms);
        CHECK(h->seen().size() == 1);  // neither the second ping nor the alert reached the Bot API
        CHECK(n.pending() == 1);
        n.stop();
        CHECK(n.stats().dropped_stopped == 1);
    }

    TEST_CASE("P2-35: outgoing text capped at 4096 code points, CJK-safe, HTML tags / entities never cut") {
        // short texts are untouched
        CHECK(notify::cap_telegram_html("<b>x</b> 台股") == "<b>x</b> 台股");
        const std::string exact = repeat("台", 4096);
        CHECK(notify::cap_telegram_html(exact) == exact);
        // 5000 CJK characters inside <b>: cut on a code point, ellipsis, the open tag closed
        const std::string cjk = "<b>【🔴 永豐台股實盤】</b>\n<b>" + repeat("台積電", 2000) + "</b>";
        const std::string capped = notify::cap_telegram_html(cjk);
        CHECK(cps(capped) <= 4096);
        CHECK(cps(capped) >= 4090);
        CHECK(core::text::valid_utf8(capped));
        CHECK(capped.starts_with("<b>【🔴 永豐台股實盤】</b>\n<b>台積電"));
        CHECK(capped.ends_with("…</b>"));
        // a cut landing inside a tag drops the partial tag (never "<b" / "</b" at the end)
        const std::string in_tag = std::string(4093, 'x') + "<b>yyyy</b>" + std::string(100, 'z');
        CHECK(notify::cap_telegram_html(in_tag) == std::string(4093, 'x') + "…");
        const std::string in_close = "<i>" + std::string(4090, 'x') + "</i>" + std::string(100, 'z');
        const std::string ic = notify::cap_telegram_html(in_close);  // the cut "</" is dropped, <i> closed in budget
        CHECK(cps(ic) <= 4096);
        CHECK(ic.starts_with("<i>xxx"));
        CHECK(ic.ends_with("x…</i>"));
        CHECK(ic.find('z') == std::string::npos);
        // ... and inside an entity ("&am")
        const std::string in_entity = std::string(4093, 'x') + "&amp;" + std::string(100, 'z');
        CHECK(notify::cap_telegram_html(in_entity) == std::string(4093, 'x') + "…");
        // nested open tags are all closed, innermost first, within the cap
        const std::string nested = "<b><i>" + repeat("股", 5000) + "</i></b>";
        const std::string cn = notify::cap_telegram_html(nested);
        CHECK(cps(cn) <= 4096);
        CHECK(cn.ends_with("…</i></b>"));
        CHECK(notify::cap_telegram_html("abc", 0).empty());

        // the client applies the cap to every request (worker alerts and test pings alike)
        auto h = std::make_shared<TimedHttp>();
        notify::TelegramNotifier n(h, [] { return kCreds; }, fast());
        CHECK(n.enqueue_html(cjk));
        REQUIRE(n.wait_idle(5s));
        REQUIRE(h->seen().size() == 1);
        CHECK(h->seen()[0].text == capped);
    }

    TEST_CASE("P2-35: concurrent send_test beyond the bound fails busy at once; the slot is released afterwards") {
        auto h = std::make_shared<TimedHttp>();
        notify::TelegramNotifier n(h, [] { return kCreds; }, fast());
        h->set_gate(false);
        auto first = std::async(std::launch::async, [&n] { return n.send_test(BrokerType::Paper, ""); });
        REQUIRE(h->wait_count(1));  // the first ping is held inside HTTP
        auto second = std::async(std::launch::async, [&n] { return n.send_test(BrokerType::ShioajiLive, ""); });
        const bool immediate = second.wait_for(500ms) == std::future_status::ready;  // old code: blocked behind the gate
        CHECK(immediate);
        CHECK(h->seen().size() == 1);
        h->set_gate(true);
        REQUIRE(second.wait_for(5s) == std::future_status::ready);
        const auto busy = second.get();
        if (immediate) {
            CHECK_FALSE(busy.ok);
            CHECK(busy.message == notify::TelegramNotifier::kTestBusyMessage);
        }
        REQUIRE(first.wait_for(5s) == std::future_status::ready);
        CHECK(first.get().ok);
        CHECK(n.send_test(BrokerType::Paper, "").ok);  // the bound is a concurrency limit, not a counter
        CHECK(h->seen().size() == 2);
    }

    TEST_CASE("P2-34: an enqueue while a test ping sleeps in its back-off still wakes the worker; stop interrupts it") {
        auto h = std::make_shared<TimedHttp>();
        notify::TelegramNotifier n(h, [] { return kCreds; }, fast());
        h->push(http(502, "bad gateway"));  // the ping backs off 800 ms (interruptible sleep)
        auto ping = std::async(std::launch::async, [&n] { return n.send_test(BrokerType::Paper, ""); });
        REQUIRE(h->wait_count(1));
        std::this_thread::sleep_for(30ms);  // the ping is now waiting in its back-off
        const auto t0 = Clock::now();
        for (int i = 0; i < 5; ++i) {
            CHECK(n.enqueue_html("alert " + std::to_string(i)));
            REQUIRE(eventually([&] { return n.stats().sent == static_cast<std::uint64_t>(i + 1); }, 2s));
        }
        CHECK(ms_since(t0) < 700);  // every alert went out while the ping was still sleeping
        n.stop();
        REQUIRE(ping.wait_for(2s) == std::future_status::ready);
        CHECK_FALSE(ping.get().ok);
    }
}
