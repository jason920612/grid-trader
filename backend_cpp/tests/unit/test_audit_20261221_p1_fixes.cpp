// Regression tests for the 2026-12-21 targeted bank audit (P1-1..P1-4, P2-1, P3-1).
#include "m4b_support.hpp"
#include "native_broker_fixture.hpp"

#include "engine/bot_rules.hpp"
#include "engine/comp_queue.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/etf/etf_plan.hpp"
#include "engine/order_guards.hpp"
#include "engine/position_protections.hpp"
#include "engine/spot_orders.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <limits>
#include <thread>

#include <doctest/doctest.h>

using namespace gt;
using broker::FeedJson;
using core::Action;
using core::BrokerType;
using core::Money;
using core::Px;
using core::Shares;
using engine::Json;
using m4a::money;
using m4a::px;
using m4a::ratio;
using m4a::tpe;

namespace {

struct TwMockTransport final : broker::IShioajiTransport {
    std::function<broker::RpcResult(const std::string&, const FeedJson&)> on_call;
    broker::ShioajiTransportKind transport_kind{broker::ShioajiTransportKind::Python};
    std::atomic<int> opens{0};
    std::atomic<int> fetch_calls{0};
    std::atomic<int> get_calls{0};
    std::atomic<int> info_calls{0};
    std::atomic<int> place_calls{0};

    tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
    void stop() override {}
    bool ready() const override { return true; }
    int generation() const override { return 1; }
    broker::SidecarTier tier() const noexcept override { return broker::SidecarTier::Live; }
    broker::ShioajiTransportKind kind() const noexcept override { return transport_kind; }
    std::string last_error() const override { return {}; }
    void add_event_handler(const std::string&, broker::SidecarRpc::EventHandler) override {}
    void add_restart_handler(const std::string&, std::function<void(int)>) override {}
    void remove_handlers(const std::string&) override {}

    broker::RpcResult call(const std::string& method, FeedJson params, int) override {
        if (method == "session.open") {
            const int n = ++opens;
            return FeedJson{{"session_id", "sid-tw-21"}, {"login_id", n}, {"lease_epoch", n}, {"simulation", false},
                            {"stock_account", {{"broker_id", "9A95"}, {"account_id", "1234567"}, {"signed", true}}},
                            {"us_account", nullptr}};
        }
        if (method == "session.close") return FeedJson{{"ok", true}};
        if (method == "session.ca_expiry") return FeedJson{{"expires_at", nullptr}};
        if (method == "contract.fetch") ++fetch_calls;
        if (method == "contract.get") ++get_calls;
        if (method == "contract.info") ++info_calls;
        if (method == "order.place") ++place_calls;
        if (on_call) return on_call(method, params);
        return FeedJson::object();
    }
    broker::RpcResult call_guarded(const std::string& m, FeedJson p, int t,
                                   std::shared_ptr<const std::atomic<bool>>) override {
        return call(m, std::move(p), t);
    }
};

broker::ShioajiCredentials live_tw_creds() {
    return broker::ShioajiCredentials{"k-tw", "s-tw", "/tmp/ca.pfx", "pw", "A123456789", false};
}

broker::BrokerOrderRequest tw_buy_req(const char* sym = "0050", const char* price = "90.00") {
    broker::BrokerOrderRequest req;
    req.symbol = core::Symbol(sym);
    req.action = Action::Buy;
    req.quantity = Shares::of(100);
    req.order_type = core::OrderType::Lmt;
    req.tif = broker::TifType::Rod;
    req.limit_price = core::OrderPx::snap(px(price), px("0.05"), core::Round::HalfEven).value();
    return req;
}

}  // namespace

TEST_SUITE("audit.20261221.p1") {

TEST_CASE("P1-1 (D05-F1) & P3-1 (D05-F4): locked contract_fresh concurrent access and overflow-free disposition lots") {
    // P3-1: overflow-free max_lots comparison at INT64_MAX and exact lot boundaries.
    broker::DispositionInfo d;
    d.level = 1;
    d.max_lots_single_order = std::numeric_limits<std::int64_t>::max();
    d.max_lots_total_orders = std::numeric_limits<std::int64_t>::max();
    CHECK_FALSE(d.needs_prepay_with_daily(Shares::of(1'000'000), Shares::of(1'000'000)));
    d.max_lots_single_order = 1;
    d.max_lots_total_orders = 2;
    CHECK_FALSE(d.needs_prepay_with_daily(Shares::of(1000), Shares::of(2000)));
    CHECK(d.needs_prepay_with_daily(Shares::of(1001), Shares::of(1001)));
    CHECK(d.needs_prepay_with_daily(Shares::of(1000), Shares::of(2001)));

    // P1-1: concurrent contract_fresh() reads while async refetch_thread_ writes refetch_post08_day_.
    core::ManualClock clock(m4a::tpe("2026-12-21", 7, 55), 100'000);
    m3test::MockHttp http;
    market::QuoteBoard board;
    market::TwseCalendarRegistry cal;
    feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, http, clock, cal);
    broker::SessionPool pool;
    auto tr = std::make_shared<TwMockTransport>();
    tr->on_call = [&](const std::string& method, const FeedJson& p) -> broker::RpcResult {
        if (method == "contract.fetch") return FeedJson{{"ok", true}};
        if (method == "contract.get") {
            return FeedJson{{"contract", {{"code", p.at("code")}, {"exchange", "TSE"}, {"update_date", ""},
                                          {"reference", "90.00"}, {"limit_down", "81.00"}, {"limit_up", "99.00"}}}};
        }
        return FeedJson::object();
    };
    broker::ShioajiTWBroker tw(broker::ShioajiDeps{tr, md, board, clock, cal, pool}, live_tw_creds());
    REQUIRE(tw.connect().connected);
    clock.set_utc_ms(m4a::tpe("2026-12-21", 8, 0) + 5'000);
    clock.advance_ms(305'000);
    std::atomic<bool> stop{false};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            (void)tw.get_reference_price("0050");
        }
    });
    for (int i = 0; i < 40; ++i) {
        (void)tw.get_reference_price("0050");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    stop.store(true, std::memory_order_relaxed);
    reader.join();
    CHECK(tw.get_reference_price("0050") == px("90.00"));
}

TEST_CASE("P1-2 (D05-F2) & P2-1 (D05-F3): transient contract.get/info failures stay transient and never poison cache or order status") {
    core::ManualClock clock(tpe("2026-12-21", 9, 30), 100'000);
    m3test::MockHttp http;
    market::QuoteBoard board;
    market::TwseCalendarRegistry cal;
    feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, http, clock, cal);
    broker::SessionPool pool;
    auto tr = std::make_shared<TwMockTransport>();

    broker::RpcResult next_get = FeedJson::object();
    broker::RpcResult next_info = FeedJson::object();
    tr->on_call = [&](const std::string& method, const FeedJson&) -> broker::RpcResult {
        if (method == "contract.fetch") return FeedJson{{"ok", true}};
        if (method == "contract.get") return next_get;
        if (method == "contract.info") return next_info;
        return FeedJson::object();
    };
    broker::ShioajiTWBroker tw(broker::ShioajiDeps{tr, md, board, clock, cal, pool}, live_tw_creds());
    REQUIRE(tw.connect().connected);

    // 1) Timeout with outcome_unknown=true on read-only contract.get -> Rejected + BrokerUnhealthy (NEVER Unknown or NotFound!).
    next_get = tl::unexpected(broker::RpcError{-32005, "sdk timeout", FeedJson{{"outcome_unknown", true}}, true, false, "contract.get"});
    const auto r_to = tw.place_order(tw_buy_req("0050"));
    CHECK(r_to.status == broker::OrderOutcome::Rejected);
    CHECK(r_to.error_code == broker::BrokerErrorCode::BrokerUnhealthy);
    CHECK(r_to.message.find("找不到台股合約") == std::string::npos);

    // 2) SystemMaintenance 503 on contract.get -> Rejected + SystemMaintenance (Rule 6 auto-retryable).
    next_get = tl::unexpected(broker::RpcError{-32000, "maintenance",
                                               FeedJson{{"status_code", 503}, {"exc_mro", FeedJson::array({"SystemMaintenance"})}},
                                               false, false, "contract.get"});
    const auto r_maint = tw.place_order(tw_buy_req("0050"));
    CHECK(r_maint.status == broker::OrderOutcome::Rejected);
    CHECK(r_maint.error_code == broker::BrokerErrorCode::SystemMaintenance);

    // 3) ContractMismatchError (-32020) -> transient, NOT permanent NotFound.
    next_get = tl::unexpected(broker::RpcError{-32020, "mismatch", FeedJson{{"exc_type", "ContractMismatchError"}}, false, false, "contract.get"});
    const auto r_mis = tw.place_order(tw_buy_req("0050"));
    CHECK(r_mis.status == broker::OrderOutcome::Rejected);
    CHECK(r_mis.error_code == broker::BrokerErrorCode::BrokerUnhealthy);

    // 4) Genuine -32020 NotFound -> permanent NotFound AND does NOT trigger global contract.fetch!
    clock.advance_ms(901'000);  // past 15m post-08 retry interval to prove -32020 does NOT trigger contract.fetch!
    next_get = tl::unexpected(broker::RpcError{-32020, "not found", FeedJson{{"outcome_unknown", false}}, false, false, "contract.get"});
    const auto r_nf = tw.place_order(tw_buy_req("9999"));
    CHECK(r_nf.status == broker::OrderOutcome::Rejected);
    CHECK(r_nf.error_code == broker::BrokerErrorCode::None);
    CHECK(r_nf.message.find("找不到台股合約") != std::string::npos);
    CHECK(tr->fetch_calls.load() == 0);

    // 5) P2-1: v2 base contract (limit_up=null) + transient contract.info timeout -> fails transiently, NEVER caches limit-less!
    next_get = FeedJson{{"contract", {{"code", "2330"}, {"exchange", "TSE"}, {"update_date", "2026-12-21"},
                                      {"reference", "600"}, {"limit_up", nullptr}, {"limit_down", nullptr}}}};
    next_info = tl::unexpected(broker::RpcError{-32005, "info timeout", FeedJson{{"outcome_unknown", true}}, true, false, "contract.info"});
    const auto r_v2_fail = tw.place_order(tw_buy_req("2330", "600.00"));
    CHECK(r_v2_fail.status == broker::OrderOutcome::Rejected);
    CHECK(r_v2_fail.error_code == broker::BrokerErrorCode::BrokerUnhealthy);
    CHECK_FALSE(tw.get_reference_price("2330").has_value());

    // Once contract.info recovers (even omitting optional update_date!), field merge preserves base update_date & caches limits!
    next_info = FeedJson{{"stock_info", {{"code", "2330"}, {"reference", "600"}, {"limit_up", "660"},
                                         {"limit_down", "540"}, {"trading_suspended", false}}}};
    const auto lim = tw.get_price_limits("2330");
    CHECK(lim.first == px("540"));
    CHECK(lim.second == px("660"));
    CHECK(tw.get_reference_price("2330") == px("600"));
}

TEST_CASE("P1-3 (D12-F1): omitted StockInfo/Python update_date never loops contract.fetch and selective eviction keeps fresh symbols") {
    // 1) Shioaji v1.8.1 HTTP transport: v2 base update_date preserved across StockInfo merge + omitted StockInfo update_date cached!
    {
        core::ManualClock clock(tpe("2026-12-21", 8, 1), 100'000);
        m3test::MockHttp http;
        market::QuoteBoard board;
        market::TwseCalendarRegistry cal;
        feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, http, clock, cal);
        broker::SessionPool pool;
        auto tr = std::make_shared<TwMockTransport>();
        tr->transport_kind = broker::ShioajiTransportKind::Http;
        tr->on_call = [&](const std::string& method, const FeedJson& p) -> broker::RpcResult {
            if (method == "contract.fetch") return FeedJson{{"ok", true}};
            if (method == "contract.info") {
                // Shioaji v1.8.1 real /info omits optional update_date.
                return FeedJson{{"stock_info", {{"code", p.at("code")}, {"disposition_level", 0}, {"prepay_ratio", 0},
                                                {"reference", "600"}, {"limit_up", "660"}, {"limit_down", "540"}}}};
            }
            if (method == "contract.get") {
                return FeedJson{{"contract", {{"code", p.at("code")}, {"exchange", "TSE"}, {"update_date", "2026-12-21"},
                                              {"limit_up", nullptr}, {"limit_down", nullptr}}}};
            }
            return FeedJson::object();
        };
        broker::ShioajiTWBroker tw(broker::ShioajiDeps{tr, md, board, clock, cal, pool}, live_tw_creds());
        REQUIRE(tw.connect().connected);

        // Repeated disposition queries over 4 minutes with omitted StockInfo update_date: cached, 0 contract.fetch!
        CHECK_FALSE(tw.get_disposition_info("2330").has_value());
        CHECK(tr->info_calls.load() == 1);
        clock.advance_ms(240'000);  // 4 minutes (> 3m post-08 window and > 60s old TTL!)
        CHECK_FALSE(tw.get_disposition_info("2330").has_value());
        CHECK(tr->info_calls.load() == 1);
        CHECK(tr->fetch_calls.load() == 0);

        // v2 contract.get + StockInfo merge preserves base update_date="2026-12-21" on Http transport!
        CHECK(tw.get_reference_price("2330") == px("600"));
        CHECK(tr->fetch_calls.load() == 0);
    }

    // 2) Python undated contract after post-08 refresh never loops global contract.fetch every 3m/15m.
    {
        core::ManualClock clock(tpe("2026-12-21", 8, 1), 100'000);
        m3test::MockHttp http;
        market::QuoteBoard board;
        market::TwseCalendarRegistry cal;
        feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, http, clock, cal);
        broker::SessionPool pool;
        auto tr = std::make_shared<TwMockTransport>();
        tr->on_call = [&](const std::string& method, const FeedJson& p) -> broker::RpcResult {
            if (method == "contract.fetch") return FeedJson{{"ok", true}};
            if (method == "contract.get") {
                return FeedJson{{"contract", {{"code", p.at("code")}, {"exchange", "TSE"}, {"update_date", ""},
                                              {"reference", "90.00"}, {"limit_down", "81.00"}, {"limit_up", "99.00"}}}};
            }
            return FeedJson::object();
        };
        broker::ShioajiTWBroker tw(broker::ShioajiDeps{tr, md, board, clock, cal, pool}, live_tw_creds());
        REQUIRE(tw.connect().connected);
        CHECK(tw.get_reference_price("0050") == px("90.00"));
        clock.advance_ms(240'000);
        CHECK(tw.get_reference_price("0050") == px("90.00"));
        CHECK(tr->fetch_calls.load() == 0);
    }

    // 3) Selective cache eviction: healthy today-dated 2330 survives when stale 9998 triggers contract.fetch.
    {
        core::ManualClock clock(tpe("2026-12-21", 8, 1), 100'000);
        m3test::MockHttp http;
        market::QuoteBoard board;
        market::TwseCalendarRegistry cal;
        feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, http, clock, cal);
        broker::SessionPool pool;
        auto tr = std::make_shared<TwMockTransport>();
        std::atomic<bool> refreshed{false};
        std::promise<void> fetch_done;
        auto fetch_done_f = fetch_done.get_future();
        tr->on_call = [&](const std::string& method, const FeedJson& p) -> broker::RpcResult {
            if (method == "contract.fetch") {
                refreshed.store(true);
                fetch_done.set_value();
                return FeedJson{{"ok", true}};
            }
            if (method == "contract.get") {
                const std::string sym = p.at("code").get<std::string>();
                const std::string ud = (sym == "2330" || refreshed.load()) ? "2026-12-21" : "2026-12-18";
                return FeedJson{{"contract", {{"code", sym}, {"exchange", "TSE"}, {"update_date", ud},
                                              {"reference", "100"}, {"limit_down", "90"}, {"limit_up", "110"}}}};
            }
            return FeedJson::object();
        };
        broker::ShioajiTWBroker tw(broker::ShioajiDeps{tr, md, board, clock, cal, pool}, live_tw_creds());
        REQUIRE(tw.connect().connected);
        // Trigger stale 9998 BEFORE 2330 locks refetch_done_day_, then cache 2330 with today's date, then let retry run.
        clock.advance_ms(181'000);
        CHECK_FALSE(tw.get_reference_price("9998").has_value());
        REQUIRE(fetch_done_f.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        std::optional<core::Px> r2330;
        for (int i = 0; i < 200 && !r2330.has_value(); ++i) {
            r2330 = tw.get_reference_price("2330");
            if (!r2330) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(r2330 == px("100"));
        const int gets_before = tr->get_calls.load();
        CHECK(tw.get_reference_price("2330") == px("100"));
        CHECK(tr->get_calls.load() == gets_before);  // stayed cached cleanly
    }
}

TEST_CASE("P1-4 (D12-F2): TW 20-min disposition last-5-min exits and 09:01 zero-volume RTH LMT work while keeping safety guards") {
    // 1) TW 20-minute disposition stock at minute 18 (10:18 CST, last print 10:00 CST): exits & spot SELL work; minute 26 blocks.
    {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-21", 10, 18), false);
        e.set_cash(money("500000"));
        broker::DispositionInfo disp;
        disp.level = 2;
        disp.match_interval_min = 20;
        e.mock->dispositions["3661"] = disp;
        e.mock->liveness_override = broker::QuoteLiveness{true, 500, true, ""};
        e.mock->refs["3661"] = px("100");
        e.mock->limits = {px("90"), px("110")};

        feeds::Quote q;
        q.symbol = "3661";
        q.price = px("98");
        q.prev_close = px("100");
        q.ts_utc_ms = tpe("2026-12-21", 10, 0);  // 18 min ago (> 15m base, <= 25m 20m+5m window!)
        q.is_stale = true;
        q.rth_session_ready = true;
        q.source = feeds::QuoteSource::ShioajiTw;
        q.origin = feeds::QuoteOrigin::StreamTick;
        e.mock->full_quotes["3661"] = q;

        const auto sess = e.ctx->session();
        REQUIRE(sess.is_rth);
        CHECK(engine::tw_quote_max_age_ms(*e.ctx, "3661", sess) == 25 * core::kMsPerMinute);
        CHECK(engine::quote_exit_tradable(*e.ctx, q, sess));

        // Manual position sell (LMT) passes both spot_orders and order_guards!
        storage::ManualPosition mp;
        mp.symbol = "3661";
        mp.shares = Shares::of(1000);
        mp.avg_cost = px("100");
        e.ledger->save_manual_position(mp, e.ctx->now_iso());
        engine::ManualOrderRequest sreq;
        sreq.symbol = "3661";
        sreq.action = Action::Sell;
        sreq.quantity = Shares::of(1000);
        sreq.order_type = storage::OrderKind::Lmt;
        sreq.limit_price = px("98");
        sreq.tif = storage::TifType::Rod;
        const auto sres = engine::place_spot_order(*e.ctx, *e.gw, sreq);
        CHECK(sres.value("queued", true) == false);
        CHECK(e.ledger->list_open_orders().size() == 1U);

        // Minute 26 (10:26 CST, > 25m window) -> rejected fail-closed!
        e.clock.set_utc_ms(tpe("2026-12-21", 10, 26));
        CHECK_FALSE(engine::quote_exit_tradable(*e.ctx, q, e.ctx->session()));
        // Halted or display_only at minute 18 -> STILL rejected fail-closed!
        e.clock.set_utc_ms(tpe("2026-12-21", 10, 18));
        auto q_halt = q;
        q_halt.is_halted = true;
        CHECK_FALSE(engine::quote_exit_tradable(*e.ctx, q_halt, e.ctx->session()));
        auto q_disp = q;
        q_disp.display_only = true;
        CHECK_FALSE(engine::quote_exit_tradable(*e.ctx, q_disp, e.ctx->session()));
    }

    // 2) TW 09:01:00 thin bond ETF with 0 prints today (stale yesterday quote): LMT passes via fresh contract+open proof, MKT & typhoon block!
    {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-21", 9, 1), false);
        e.set_cash(money("500000"));
        e.mock->liveness_override = broker::QuoteLiveness{true, 500, true, ""};
        e.mock->evidence = broker::MarketOpenEvidence{"2026-12-21", true, true};
        e.mock->refs["00679B"] = px("35.00");
        e.mock->limits = {px("31.50"), px("38.50")};

        feeds::Quote stale_q;
        stale_q.symbol = "00679B";
        stale_q.price = px("35.00");
        stale_q.prev_close = px("35.00");
        stale_q.ts_utc_ms = tpe("2026-12-18", 13, 30);
        stale_q.is_stale = true;
        stale_q.rth_session_ready = false;
        stale_q.source = feeds::QuoteSource::ShioajiTw;
        e.mock->full_quotes["00679B"] = stale_q;

        // Manual LMT BUY succeeds at 09:01 despite zero prints today!
        engine::ManualOrderRequest lmt_req;
        lmt_req.symbol = "00679B";
        lmt_req.action = Action::Buy;
        lmt_req.quantity = Shares::of(1000);
        lmt_req.order_type = storage::OrderKind::Lmt;
        lmt_req.limit_price = px("35.00");
        lmt_req.tif = storage::TifType::Rod;
        const auto lmt_res = engine::place_spot_order(*e.ctx, *e.gw, lmt_req);
        CHECK(lmt_res.value("queued", true) == false);
        CHECK(e.ledger->list_open_orders().size() == 1U);

        // NEW-P2-1: fat-finger +900% LMT on 09:01 thin TW stock MUST throw instead of bypassing into queue!
        engine::ManualOrderRequest fat_req = lmt_req;
        fat_req.limit_price = px("350.00");
        CHECK_THROWS_WITH(engine::place_spot_order(*e.ctx, *e.gw, fat_req), doctest::Contains("防胖手指"));

        // Manual MKT BUY at 09:01 with zero prints is STILL rejected fail-closed!
        engine::ManualOrderRequest mkt_req = lmt_req;
        mkt_req.order_type = storage::OrderKind::Mkt;
        mkt_req.limit_price.reset();
        CHECK_THROWS_AS(engine::place_spot_order(*e.ctx, *e.gw, mkt_req), engine::EngineError);

        // Queued LMT compensation order uses fresh contract reference at 09:01!
        storage::QueuedCompensationOrder qcomp;
        qcomp.symbol = "00679B";
        qcomp.action = Action::Buy;
        qcomp.order_type = storage::OrderKind::Lmt;
        qcomp.max_buy_limit_price = px("35.00");
        CHECK(engine::stock_comp_open_price(*e.ctx, qcomp, stale_q, e.ctx->session()) == px("35.00"));

        // CustomETF buy plan marks the 09:01 thin TW leg tradable with ref = 35.00!
        storage::CustomEtf etf;
        etf.id = "etf-thin-tw";
        etf.name = "Thin Bond ETF";
        etf.ticker = "THIN";
        storage::EtfConstituent c;
        c.symbol = "00679B";
        c.target_weight_pct = ratio("100");
        etf.constituents.push_back(c);
        etf.base_prices["00679B"] = px("35.00");
        e.ledger->save_custom_etf(etf, e.ctx->now_iso());
        engine::etf::TradeRequest treq;
        treq.action = storage::EtfTradeAction::Buy;
        treq.budget = money("40000");
        treq.tif = storage::TifType::Rod;
        const auto plan = engine::etf::plan_custom_etf_legs(*e.ctx, etf, treq, nullptr, false, true);
        REQUIRE(plan.legs.size() == 1U);
        CHECK(plan.legs[0].tradable);
        CHECK(plan.legs[0].current_price == px("35.00"));

        // Typhoon closure / unconfirmed open (can_execute_rth_now == false) STILL blocks fallback reference!
        auto typhoon_sess = e.ctx->session();
        typhoon_sess.can_execute_rth_now = false;
        CHECK_FALSE(engine::rth_lmt_fallback_reference(*e.ctx, "00679B", stale_q, typhoon_sess).has_value());
    }

    // 3) NEW-P2-2: US stock >15m no print with fresh regular-session L1 BBO passes rth_lmt_fallback_reference!
    {
        m4a::Env e(BrokerType::ShioajiLive, m4a::ny("2026-12-21", 11, 0), false);
        e.mock->liveness_override = broker::QuoteLiveness{true, 500, false, ""};  // stream alive, >15m print -> sym_today=false
        e.mock->best_bid_asks["SGOV"] = broker::BestBidAsk{px("100.20"), px("100.22"), 5'000};
        feeds::Quote old_us;
        old_us.symbol = "SGOV";
        old_us.price = px("100.21");
        old_us.ts_utc_ms = m4a::ny("2026-12-21", 10, 30);  // 30m ago
        old_us.is_stale = true;
        old_us.source = feeds::QuoteSource::ShioajiUs;
        CHECK(engine::rth_lmt_fallback_reference(*e.ctx, "SGOV", old_us, e.ctx->session()) == px("100.21"));
    }
}

TEST_CASE("P1-4 REAL ShioajiTWBroker: 20-min disposition 18-min cache-hit & refetch pass exits/guards while non-disp & halted block") {
    m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-21", 10, 0), false);
    e.set_cash(money("500000"));
    struct EvTransport final : broker::IShioajiTransport {
        std::function<broker::RpcResult(const std::string&, const FeedJson&)> on_call;
        broker::SidecarRpc::EventHandler emit;
        tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
        void stop() override {}
        bool ready() const override { return true; }
        int generation() const override { return 1; }
        broker::SidecarTier tier() const noexcept override { return broker::SidecarTier::Live; }
        broker::ShioajiTransportKind kind() const noexcept override { return broker::ShioajiTransportKind::Python; }
        std::string last_error() const override { return {}; }
        void add_event_handler(const std::string&, broker::SidecarRpc::EventHandler h) override { emit = std::move(h); }
        void add_restart_handler(const std::string&, std::function<void(int)>) override {}
        void remove_handlers(const std::string&) override { emit = {}; }
        broker::RpcResult call(const std::string& method, FeedJson params, int) override {
            if (method == "session.open") {
                return FeedJson{{"session_id", "sid-tw-real"}, {"login_id", 1}, {"lease_epoch", 1}, {"simulation", false},
                                {"stock_account", {{"broker_id", "9A95"}, {"account_id", "1234567"}, {"signed", true}}},
                                {"us_account", nullptr}};
            }
            if (method == "session.close") return FeedJson{{"ok", true}};
            if (method == "session.ca_expiry") return FeedJson{{"expires_at", nullptr}};
            return on_call(method, params);
        }
        broker::RpcResult call_guarded(const std::string& m, FeedJson p, int t,
                                       std::shared_ptr<const std::atomic<bool>>) override {
            return call(m, std::move(p), t);
        }
    };
    auto ev_tr = std::make_shared<EvTransport>();
    bool disp_suspended = false;
    std::int64_t snap_ts_ms = tpe("2026-12-21", 10, 0);
    ev_tr->on_call = [&](const std::string& method, const FeedJson& p) -> broker::RpcResult {
        if (method == "contract.get") {
            const std::string sym = p.at("code").get<std::string>();
            return FeedJson{{"contract", {{"code", sym}, {"exchange", "TSE"}, {"update_date", "2026-12-21"},
                                          {"reference", "100"}, {"limit_down", "90"}, {"limit_up", "110"},
                                          {"trading_suspended", sym == "3661" ? disp_suspended : false}}}};
        }
        if (method == "contract.info") {
            const std::string sym = p.at("code").get<std::string>();
            if (sym == "3661") {
                return FeedJson{{"stock_info", {{"code", "3661"}, {"update_date", "2026-12-21"},
                                                {"disposition_level", 2}, {"disposition_match_interval_min", 20},
                                                {"prepay_ratio", 0}, {"max_lots_single_order", 10}, {"max_lots_total_orders", 30}}}};
            }
            return FeedJson{{"stock_info", {{"code", sym}, {"update_date", "2026-12-21"}, {"disposition_level", 0}}}};
        }
        if (method == "quote.snapshots") {
            const std::string sym = p.at("codes").at(0).get<std::string>();
            return FeedJson{{"snapshots", FeedJson::array({{{"code", sym}, {"ts", snap_ts_ms * 1'000'000},
                                                            {"open", "100"}, {"close", "98"}, {"reference", "100"},
                                                            {"suspend", sym == "3661" ? disp_suspended : false}}})}};
        }
        if (method == "order.place") {
            const std::string sym = p.at("code").get<std::string>();
            auto row = native_test::tw_trade_json("OID-DISP-SL", "Submitted", 1, 0, 0);
            row["contract"]["code"] = sym;
            row["order"]["action"] = "Sell";
            row["order"]["price"] = p.at("price");
            row["order"]["quantity"] = p.at("quantity");
            row["order"]["price_type"] = p.at("price_type");
            row["order"]["time_in_force"] = p.at("time_in_force");
            row["order"]["order_lot"] = p.at("order_lot");
            row["order"]["account"] = {{"broker_id", "9A95"}, {"account_id", "1234567"}};
            row["status"]["order_quantity"] = p.at("quantity");
            return FeedJson{{"order_id", "OID-DISP-SL"}, {"status", "Submitted"}, {"trade", row}};
        }
        if (method == "order.sync") return FeedJson{{"trades", FeedJson::array()}};
        return FeedJson::object();
    };
    market::QuoteBoard board;
    broker::SessionPool pool;
    feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, e.http, e.clock, e.cal);
    auto tw = std::make_shared<broker::ShioajiTWBroker>(
        broker::ShioajiDeps{ev_tr, md, board, e.clock, e.cal, pool}, live_tw_creds());
    REQUIRE(tw->connect().connected);
    e.broker = tw;
    e.rebuild();

    // Seed 10:00:00 real prints for 3661 (20-min disposition) and 2330 (normal control).
    const auto q3661_t0 = tw->get_quote("3661");
    REQUIRE(q3661_t0.rth_session_ready);
    REQUIRE(q3661_t0.tw_rth_open_observed);
    const auto q2330_t0 = tw->get_quote("2330");
    REQUIRE(q2330_t0.rth_session_ready);

    // Advance 18 minutes to 10:18:00 CST (last 2 min before 10:20 call auction!) and feed a 2330 stream heartbeat.
    e.clock.set_utc_ms(tpe("2026-12-21", 10, 18));
    e.clock.advance_ms(1'000);  // keep snap_cache_ TTL < 15s first to test CACHE-HIT path!
    ev_tr->emit("evt.tick", {{"session_id", "sid-tw-real"}, {"region", "TW"}, {"code", "2330"}, {"simtrade", false},
                             {"tick", {{"open", "100"}, {"close", "101"}, {"volume", 10},
                                       {"datetime", core::format_iso_utc(tpe("2026-12-21", 10, 17) + 50'000)}}}});

    // 1) Cache-hit path on real ShioajiTWBroker: is_stale=true, rth_session_ready=false, tw_rth_open_observed=true!
    const auto q_cached = tw->get_quote("3661");
    CHECK(q_cached.is_stale);
    CHECK_FALSE(q_cached.rth_session_ready);
    CHECK(q_cached.tw_rth_open_observed);
    CHECK(engine::quote_exit_tradable(*e.ctx, q_cached, e.ctx->session()));
    engine::GuardRequest mkt_g{"3661", Action::Sell, Shares::of(1000), storage::OrderKind::Mkt, storage::TifType::Rod, Px{}, false};
    CHECK_NOTHROW(engine::check_order_guards(*e.ctx, mkt_g, e.settings, e.ctx->session()));

    // 2) Snapshot-refetch path on real ShioajiTWBroker (advance mono > 15s TTL so quote.snapshots re-runs)!
    e.clock.advance_ms(20'000);
    ev_tr->emit("evt.tick", {{"session_id", "sid-tw-real"}, {"region", "TW"}, {"code", "2330"}, {"simtrade", false},
                             {"tick", {{"open", "100"}, {"close", "101"}, {"volume", 10},
                                       {"datetime", core::format_iso_utc(e.clock.now_utc_ms() - 1'000)}}}});
    const auto q_refetch = tw->get_quote("3661");
    CHECK(q_refetch.is_stale);
    CHECK_FALSE(q_refetch.rth_session_ready);
    CHECK(q_refetch.tw_rth_open_observed);
    CHECK(engine::quote_exit_tradable(*e.ctx, q_refetch, e.ctx->session()));
    CHECK_NOTHROW(engine::check_order_guards(*e.ctx, mkt_g, e.settings, e.ctx->session()));

    // 3) End-to-end stop-loss protection fires cleanly on real ShioajiTWBroker at minute 18!
    storage::ManualPosition mp;
    mp.symbol = "3661";
    mp.shares = Shares::of(1000);
    mp.avg_cost = px("100");
    e.ledger->save_manual_position(mp, e.ctx->now_iso());
    (void)engine::save_position_protection_plan(
        *e.ctx, "3661",
        Json{{"allow_immediate_trigger", true},
             {"rules", Json::array({{{"kind", "stop_loss"}, {"trigger_price", 99.0},
                                     {"qty_mode", "percent"}, {"qty_pct", 100.0},
                                     {"exec_type", "protective_lmt"}, {"slippage_pct", 1.0}}})}});
    const auto p_evs = engine::evaluate_position_protections(*e.ctx, *e.gw, "3661");
    CHECK_FALSE(p_evs.empty());
    CHECK(e.ledger->list_open_orders().size() == 1U);

    // 4) Non-disposition control (2330 with 18-min old quote) MUST STILL FAIL CLOSED!
    feeds::Quote q2330_old = q2330_t0;
    q2330_old.is_stale = true;
    q2330_old.rth_session_ready = false;
    q2330_old.tw_rth_open_observed = true;
    CHECK_FALSE(engine::quote_exit_tradable(*e.ctx, q2330_old, e.ctx->session()));

    // 5) Halted 3661 at minute 18 clears tw_rth_open_observed and fails closed!
    disp_suspended = true;
    e.clock.advance_ms(20'000);
    const auto q_halted = tw->get_quote("3661");
    CHECK(q_halted.is_halted);
    CHECK_FALSE(q_halted.tw_rth_open_observed);
    CHECK_FALSE(engine::quote_exit_tradable(*e.ctx, q_halted, e.ctx->session()));

    // Destroy broker & engine handles before local md/pool/board leave scope.
    e.gw.reset();
    e.ctx.reset();
    e.broker.reset();
    tw.reset();
}

}  // TEST_SUITE
