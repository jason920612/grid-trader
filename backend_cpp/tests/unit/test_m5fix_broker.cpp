// M5-Fix group BROKER regressions (P1-E P2-7 P2-10 P2-12: US trigger-grade source, adapter quote caches, UTF-8
// sanitizing, subscription retry).
#include "m5fix_broker_support.hpp"

// >>> M5-Fix P1-E
namespace m5fix_p1e {
using namespace m5fix_broker;
TEST_CASE("M5-Fix P1-E: a Yahoo fallback print is never trigger-grade for a live US bot (no exit placed, none cancelled)") {
    const std::int64_t now = ny("2026-12-08", 11);  // Tuesday 11:00 ET: regular session
    // layer 1: the live US market data (what the adapter serves once quote.snapshots times out) marks a print older than
    // 60 s stale; the paper market data keeps the Python semantics (a fresh Yahoo answer is never stale)
    const feeds::Quote old5 = factory_yahoo_quote("SMH", "108", now, 300'000);
    REQUIRE(old5.source == feeds::QuoteSource::Yahoo);
    CHECK(old5.price == px("108"));
    CHECK(old5.ts_utc_ms == now - 300'000);
    CHECK(old5.rth_session_ready);
    CHECK(old5.is_stale);
    const feeds::Quote young10 = factory_yahoo_quote("SMH", "108", now, 10'000);
    CHECK_FALSE(young10.is_stale);
    CHECK(feeds::quote_trigger_grade(young10));  // quote-level flags look perfect: only the source gate keeps it out
    CHECK_FALSE(factory_yahoo_quote("SMH", "108", now, 300'000, true).is_stale);

    // layer 2: shioaji_live during RTH, a holding bot whose stop line (120 x 0.91 = 109.2) is above both Yahoo prints
    Env e(BrokerType::ShioajiLive, now, false);
    const auto bot = holding_bot(e, "SMH", 30, "100", "120");
    const auto sess = e.ctx->session();
    REQUIRE(sess.is_rth);
    for (const feeds::Quote& yq : {old5, young10}) {
        INFO("Yahoo print age ms = " << (now - yq.ts_utc_ms));
        serve_quote(e, yq);
        CHECK_FALSE(engine::us_rth_trigger_ok(*e.ctx, yq, sess));
        CHECK_FALSE(engine::us_trigger_grade(*e.ctx, yq, sess));
        CHECK_FALSE(has_event(engine::evaluate_bot(*e.ctx, *e.gw, bot.id), "trailing_exit_started"));
        // even a caller that (wrongly) passes rth_ready = true cannot start the exit
        CHECK(engine::drive_trailing_exit(*e.ctx, *e.gw, bot.id, yq, sess, yq.price, true).empty());
        const auto b = *e.ledger->get_bot(bot.id);
        CHECK(b.tp_tiers[2].status == core::TierStatus::Armed);
        CHECK_FALSE(b.tp_tiers[2].exit_active);
        CHECK(e.mock->place_calls == 0);  // no real SELL
    }
    // control: the broker's own RTH stream print below the stop still starts the exit (one working SELL)
    set_quote(e, "SMH", "108");
    REQUIRE(has_event(engine::evaluate_bot(*e.ctx, *e.gw, bot.id), "trailing_exit_started"));
    REQUIRE(e.mock->place_calls == 1);
    // the broker would confirm a cancel at once: only the trigger gate can keep the exit order alive
    e.mock->set_status("MOCK-1", broker::TradeStatus::Cancelled, 30, 0, std::nullopt, "SMH", core::Action::Sell);
    for (const std::int64_t age : {std::int64_t{10'000}, std::int64_t{300'000}}) {
        INFO("Yahoo rebound print age ms = " << age);
        const feeds::Quote rebound = factory_yahoo_quote("SMH", "115", now, age);  // above the stop: a "rebound"
        serve_quote(e, rebound);
        CHECK(engine::drive_trailing_exit(*e.ctx, *e.gw, bot.id, rebound, sess, rebound.price, true).empty());
        CHECK_FALSE(has_event(engine::evaluate_bot(*e.ctx, *e.gw, bot.id), "trailing_exit_reverted"));
        CHECK(e.mock->cancel_calls == 0);
        const auto b = *e.ledger->get_bot(bot.id);
        CHECK(b.tp_tiers[2].status == core::TierStatus::Exiting);
        CHECK(b.tp_tiers[2].exit_active);
        const auto open = e.ledger->list_open_orders();
        REQUIRE(open.size() == 1);
        CHECK(open[0].status == core::OrderStatus::Submitted);
        CHECK(e.mock->place_calls == 1);  // nor a chase
    }
    // paper accounts keep the pre-fix behaviour: a Yahoo print stays trigger-grade there
    Env paper(BrokerType::Paper, now, true);
    const feeds::Quote pq = factory_yahoo_quote("SMH", "108", now, 300'000, true);
    CHECK(engine::us_rth_trigger_ok(*paper.ctx, pq, paper.ctx->session()));
    CHECK(engine::us_trigger_grade(*paper.ctx, pq, paper.ctx->session()));
}
}  // namespace m5fix_p1e
// <<< M5-Fix P1-E

namespace {
using namespace m5fix_broker;

TEST_CASE("M5-Fix P1-E: Yahoo print staleness - opt-in 60 s rule on the injected clock, paper market data unchanged") {
    const std::int64_t now = ny("2026-12-08", 11);
    m3test::MockHttp http;
    core::ManualClock clock(now, 1'000'000);
    feeds::YahooClient y(http, core::Market::US, clock);
    CHECK(y.print_stale_after_ms() == 0);  // default (paper): a fresh Yahoo answer is never stale
    const auto fetch = [&](const std::string& sym, std::int64_t age_ms) {
        http.on("/v8/finance/chart/" + sym, 200, yahoo_chart_json("108", (now - age_ms) / 1000, now / 1000));
        const auto r = y.fetch_quote(sym, {}, feeds::market_date_of(core::Market::US, now));
        REQUIRE(r.has_value());
        return r->quote;
    };
    CHECK_FALSE(fetch("AAA", 3'600'000).is_stale);
    y.set_print_stale_after_ms(broker::kUsSnapshotFreshMs);
    CHECK_FALSE(fetch("BBB", 60'000).is_stale);  // exactly 60 s: still fresh
    CHECK(fetch("CCC", 61'000).is_stale);
    // the live wiring: BrokerFactory turns the rule on for the live US market data only
    market::TwseCalendarRegistry cal;
    market::QuoteBoard board;
    broker::BrokerFactory f(broker::BrokerFactoryConfig{}, clock, cal, http, board);
    CHECK(f.market_data(false, core::Market::US).yahoo().print_stale_after_ms() == broker::kUsSnapshotFreshMs);
    CHECK(f.market_data(true, core::Market::US).yahoo().print_stale_after_ms() == 0);
    CHECK(f.market_data(false, core::Market::TW).yahoo().print_stale_after_ms() == 0);
    // the pure rule: no print time (ts 0) is never judged by age
    feeds::Quote q;
    feeds::YahooClient::mark_stale_print(q, now, 60'000);
    CHECK_FALSE(q.is_stale);
}

TEST_CASE("M5-Fix P2-7: an adapter keeps its OWN stream when the shared board already holds the other tier's newer print") {
    SidecarRig r;
    broker::ShioajiTWBroker tw(r.tw_deps(), r.creds);
    broker::ShioajiUSBroker us(r.us_deps(), r.creds);
    REQUIRE(tw.connect().connected);
    REQUIRE(us.connect().connected);
    std::atomic<int> notified{0};
    const market::QuoteBoard::ListenerGuard listener(r.board, [&notified](const core::Symbol&, core::OrderLot) { ++notified; });
    // the other tier's adapter (live and sim share ONE board) already put updates stamped an hour ahead on the board
    const std::int64_t ahead = r.clock.now_utc_ms() + 3'600'000;
    REQUIRE(push_tick(r.board, "2330", "999", ahead));
    REQUIRE(push_tick(r.board, "AAPL", "999", ahead));
    REQUIRE(r.board.apply_bidask(core::Symbol("2317"), core::OrderLot::IntradayOdd, book_update("300", "301", ahead)));
    const int heard = notified.load();
    const auto rejected = r.board.rejected_out_of_order();
    r.inject(obj({{"fault", "push_tick"}, {"session_id", tw.session_id()}, {"code", "2330"}, {"close", "2261"}}));
    r.inject(obj({{"fault", "push_tick"}, {"session_id", us.session_id()}, {"region", "US"}, {"code", "AAPL"}, {"close", "191.5"}}));
    r.inject(obj({{"fault", "push_bidask"}, {"session_id", tw.session_id()}, {"code", "2317"}, {"intraday_odd", true}}));
    // our own ticks / book reach our own caches (pre-fix: dropped because the shared board answered "older")
    const auto cached = [](broker::IBroker& b, const char* sym, const char* price) {
        return m3test::wait_for([&] {
            const auto q = b.get_cached_quote_with_age(sym).first;
            return q && q->price == px(price);
        });
    };
    CHECK(cached(tw, "2330", "2261"));
    CHECK(cached(us, "AAPL", "191.5"));
    CHECK(m3test::wait_for([&] {
        const auto o = tw.get_odd_lot_quote("2317");
        return o && o->bid1 == px("211");
    }));
    // ... while the board keeps the newer updates and its listeners never heard of the older ones
    CHECK(r.board.rejected_out_of_order() == rejected + 3);
    CHECK(notified.load() == heard);
    CHECK(r.board.snapshot(core::Symbol("2330"), core::OrderLot::Common)->last == px("999"));
    CHECK(r.board.snapshot(core::Symbol("AAPL"), core::OrderLot::Common)->last == px("999"));
    CHECK(r.board.snapshot(core::Symbol("2317"), core::OrderLot::IntradayOdd)->bids[0].price == px("300"));
    const auto tq = tw.get_cached_quote_with_age("2330").first;
    REQUIRE(tq.has_value());
    CHECK(tq->origin == feeds::QuoteOrigin::StreamTick);
    CHECK(tq->rth_session_ready);
    CHECK(tw.get_quote("2330").price == px("2261"));   // served from the adapter's stream cache
    CHECK(tw.quote_liveness("2330")->stream_alive);    // our own stream counts as alive
    const auto uq = us.get_cached_quote_with_age("AAPL").first;
    REQUIRE(uq.has_value());
    CHECK(uq->origin == feeds::QuoteOrigin::StreamTick);
    CHECK(uq->source == feeds::QuoteSource::ShioajiUs);
    CHECK(feeds::quote_trigger_grade(*uq));
}

TEST_CASE("M5-Fix P2-10: sanitize_utf8 turns Windows ANSI (CP950) OS text into valid UTF-8 that strict JSON accepts") {
    // "無法連線" in CP950 (Big5): what std::error_code::message() returns on a zh-TW Windows
    const std::string cp950 = "sidecar connection lost: \xB5\x4C\xAA\x6B\xB3\x73\xBD\x75 (10054)";
    REQUIRE_FALSE(core::text::valid_utf8(cp950));
    CHECK_THROWS(storage::codec::dump_json(storage::codec::Json(cp950)));  // what left a PendingSubmit row behind
    const std::string clean = core::text::sanitize_utf8(cp950);
    CHECK(core::text::valid_utf8(clean));
    CHECK(clean.rfind("sidecar connection lost: ", 0) == 0);
    CHECK(clean.find(" (10054)") != std::string::npos);
    CHECK_NOTHROW(storage::codec::dump_json(storage::codec::Json("永豐下單逾時或連線異常：" + clean)));
    // valid text passes unchanged; each ill-formed byte becomes U+FFFD; never throws
    const std::string fffd = "\xEF\xBF\xBD";
    CHECK(core::text::sanitize_utf8("永豐連線中斷事件 OK") == "永豐連線中斷事件 OK");
    CHECK(core::text::sanitize_utf8("").empty());
    CHECK(core::text::sanitize_utf8("a\xC0\xAF" "b") == "a" + fffd + fffd + "b");  // overlong '/'
    CHECK(core::text::sanitize_utf8("\xED\xA0\x80") == fffd + fffd + fffd);      // a UTF-16 surrogate
    CHECK(core::text::sanitize_utf8("\xE6\xB0") == fffd + fffd);                 // a cut 3-byte character
    CHECK(core::text::sanitize_utf8("\xFF" "x") == fffd + "x");
}

TEST_CASE("M5-Fix P2-10: a sidecar connect failure carries the OS error text as valid UTF-8") {
    broker::SidecarRpc rpc;
    broker::SidecarEndpoint ep;
#if defined(_WIN32)
    ep.host = "127.0.0.1";
    ep.port = 1;  // nothing listens there: refused (a localized system message on a non-English Windows)
#else
    ep.unix_socket = true;
    ep.path = (std::filesystem::temp_directory_path() / "gt_m5fix_broker_no_such.sock").string();
#endif
    const auto r = rpc.connect(ep, "m5fix-broker-test", 3'000);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().rfind("cannot connect to the sidecar: ", 0) == 0);
    CHECK(core::text::valid_utf8(r.error()));
    CHECK_NOTHROW(storage::codec::dump_json(storage::codec::Json(r.error())));
}

TEST_CASE("M5-Fix P2-10: a long CJK sdk_event text is cut on a code point (Python [:140]) - the status stays valid UTF-8") {
    ProbeRig r;
    std::string info, first140;
    for (int i = 0; i < 60; ++i) info += "連線中斷";  // 240 code points, 720 bytes: byte 140 falls inside a character
    for (int i = 0; i < 35; ++i) first140 += "連線中斷";
    r.probe.deliver("evt.session", obj({{"kind", "sdk_event"}, {"event_code", "1"}, {"resp_code", "0"}, {"info", info},
                                        {"event", "Session down"}}));
    const auto st = r.probe.get_status();
    REQUIRE(st.degraded);
    CHECK(core::text::valid_utf8(st.message));
    CHECK(st.message.find("(code=1): " + first140) != std::string::npos);
    CHECK(st.message.find(first140 + "連") == std::string::npos);  // exactly 140 code points, like Python
    CHECK_NOTHROW(storage::codec::dump_json(storage::codec::Json(st.message)));
}

TEST_CASE("M5-Fix P2-12: a sync answered by an UNHEALTHY broker is not remembered - the same plan is pushed once healthy") {
    Env e(BrokerType::ShioajiLive, ny("2026-12-08", 11), false);
    e.mock->healthy = false;  // degraded but still logged in: it recovers WITHOUT a re-login (no epoch move)
    (void)engine::apply_subscriptions(*e.ctx, engine::plan_subscriptions(*e.ctx, {"AAPL", "MSFT"}));
    CHECK(e.mock->sub_calls.size() == 1);  // the desired set still reaches the adapter (it re-subscribes on reconnect)
    CHECK(e.ctx->runtime().last_subscriptions.empty());
    CHECK_FALSE(e.saw("subscriptions_synced"));
    e.mock->healthy = true;
    const auto again = engine::plan_subscriptions(*e.ctx, {"AAPL", "MSFT"});
    REQUIRE(engine::subscription_apply_needed(*e.ctx, again));  // pre-fix: false - those streams stayed dead
    CHECK(engine::apply_subscriptions(*e.ctx, again) == 2);
    CHECK(e.mock->sub_calls.size() == 2);
    CHECK(e.ctx->runtime().last_subscriptions == std::vector<std::string>{"AAPL", "MSFT"});
    CHECK(e.saw("subscriptions_synced"));
    CHECK_FALSE(engine::subscription_apply_needed(*e.ctx, engine::plan_subscriptions(*e.ctx, {"AAPL", "MSFT"})));
}

TEST_CASE("M5-Fix P2-12: a failed single subscribe / an unhealthy adapter is retried - epoch moved, plan not remembered") {
    SidecarRig r;
    {
        broker::ShioajiTWBroker tw(r.tw_deps(), r.creds);
        REQUIRE(tw.connect().connected);
        const auto ep = tw.subscription_epoch();
        (void)tw.sync_subscriptions({"2330", "9999"}, {}, {});  // 9999: unknown contract, its subscribe fails
        CHECK(tw.subscription_epoch() > ep);
        CHECK(tw.subscribed_common().count("9999") == 0);
    }
    auto us = std::make_shared<broker::ShioajiUSBroker>(r.us_deps(), r.creds);
    REQUIRE(us->connect().connected);
    std::uint64_t ep = us->subscription_epoch();
    CHECK(us->sync_subscriptions({"AAPL", "ZZZZ"}, {}, {}) == 1);  // ZZZZ: unknown contract
    CHECK(us->subscription_epoch() > ep);
    ep = us->subscription_epoch();
    CHECK(us->sync_subscriptions({"AAPL"}, {}, {}) == 1);
    CHECK(us->subscription_epoch() == ep);  // everything applied: no retry signal
    // the engine never remembers the incomplete plan (pre-fix: remembered -> ZZZZ never retried)
    Env e(BrokerType::ShioajiSim, ny("2026-12-08", 11), false);
    e.mock = nullptr;
    e.broker = us;
    e.rebuild();
    (void)engine::apply_subscriptions(*e.ctx, engine::plan_subscriptions(*e.ctx, {"AAPL", "ZZZZ"}));
    CHECK(e.ctx->runtime().last_subscriptions.empty());
    CHECK(engine::subscription_apply_needed(*e.ctx, engine::plan_subscriptions(*e.ctx, {"AAPL", "ZZZZ"})));
    CHECK(engine::apply_subscriptions(*e.ctx, engine::plan_subscriptions(*e.ctx, {"AAPL", "TSLA"})) == 2);
    CHECK(e.ctx->runtime().last_subscriptions == std::vector<std::string>{"AAPL", "TSLA"});
    // the session drops: the adapter answers early (nothing subscribed) - not remembered, applied after the reconnect
    r.inject(obj({{"fault", "session_down"}, {"session_id", us->session_id()}}));
    REQUIRE(m3test::wait_for([&] { return !us->is_healthy(); }));
    const auto more = engine::plan_subscriptions(*e.ctx, {"AAPL", "TSLA", "SMH"});
    ep = us->subscription_epoch();
    (void)engine::apply_subscriptions(*e.ctx, more);
    CHECK(us->subscription_epoch() > ep);
    CHECK(e.ctx->runtime().last_subscriptions == std::vector<std::string>{"AAPL", "TSLA"});
    REQUIRE(us->ensure_connected());
    REQUIRE(engine::subscription_apply_needed(*e.ctx, more));
    CHECK(engine::apply_subscriptions(*e.ctx, more) == 3);
    CHECK(e.ctx->runtime().last_subscriptions == std::vector<std::string>{"AAPL", "TSLA", "SMH"});
    CHECK_FALSE(engine::subscription_apply_needed(*e.ctx, engine::plan_subscriptions(*e.ctx, {"AAPL", "TSLA", "SMH"})));
}

TEST_CASE("M6-Fix P1-E: fresh Yahoo fallback on held live US bot tracks untradable and alerts after 5 min") {
    const std::int64_t now = ny("2026-12-08", 11);
    Env e(BrokerType::ShioajiLive, now, false);
    const auto bot = holding_bot(e, "SMH", 30, "100", "120");
    const feeds::Quote y1 = factory_yahoo_quote("SMH", "118", now, 5'000);
    REQUIRE_FALSE(y1.is_stale);
    serve_quote(e, y1);
    CHECK_FALSE(has_event(engine::evaluate_bot(*e.ctx, *e.gw, bot.id), "quote_untradable_alert"));
    CHECK(e.ctx->runtime().untradable_since_mono.count(bot.id) == 1);  // pre-fix: erased!
    e.clock.advance_ms(301'000);  // > 5 minutes stuck on fresh Yahoo fallback
    const feeds::Quote y2 = factory_yahoo_quote("SMH", "118", e.clock.now_utc_ms(), 5'000);
    REQUIRE_FALSE(y2.is_stale);
    serve_quote(e, y2);
    CHECK(has_event(engine::evaluate_bot(*e.ctx, *e.gw, bot.id), "quote_untradable_alert"));
    set_quote(e, "SMH", "118");  // real ShioajiUs stream recovers -> timer cleared
    (void)engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
    CHECK(e.ctx->runtime().untradable_since_mono.count(bot.id) == 0);
}

TEST_CASE("M6-Fix P1-3: SidecarProcess auto-creates missing parent log directory before spawn") {
    const auto root = std::filesystem::temp_directory_path() /
                      ("gt_m6_logs_dir_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto nested_log = root / "missing_parent" / "logs" / "sidecar_sim.log";
    REQUIRE_FALSE(std::filesystem::exists(nested_log.parent_path()));
    broker::SidecarConfig cfg = m3test::sim_config();
    cfg.log_path = nested_log;
    broker::SidecarProcess proc(cfg);
    const auto ep = proc.start();
    REQUIRE_MESSAGE(ep.has_value(), (ep ? std::string() : ep.error()));
    CHECK(std::filesystem::is_directory(nested_log.parent_path()));
    CHECK(std::filesystem::exists(nested_log));
    proc.stop();
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

}  // namespace
