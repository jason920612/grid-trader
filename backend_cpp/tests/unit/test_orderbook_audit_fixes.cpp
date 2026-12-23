// Bank-grade audit regressions for P1-01..P1-05, P2-01, P2-03, P2-04, P3-01.
#include "doctest_include.hpp"
#include "m2_http_client.hpp"
#include "m3_env.hpp"
#include "m3_mock_http.hpp"
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"

#include "api/app_server.hpp"
#include "api/market_book_hub.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "engine/bot_rules.hpp"
#include "engine/comp_exec.hpp"
#include "engine/order_guards.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

using namespace gt;
using namespace gt::broker;
using Json = nlohmann::json;

namespace {

core::Px px(const char* s) { return core::parse_px(s).value(); }

FeedJson obj(std::initializer_list<std::pair<const char*, FeedJson>> kv) {
    FeedJson j = FeedJson::object();
    for (const auto& [k, v] : kv) j[k] = v;
    return j;
}

std::string yahoo_chart_json(const char* price, std::int64_t rmt_sec, std::int64_t bar_sec) {
    return std::string("{\"chart\":{\"result\":[{\"meta\":{\"regularMarketPrice\":") + price +
           ",\"regularMarketTime\":" + std::to_string(rmt_sec) + "},\"timestamp\":[" +
           std::to_string(bar_sec - 86'400) + "," + std::to_string(bar_sec) +
           "],\"indicators\":{\"quote\":[{\"open\":[" + price + "," + price + "],\"high\":[" + price + "," + price +
           "],\"low\":[" + price + "," + price + "],\"close\":[" + price + "," + price + "],\"volume\":[100,100]}]}}]}}";
}

}  // namespace

TEST_SUITE("orderbook_audit_fixes") {
    TEST_CASE("D12-F3 US gap checks require live quotes, a 15-minute ceiling and 8 percent agreement") {
        m4a::Env e(core::BrokerType::ShioajiLive, m4a::ny("2026-12-15", 11), false);
        const auto now = e.clock.now_utc_ms();
        auto q = m4b::live_quote("META", "69", core::Market::US, true, now - 120'000);
        q.prev_close = px("100");
        q.is_stale = true;
        e.mock->full_quotes[q.symbol] = q;
        auto& snap = e.mock->snapshot_quotes[q.symbol];
        snap = q;
        snap.origin = feeds::QuoteOrigin::Snapshot;
        snap.price = px("75");  // 69 is exactly 8% below 75.
        snap.ts_utc_ms = now - 90'000;
        e.mock->liveness_override = broker::QuoteLiveness{true, 500, true, ""};
        engine::GuardRequest req{q.symbol, core::Action::Sell, core::Shares::of(1), storage::OrderKind::Mkt,
                                 storage::TifType::Day, {}, false};
        const auto check = [&] { engine::check_order_guards(*e.ctx, req, e.settings, e.ctx->session()); };
        CHECK_NOTHROW(check());
        CHECK(e.mock->verify_snapshot_calls == 1);
        snap.price = px("75.01");
        CHECK_THROWS_AS(check(), engine::GateBlocked);
        snap.price = q.price;
        snap.ts_utc_ms = q.ts_utc_ms;
        CHECK_THROWS_AS(check(), engine::GateBlocked);
        snap.ts_utc_ms = now - 900'001;
        CHECK_THROWS_AS(check(), engine::GateBlocked);
        snap.ts_utc_ms = now - 60'001;
        e.mock->on_snapshot_call = [&] { e.mock->liveness_override.reset(); };
        CHECK_THROWS_AS(check(), engine::GateBlocked);
        e.mock->on_snapshot_call = {};
        e.mock->liveness_override = broker::QuoteLiveness{true, 500, true, ""};
        snap.display_only = true;
        CHECK_THROWS_AS(check(), engine::GateBlocked);
        snap.display_only = false;
        req.order_type = storage::OrderKind::Lmt;
        req.limit_price = px("68");
        CHECK_NOTHROW(check());
        snap.ts_utc_ms = q.ts_utc_ms;
        CHECK_THROWS_AS(check(), engine::GateBlocked);
        snap.ts_utc_ms += 1000;
        CHECK_NOTHROW(check());
        snap.is_halted = true;
        CHECK_THROWS_AS(check(), engine::GateBlocked);
        snap.is_halted = false;
        e.mock->liveness_override = broker::QuoteLiveness{false, std::nullopt, false, ""};
        CHECK_THROWS_AS(check(), engine::GateBlocked);
    }

    TEST_CASE("P1-01: ShioajiUSBroker concurrent get_quote + snapshot_book_hint + prefetch_quotes is thread-safe") {
        m3test::MockHttp http;
        core::SystemClock clock;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        SessionPool pool;
        feeds::MarketDataProvider md_us{feeds::MdpOptions{core::Market::US, 60'000, true, false}, http, clock, cal};
        auto sup = std::make_shared<SidecarSupervisor>(m3test::sim_supervisor(400), clock);
        REQUIRE(sup->start().has_value());
        ShioajiCredentials creds{"FAKE-KEY-P101", "FAKE-SECRET-P101", "", "", "", true};
        ShioajiUSBroker us(ShioajiDeps{sup, md_us, board, clock, cal, pool}, creds);
        REQUIRE(us.connect().connected);

        std::atomic<bool> ok{true};
        std::vector<std::thread> workers;
        const std::vector<std::string> syms{"AAPL", "SMH", "TSLA"};
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&, t] {
                for (int i = 0; i < 20; ++i) {
                    const std::string& s = syms[static_cast<std::size_t>((t + i) % 3)];
                    const auto q = us.get_quote(s);
                    if (!q.price.is_positive()) ok.store(false);
                    (void)us.snapshot_book_hint(s);
                    if (t == 0 && (i % 5 == 0)) us.prefetch_quotes(syms);
                }
            });
        }
        for (auto& w : workers) w.join();
        CHECK(ok.load());
    }

    TEST_CASE("P1-02: Yahoo cache re-checks 60s staleness + future ts, clear_broker_quotes evicts, live US refuses Yahoo") {
        const std::int64_t t0 = m4a::ny("2026-12-08", 11);
        m3test::MockHttp http;
        core::ManualClock clk(t0, 1'000'000);
        market::TwseCalendarRegistry cal;
        feeds::MarketDataProvider md{feeds::MdpOptions{core::Market::US, 60'000, true, false}, http, clk, cal};
        md.yahoo().set_print_stale_after_ms(kUsSnapshotFreshMs);

        // Fetch Yahoo quote at age 55 s (fresh at fetch time)
        http.on("/v8/finance/chart/NVDA", 200, yahoo_chart_json("135.50", (t0 - 55'000) / 1000, t0 / 1000));
        const feeds::Quote q1 = md.get_raw_quote_no_override("NVDA");
        REQUIRE(q1.source == feeds::QuoteSource::Yahoo);
        CHECK_FALSE(q1.is_stale);

        // 10 s later: still inside 60 s quote_cache_ TTL, print is now 65 s old -> MUST be marked stale on cache hit!
        clk.advance_ms(10'000);
        const feeds::Quote q2 = md.get_raw_quote_no_override("NVDA");
        CHECK(q2.source == feeds::QuoteSource::Yahoo);
        CHECK(q2.is_stale);

        // Future timestamp in YahooClient::mark_stale_print -> stale
        feeds::Quote qfut;
        qfut.ts_utc_ms = clk.now_utc_ms() + 120'000;
        feeds::YahooClient::mark_stale_print(qfut, clk.now_utc_ms(), 60'000);
        CHECK(qfut.is_stale);

        // clear_broker_quotes evicts ShioajiUs from quote_cache_ and marks last_live_ stale
        feeds::Quote live_q;
        live_q.symbol = "AAPL";
        live_q.price = px("195.00");
        live_q.source = feeds::QuoteSource::ShioajiUs;
        live_q.ts_utc_ms = clk.now_utc_ms();
        live_q.rth_session_ready = true;
        live_q.origin = feeds::QuoteOrigin::Snapshot;
        md.put_live_quote(live_q);
        CHECK_FALSE(md.get_raw_quote_no_override("AAPL").is_stale);
        md.clear_broker_quotes(feeds::QuoteSource::ShioajiUs);
        const auto after_clear = md.cached_raw_quote_with_age("AAPL");
        REQUIRE(after_clear.has_value());
        CHECK(after_clear->first.is_stale);

        // Live US quote_tradable / quote_exit_tradable / comp_exec / order_guards refuse fresh 10 s Yahoo quote
        m4b::Env e(core::BrokerType::ShioajiLive, t0, false);
        const auto sess = e.ctx->session();
        REQUIRE(sess.is_rth);
        feeds::Quote fresh_yahoo;
        fresh_yahoo.symbol = "SMH";
        fresh_yahoo.price = px("120.00");
        fresh_yahoo.prev_close = px("110.00");
        fresh_yahoo.source = feeds::QuoteSource::Yahoo;
        fresh_yahoo.origin = feeds::QuoteOrigin::Snapshot;
        fresh_yahoo.rth_session_ready = true;
        fresh_yahoo.is_stale = false;
        fresh_yahoo.ts_utc_ms = t0 - 10'000;
        CHECK_FALSE(engine::quote_tradable(*e.ctx, fresh_yahoo, true));
        CHECK_FALSE(engine::quote_exit_tradable(*e.ctx, fresh_yahoo, sess));

        // Queued trailing-stop comp MUST NOT be cancelled/expired by a high Yahoo fallback price!
        auto bot = m4b::holding_bot(e, "SMH", 10, "100", "120");
        storage::QueuedCompensationOrder comp;
        comp.id = "comp-p102-trail";
        comp.source = storage::CompSource::Bot;
        comp.bot_id = bot.id;
        comp.symbol = "SMH";
        comp.action = core::Action::Sell;
        comp.leg_type = storage::LegType::TpTier;
        comp.leg_index = 3;
        comp.quantity = core::Shares::of(10);
        comp.original_trigger_price = px("108");
        comp.is_trailing_stop = true;
        comp.status = core::CompStatus::Queued;
        comp.created_at = e.ctx->now_iso();
        e.ctx->db().save_compensation_order(comp, e.ctx->now_iso());
        e.mock->full_quotes["SMH"] = fresh_yahoo;
        (void)engine::process_compensation_queue(*e.ctx, *e.gw);
        const auto still_queued = e.ctx->db().get_compensation_order("comp-p102-trail");
        REQUIRE(still_queued.has_value());
        CHECK(still_queued->status == core::CompStatus::Queued);
        CHECK(e.mock->place_calls == 0);

        // order_guards refuses live US MKT SELL on Yahoo quote
        storage::OrderRecord mkt_sell = m4a::draft("SMH", core::Action::Sell, 5, nullptr, storage::OrderKind::Mkt);
        const auto res = m4a::submit(e, mkt_sell);
        CHECK(res.block_code == engine::BlockCode::BrokerUnhealthy);
        CHECK(e.mock->place_calls == 0);
    }

    TEST_CASE("P1-03 & P2-04: Zero-vol reject, US single-tick >8% spike confirmation, TW band, QuoteBoard & order_guards") {
        // 1) QuoteBoard rejects close <= 0 and future ts > max_ts_utc_ms
        market::QuoteBoard qb;
        market::TickUpdate zero_px;
        zero_px.close = core::Px{};
        zero_px.simtrade = false;
        zero_px.ts_utc_ms = 1'000;
        CHECK_FALSE(qb.apply_tick(core::Symbol("SMH"), core::OrderLot::Common, zero_px));
        market::TickUpdate fut_px;
        fut_px.close = px("100");
        fut_px.simtrade = false;
        fut_px.ts_utc_ms = 200'000;
        CHECK_FALSE(qb.apply_tick(core::Symbol("SMH"), core::OrderLot::Common, fut_px, 100'000));

        // 2) Live ShioajiUSBroker & ShioajiTWBroker spike, zero-volume, band & future-ts defenses
        m3test::MockHttp http;
        core::SystemClock clock;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        SessionPool pool;
        feeds::MarketDataProvider md_tw{feeds::MdpOptions{core::Market::TW, 60'000, true, false}, http, clock, cal};
        feeds::MarketDataProvider md_us{feeds::MdpOptions{core::Market::US, 60'000, true, false}, http, clock, cal};
        auto sup = std::make_shared<SidecarSupervisor>(m3test::sim_supervisor(400), clock);
        REQUIRE(sup->start().has_value());
        ShioajiCredentials creds{"FAKE-KEY-P103", "FAKE-SECRET-P103", "", "", "", true};
        ShioajiTWBroker tw(ShioajiDeps{sup, md_tw, board, clock, cal, pool}, creds);
        ShioajiUSBroker us(ShioajiDeps{sup, md_us, board, clock, cal, pool}, creds);
        REQUIRE(tw.connect().connected);
        REQUIRE(us.connect().connected);
        const std::string sid = us.session_id();
        const std::int64_t now = clock.now_utc_ms();
        const auto iso = [](std::int64_t ms) { return core::format_iso_utc(ms); };

        // Seed valid US tick @ 450.00 (vol=100)
        REQUIRE(sup->call("fake.inject",
                          obj({{"fault", "push_tick"}, {"session_id", sid}, {"region", "US"}, {"code", "SMH"},
                               {"simtrade", false},
                               {"raw_tick", obj({{"close", "450.00"}, {"open", "449.00"}, {"volume", 100},
                                                 {"session", "Regular"}, {"datetime", iso(now - 5'000)}})}}))
                    .has_value());
        REQUIRE(m3test::wait_for([&] {
            const auto s = board.snapshot(core::Symbol("SMH"), core::OrderLot::Common);
            return s && s->last == px("450.00");
        }, 5'000));

        // Zero-volume regular US tick @ 390.00 -> dropped!
        REQUIRE(sup->call("fake.inject",
                          obj({{"fault", "push_tick"}, {"session_id", sid}, {"region", "US"}, {"code", "SMH"},
                               {"simtrade", false},
                               {"raw_tick", obj({{"close", "390.00"}, {"open", "449.00"}, {"volume", 0},
                                                 {"session", "Regular"}, {"datetime", iso(now - 4'000)}})}}))
                    .has_value());
        // Future-timestamp US tick (+10 min) -> dropped (never locks stream)!
        REQUIRE(sup->call("fake.inject",
                          obj({{"fault", "push_tick"}, {"session_id", sid}, {"region", "US"}, {"code", "SMH"},
                               {"simtrade", false},
                               {"raw_tick", obj({{"close", "455.00"}, {"open", "449.00"}, {"volume", 100},
                                                 {"session", "Regular"}, {"datetime", iso(now + 600'000)}})}}))
                    .has_value());
        // Single-tick extreme downward spike (-15.5% @ 380.00, vol=100) -> held pending 2nd confirmation!
        REQUIRE(sup->call("fake.inject",
                          obj({{"fault", "push_tick"}, {"session_id", sid}, {"region", "US"}, {"code", "SMH"},
                               {"simtrade", false},
                               {"raw_tick", obj({{"close", "380.00"}, {"open", "449.00"}, {"volume", 100},
                                                 {"session", "Regular"}, {"datetime", iso(now - 3'000)}})}}))
                    .has_value());
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(board.snapshot(core::Symbol("SMH"), core::OrderLot::Common)->last == px("450.00"));
        CHECK(us.get_cached_quote("SMH")->price == px("450.00"));

        // 2nd consecutive same-side print @ 381.00 confirms a real move!
        REQUIRE(sup->call("fake.inject",
                          obj({{"fault", "push_tick"}, {"session_id", sid}, {"region", "US"}, {"code", "SMH"},
                               {"simtrade", false},
                               {"raw_tick", obj({{"close", "381.00"}, {"open", "449.00"}, {"volume", 100},
                                                 {"session", "Regular"}, {"datetime", iso(now - 2'000)}})}}))
                    .has_value());
        REQUIRE(m3test::wait_for([&] {
            const auto s = board.snapshot(core::Symbol("SMH"), core::OrderLot::Common);
            return s && s->last == px("381.00");
        }, 5'000));

        // TW: load fresh contract 2330 ([2035, 2485]), reject out-of-band tick (1000.00) & zero-volume tick!
        const auto [ld, lu] = tw.get_price_limits("2330");
        REQUIRE(ld.has_value());
        REQUIRE(lu.has_value());
        const std::string tpe_now = core::format_iso_utc(now - 2'000);
        REQUIRE(sup->call("fake.inject",
                          obj({{"fault", "push_tick"}, {"session_id", sid}, {"code", "2330"}, {"simtrade", false},
                               {"raw_tick", obj({{"close", "1000.00"}, {"open", "2260.00"}, {"volume", 5},
                                                 {"datetime", tpe_now}})}}))
                    .has_value());
        REQUIRE(sup->call("fake.inject",
                          obj({{"fault", "push_tick"}, {"session_id", sid}, {"code", "2330"}, {"simtrade", false},
                               {"raw_tick", obj({{"close", "2265.00"}, {"open", "2260.00"}, {"volume", 0},
                                                 {"datetime", tpe_now}})}}))
                    .has_value());
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK_FALSE(board.snapshot(core::Symbol("2330"), core::OrderLot::Common).has_value());

        // 3) order_guards: independent BBO breaks circular ±25% collar AND blocks spiked MKT SELL!
        m4b::Env e(core::BrokerType::ShioajiLive, m4a::ny("2026-12-08", 11), false);
        e.set_cash(m4a::money("50000"));
        feeds::Quote spiked = m4b::live_quote("NVDA", "150.00", core::Market::US);
        spiked.prev_close = px("200.00");
        spiked.ts_utc_ms = e.clock.now_utc_ms();
        e.mock->full_quotes["NVDA"] = spiked;
        e.mock->best_bid_asks["NVDA"] = broker::BestBidAsk{px("199.90"), px("200.10"), 500};
        // Corrupted tick @ 150 vs live BBO @ 200 -> MKT SELL MUST be blocked!
        const auto mkt_res = m4a::submit(e, m4a::draft("NVDA", core::Action::Sell, 5, nullptr, storage::OrderKind::Mkt));
        CHECK(mkt_res.block_code == engine::BlockCode::PriceBand);
        // LMT SELL @ 140 (>25% below live BBO 200, even though within 25% of corrupted tick 150) -> MUST be blocked!
        const auto lmt_res = m4a::submit(e, m4a::draft("NVDA", core::Action::Sell, 5, "140.00", storage::OrderKind::Lmt));
        CHECK(lmt_res.block_code == engine::BlockCode::PriceBand);
        CHECK(e.mock->place_calls == 0);

        // 4) REG-P1-01: Unfocused US holding (NO live BBO) during real -22% MKT / -27% LMT earnings crash vs fake spike!
        e.mock->best_bid_asks.clear();
        for (const char* sym : {"META", "UNH"}) {
            storage::ManualPosition mp;
            mp.symbol = sym;
            mp.shares = core::Shares::of(10);
            mp.avg_cost = px("100.00");
            mp.total_cost_basis = core::notional(mp.avg_cost, mp.shares);
            (void)e.ledger->save_manual_position(mp, e.ctx->now_iso());
        }
        feeds::Quote crash22 = m4b::live_quote("META", "78.00", core::Market::US);
        crash22.prev_close = px("100.00");
        crash22.ts_utc_ms = e.clock.now_utc_ms();
        e.mock->full_quotes["META"] = crash22;
        // 4a) Fake spike: independent snapshot still at $100 -> MKT SELL blocked!
        feeds::Quote snap100 = crash22;
        snap100.price = px("100.00");
        snap100.origin = feeds::QuoteOrigin::Snapshot;
        e.mock->snapshot_quotes["META"] = snap100;
        CHECK(m4a::submit(e, m4a::draft("META", core::Action::Sell, 5, nullptr, storage::OrderKind::Mkt)).block_code ==
              engine::BlockCode::PriceBand);
        CHECK(e.mock->verify_snapshot_calls >= 1);
        CHECK(e.mock->place_calls == 0);
        // 4b) Real -22% earnings crash: independent snapshot confirms $78.00 -> MKT SELL stop-loss MUST PASS!
        feeds::Quote snap78 = crash22;
        snap78.origin = feeds::QuoteOrigin::Snapshot;
        e.mock->snapshot_quotes["META"] = snap78;
        const auto real_mkt = m4a::submit(e, m4a::draft("META", core::Action::Sell, 5, nullptr, storage::OrderKind::Mkt));
        CHECK_FALSE(real_mkt.block_code.has_value());
        CHECK(e.mock->place_calls == 1);
        // 4c) Real -27% earnings crash: independent snapshot confirms $73.00 -> protective LMT SELL @ $72.50 MUST PASS!
        feeds::Quote crash27 = m4b::live_quote("UNH", "73.00", core::Market::US);
        crash27.prev_close = px("100.00");
        crash27.ts_utc_ms = e.clock.now_utc_ms();
        e.mock->full_quotes["UNH"] = crash27;
        feeds::Quote snap73 = crash27;
        snap73.origin = feeds::QuoteOrigin::Snapshot;
        e.mock->snapshot_quotes["UNH"] = snap73;
        const auto real_lmt = m4a::submit(e, m4a::draft("UNH", core::Action::Sell, 5, "72.50", storage::OrderKind::Lmt));
        CHECK_FALSE(real_lmt.block_code.has_value());
        CHECK(e.mock->place_calls == 2);
        // 4d) Fake -27% spike: independent snapshot still $100 -> LMT SELL @ $72.50 MUST be blocked!
        e.mock->snapshot_quotes["UNH"] = snap100;
        CHECK(m4a::submit(e, m4a::draft("UNH", core::Action::Sell, 5, "72.50", storage::OrderKind::Lmt)).block_code ==
              engine::BlockCode::PriceBand);
        CHECK(e.mock->place_calls == 2);

        // 5) REG-P2-02: First tick on AAPL (prev_q == nullptr) jumping +25% above tick.open is held pending 2nd print!
        REQUIRE(sup->call("fake.inject",
                          obj({{"fault", "push_tick"}, {"session_id", sid}, {"region", "US"}, {"code", "AAPL"},
                               {"simtrade", false},
                               {"raw_tick", obj({{"close", "240.00"}, {"open", "190.00"}, {"volume", 100},
                                                 {"session", "Regular"}, {"datetime", iso(now - 1'000)}})}}))
                    .has_value());
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK_FALSE(board.snapshot(core::Symbol("AAPL"), core::OrderLot::Common).has_value());

        // 6) Real sidecar RPC path of verify_live_snapshot_quote (US & TW)
        const auto us_vsnap = us.verify_live_snapshot_quote("AAPL");
        REQUIRE(us_vsnap.has_value());
        CHECK(us_vsnap->origin == feeds::QuoteOrigin::Snapshot);
        CHECK(us_vsnap->source == feeds::QuoteSource::ShioajiUs);
        const auto tw_vsnap = tw.verify_live_snapshot_quote("2330");
        REQUIRE(tw_vsnap.has_value());
        CHECK(tw_vsnap->origin == feeds::QuoteOrigin::Snapshot);
        CHECK(tw_vsnap->source == feeds::QuoteSource::ShioajiTw);
    }

    TEST_CASE("P1-04: TW missing/old/future datetime never fakes typhoon open, and quote_tradable validates ShioajiTw") {
        // 1) ShioajiTWBroker::on_tick missing datetime does NOT set real_tick_after_open_day_
        m3test::MockHttp http;
        core::SystemClock clock;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        SessionPool pool;
        feeds::MarketDataProvider md_tw{feeds::MdpOptions{core::Market::TW, 60'000, true, false}, http, clock, cal};
        auto sup = std::make_shared<SidecarSupervisor>(m3test::sim_supervisor(400), clock);
        REQUIRE(sup->start().has_value());
        ShioajiCredentials creds{"FAKE-KEY-P104", "FAKE-SECRET-P104", "", "", "", true};
        ShioajiTWBroker tw(ShioajiDeps{sup, md_tw, board, clock, cal, pool}, creds);
        REQUIRE(tw.connect().connected);
        const std::string sid = tw.session_id();
        REQUIRE(sup->call("fake.inject",
                          obj({{"fault", "push_tick"}, {"session_id", sid}, {"code", "2330"}, {"simtrade", false},
                               {"raw_tick", obj({{"close", "2260.00"}, {"open", "2260.00"}, {"volume", 5}})}}))
                    .has_value());
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK_FALSE(board.snapshot(core::Symbol("2330"), core::OrderLot::Common).has_value());
        const auto ev = tw.market_open_evidence();
        REQUIRE(ev.has_value());
        CHECK_FALSE(ev->real_tick_after_open);

        // 2) quote_tradable enforces today's date, non-future, and <= 15m window on ShioajiTw
        const std::int64_t t_tw = m4a::tpe("2026-12-08", 10, 30);
        m4b::Env e(core::BrokerType::ShioajiTwLive, t_tw, false);
        auto q = m4b::live_quote("2330", "1050", core::Market::TW);
        q.ts_utc_ms = t_tw - 600'000;  // 10 min old today -> tradable (thin TW stock tolerance)
        CHECK(engine::quote_tradable(*e.ctx, q, true));
        q.ts_utc_ms = 0;  // missing ts -> Fail-Closed!
        CHECK_FALSE(engine::quote_tradable(*e.ctx, q, true));
        q.ts_utc_ms = t_tw - 16 * 60'000;  // 16 min old -> rejected
        CHECK_FALSE(engine::quote_tradable(*e.ctx, q, true));
        q.ts_utc_ms = t_tw + 120'000;  // 2 min future -> rejected
        CHECK_FALSE(engine::quote_tradable(*e.ctx, q, true));
        q.ts_utc_ms = m4a::tpe("2026-12-07", 13, 25);  // yesterday -> rejected
        CHECK_FALSE(engine::quote_tradable(*e.ctx, q, true));
    }

    TEST_CASE("P1-05 & P2-03: Paper cannot steal live focus, override blocks book, focus move emits WS frame, odd-lot no common fallback") {
        // 1) MarketBookHub odd-lot never falls back to common-lot snapshot hint (P2-03)
        api::MarketBookHub hub(20);
        broker::LiveBookEvent common_hint;
        common_hint.symbol = "2330";
        common_hint.intraday_odd = false;
        common_hint.depth_levels = 1;
        common_hint.source = "snapshot";
        common_hint.bids = {{px("1000"), 50, 0}};
        common_hint.asks = {{px("1005"), 60, 0}};
        const auto odd_j = hub.snapshot_json(core::Market::TW, true, "2330", true, common_hint, std::nullopt, false, 1'000);
        CHECK(odd_j["bids"].empty());
        CHECK(odd_j["asks"].empty());
        const auto com_j = hub.snapshot_json(core::Market::TW, true, "2330", false, common_hint, std::nullopt, false, 1'000);
        CHECK(com_j["bids"].size() == 1U);

        // 2) AppServer: PaperTw CANNOT steal ShioajiTwLive focus; Live tab switch broadcasts orderbook_focus; override hides real book
        m4capi::TempDir data{"data_p105"};
        m4capi::TempDir dist{"dist_p105"};
        std::filesystem::create_directories(dist.path());
        std::ofstream(dist.path() / "index.html") << "<!doctype html><title>GT</title>";
        api::AppServerConfig cfg;
        cfg.host = "127.0.0.1";
        cfg.port = 0;
        cfg.data_dir = data.path();
        cfg.static_dir = dist.path();
        cfg.monitor = false;
        cfg.offline = true;
        cfg.sidecars = false;
        cfg.seed_demo = false;
        cfg.quote_push_interval_ms = 20;
        cfg.market_http = std::make_shared<m3test::MockHttp>();
        cfg.telegram_http = std::make_shared<m3test::MockHttp>();
        cfg.env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
        api::AppServer srv(cfg);
        srv.start();
        const std::uint16_t port = srv.port();

        // Live TW focuses 2330
        REQUIRE(m2test::request(port, "GET", "/api/market/orderbook/2330?lot=common",
                                {{"Host", "127.0.0.1"}, {"X-Account-Id", "shioaji_tw_live"}})
                    .status == 200);
        // Open WS
        const auto t_resp = m2test::request(port, "POST", "/api/auth/ws-ticket",
                                            {{"Host", "127.0.0.1"}, {"Content-Type", "application/json"}}, "{}");
        REQUIRE(t_resp.status == 200);
        m2test::Conn ws(port);
        ws.send(m2test::ws_handshake("/ws?ticket=" + Json::parse(t_resp.body).at("ticket").get<std::string>(),
                                     {{"Host", "127.0.0.1"}}));
        REQUIRE(ws.read_response().status == 101);
        REQUIRE(m3test::wait_for([&] { return srv.http().ws_session_count() == 1U; }, 3'000));

        // PaperTw asks for 0050 -> read-only, live_subscribed=false, MUST NOT steal 2330 live focus!
        const auto paper_resp = m2test::request(port, "GET", "/api/market/orderbook/0050?lot=common",
                                                {{"Host", "127.0.0.1"}, {"X-Account-Id", "paper_tw"}});
        REQUIRE(paper_resp.status == 200);
        CHECK_FALSE(Json::parse(paper_resp.body)["live_subscribed"].get<bool>());

        // Inject 2330 live book -> MUST still push over WS because PaperTw did not steal live focus!
        broker::LiveBookEvent bk2330;
        bk2330.symbol = "2330";
        bk2330.depth_levels = 5;
        bk2330.ts_utc_ms = 1'796'655'101'000LL;
        bk2330.source = "shioaji_tw_l2";
        bk2330.bids = {{px("1000"), 10, 0}};
        bk2330.asks = {{px("1005"), 12, 0}};
        srv.market_book_hub()->on_book(core::BrokerType::ShioajiTwLive, bk2330);
        const auto f1 = ws.ws_read(5'000);
        REQUIRE(f1.has_value());
        const Json m1 = Json::parse(f1->second);
        CHECK(m1["type"] == "orderbook");
        CHECK(m1["symbol"] == "2330");

        // Another live tab switches focus to 0050 -> broadcasts orderbook_focus immediately!
        REQUIRE(m2test::request(port, "GET", "/api/market/orderbook/0050?lot=common",
                                {{"Host", "127.0.0.1"}, {"X-Account-Id", "shioaji_tw_live"}})
                    .status == 200);
        const auto f2 = ws.ws_read(5'000);
        REQUIRE(f2.has_value());
        const Json m2 = Json::parse(f2->second);
        CHECK(m2["type"] == "orderbook_focus");
        CHECK(m2["symbol"] == "0050");

        // Paper price override disables real orderbook on that symbol
        REQUIRE(m2test::request(port, "POST", "/api/market/simulate",
                                {{"Host", "127.0.0.1"}, {"Content-Type", "application/json"}, {"X-Account-Id", "paper"}},
                                Json{{"symbol", "AAPL"}, {"price", 123.45}}.dump())
                    .status == 200);
        const auto ov_resp = m2test::request(port, "GET", "/api/market/orderbook/AAPL?lot=common",
                                             {{"Host", "127.0.0.1"}, {"X-Account-Id", "paper"}});
        REQUIRE(ov_resp.status == 200);
        const Json ov_j = Json::parse(ov_resp.body);
        CHECK(ov_j["source"] == "simulated_override");
        CHECK(ov_j["stale"].get<bool>());
        CHECK(ov_j["bids"].empty());

        srv.stop();
    }

    TEST_CASE("P2-01 & P3-01: Focus handoff avoids double-counting, respects 150 cap, US extended print & sub-$1 4dp") {
        // P3-01 pure trade parsing: sub-$1 keeps 4 dp, unknown session maps to ""
        const auto sub1 = parse_live_trade_from_tick(
            "PENNY", false, px("0.4567"), obj({{"volume", 50}, {"session", "Unknown"}}), 1'000, true);
        REQUIRE(sub1.has_value());
        CHECK(sub1->price == px("0.4567"));
        CHECK(sub1->session.empty());

        // P2-01 & P3-01 live sidecar checks
        m3test::MockHttp http;
        core::SystemClock clock;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        SessionPool pool;
        feeds::MarketDataProvider md_us{feeds::MdpOptions{core::Market::US, 60'000, true, false}, http, clock, cal};
        auto sup = std::make_shared<SidecarSupervisor>(m3test::sim_supervisor(400), clock);
        REQUIRE(sup->start().has_value());
        ShioajiCredentials creds{"FAKE-KEY-P201", "FAKE-SECRET-P201", "", "", "", true};

        std::mutex mu;
        std::vector<LiveTradeEvent> trs;
        LiveTradeCallback on_tr = [&](core::BrokerType, const LiveTradeEvent& t) {
            const std::lock_guard<std::mutex> lock(mu);
            trs.push_back(t);
        };
        ShioajiUSBroker us(ShioajiDeps{sup, md_us, board, clock, cal, pool, {}, {}, on_tr}, creds);
        REQUIRE(us.connect().connected);

        // Handoff: plan subscribes SMH (1), focus adds bidask (2), plan drops SMH (hands off tick -> still 2, not 3!)
        CHECK(us.sync_subscriptions({"SMH"}, {"SMH"}, {}) == 1);
        REQUIRE(us.set_book_focus("SMH", false));
        CHECK(us.get_status().subscribed_count == 2);
        CHECK(us.sync_subscriptions({}, {}, {}) == 0);
        CHECK(us.get_status().subscribed_count == 2);
        // Switching focus to AAPL releases SMH cleanly -> stays 2
        REQUIRE(us.set_book_focus("AAPL", false));
        CHECK(us.get_status().subscribed_count == 2);
        // Exhaust shared 150-stream cap via peer ("tw") after releasing us pool grant -> focus switch refused!
        (void)pool.grant_streams(us.session_id(), "us", 0);
        (void)pool.grant_streams(us.session_id(), "tw", SessionPool::kSubscriptionBudget);
        CHECK_FALSE(us.set_book_focus("TSLA", false));
        (void)pool.grant_streams(us.session_id(), "tw", 0);

        // P3-01: US extended-hours tick prefers actual `price` over frozen regular `close`
        const std::int64_t now = clock.now_utc_ms();
        REQUIRE(sup->call("fake.inject",
                          obj({{"fault", "push_tick"}, {"session_id", us.session_id()}, {"region", "US"}, {"code", "SMH"},
                               {"simtrade", false},
                               {"raw_tick", obj({{"close", "450.00"}, {"price", "456.78"}, {"volume", 25},
                                                 {"open", "0"}, {"session", "AfterHours"},
                                                 {"datetime", core::format_iso_utc(now + 2'000)}})}}))
                    .has_value());
        REQUIRE(m3test::wait_for([&] {
            const std::lock_guard<std::mutex> lock(mu);
            for (const auto& t : trs) {
                if (t.symbol == "SMH" && t.price == px("456.78")) return true;
            }
            return false;
        }, 5'000));
        {
            const std::lock_guard<std::mutex> lock(mu);
            bool found = false;
            for (const auto& t : trs) {
                if (t.symbol == "SMH" && t.price == px("456.78")) {
                    CHECK(t.session == "after");
                    found = true;
                }
            }
            CHECK(found);
        }
    }
}
