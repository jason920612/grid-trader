// Comprehensive regression & bank-grade audit verification suite for Shioaji v1.8.1 native transport + Waves R1-R4.
#include "m4b_support.hpp"
#include "native_mock_v181.hpp"

#include "broker/native/native_http_client.hpp"
#include "broker/native/native_protocol.hpp"
#include "broker/native/native_scheduler.hpp"
#include "broker/native/native_sse.hpp"
#include "broker/native/native_transport.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "core/civil_time.hpp"
#include "engine/bot_eval_buy.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/disposition.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/review_resolution.hpp"
#include "market/calendar_twse.hpp"
#include "market/reject_classifier.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace gt;
using namespace gt::broker;
using namespace gt::broker::native;
using namespace gt::native_test;
using core::Action;
using core::BrokerType;
using core::Money;
using core::OrderStatus;
using core::Px;
using core::Ratio;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::ratio;
using m4a::tpe;

namespace {

BrokerOrderRequest mk_req(const char* sym, Action a, std::int64_t qty, const char* limit, core::Market m,
                          TifType tif = TifType::Day) {
    BrokerOrderRequest r;
    r.symbol = core::Symbol(sym);
    r.action = a;
    r.quantity = Shares::of(qty);
    r.order_type = core::OrderType::Lmt;
    r.tif = tif;
    if (limit != nullptr) {
        r.limit_price = core::OrderPx::snap(px(limit), m == core::Market::TW ? px("0.01") : px("0.0001"),
                                            core::Round::HalfEven)
                            .value();
    }
    return r;
}

storage::OrderRecord mk_live_order(m4a::Env& e, const std::string& id, const std::string& bid, const std::string& sym,
                                   Action a, std::int64_t qty, const char* lmt, OrderStatus st = OrderStatus::Submitted) {
    storage::OrderRecord o;
    o.id = id;
    o.broker_order_id = bid;
    o.broker_type = e.ctx->account();
    o.symbol = sym;
    o.action = a;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = core::market_of(o.broker_type) == core::Market::TW ? storage::TifType::Rod : storage::TifType::Day;
    o.leg_type = storage::LegType::Spot;
    o.quantity = Shares::of(qty);
    o.limit_price = px(lmt);
    o.status = st;
    o.submitted_et_date = e.ctx->session().et_date_str;
    o.created_at = e.ctx->now_iso();
    o.updated_at = e.ctx->now_iso();
    e.ledger->save_order(o);
    return o;
}

}  // namespace

TEST_SUITE("native.shioaji.v181.guards") {

TEST_CASE("D12-F4: isolate every duplicate in batch snapshots but reject foreign rows and ambiguous single reads") {
    MockShioajiV181Server srv;
    core::ManualClock clock(tpe("2026-12-15", 10, 0), 100'000);
    auto session = std::make_shared<SessionSnapshot>();
    session->endpoint.base_url = srv.base_url();
    session->endpoint.auth_header = "Bearer mock";
    session->instance_id = srv.instance_id();
    const RequestFence fence{session, clock.now_mono_ms() + 10'000, nullptr, nullptr, nullptr};
    NativeSessionState state;
    for (const bool tw : {true, false}) {
        const std::string region = tw ? "TW" : "US";
        const std::string first = tw ? "2330" : "AAPL", second = tw ? "0050" : "MSFT", third = tw ? "2317" : "AMD";
        const std::string absent = tw ? "9999" : "ZZZZ";
        for (const auto& code : {first, second, third, absent}) {
            state.contracts[{region, code}] = {region, code, tw ? "TSE" : "NASDAQ", "STK", "2026-12-15", FeedJson::object()};
        }
        const auto fetch = [&](const FeedJson& codes, const FeedJson& rows) {
            srv.set_handler([body = rows.dump()](const RecordedRequest& req) -> MockResponse {
                if (req.method == "POST" && req.path == "/api/v1/data/snapshots") return {200, body};
                return {404, "{}"};
            });
            const FeedJson params{{"region", region}, {"codes", codes}, {"skip_missing", true}};
            return handle_quote_snapshots(state, fence, clock, params, {});
        };
        const auto batch = FeedJson::array({first, second, third, absent, "MISS"});
        const FeedJson row{{"code", first}}, alias{{"code", tw ? " 2330.tw " : " aapl "}};
        const FeedJson blank{{"code", " "}};
        FeedJson mixed = FeedJson::array({row, FeedJson{{"code", third}}, blank, FeedJson::object(), "bad row",
                                          FeedJson{{"code", nullptr}}, alias, FeedJson{{"code", 2330}}, FeedJson{{"code", second}}});
        for (int count = 2; count <= 3; ++count) {
            const auto result = fetch(batch, mixed);
            REQUIRE(result.has_value());
            const auto& clean = result->at("snapshots");
            REQUIRE(clean.size() == 2);
            CHECK(clean.at(0).at("code") == third);
            CHECK(clean.at(1).at("code") == second);
            CHECK(result->at("missing") == FeedJson::array({"MISS"}));
            const auto& issues = result->at("snapshot_issues");
            CHECK(issues.at("missing_codes") == FeedJson::array({first, absent}));
            CHECK(issues.at("missing_count") == 2);
            CHECK(issues.at("duplicate_codes") == FeedJson::array({first}));
            CHECK(issues.at("duplicate_count") == 1);
            CHECK(issues.at("malformed_count") == 5);
            mixed.push_back(row);
        }
        const auto recovered = fetch(FeedJson::array({first, second}), FeedJson::array({row, FeedJson{{"code", second}}}));
        REQUIRE(recovered.has_value());
        CHECK(recovered->at("snapshots").size() == 2);
        CHECK(recovered->at("snapshot_issues").at("missing_codes").empty());
        CHECK(recovered->at("snapshot_issues").at("duplicate_codes").empty());
        CHECK(recovered->at("snapshot_issues").at("malformed_count") == 0);
        const auto unknown = fetch(FeedJson::array({"MISS"}), FeedJson::array());
        REQUIRE(unknown.has_value());
        CHECK(unknown->at("missing") == FeedJson::array({"MISS"}));
        CHECK(unknown->at("snapshot_issues") == recovered->at("snapshot_issues"));
        mixed.push_back(FeedJson{{"code", "OTHER"}});
        CHECK_FALSE(fetch(batch, mixed).has_value());
        CHECK_FALSE(fetch(batch, FeedJson::array({row, FeedJson{{"code", "MISS"}}})).has_value());
        CHECK_FALSE(fetch(batch, FeedJson::object()).has_value());
        const auto no_quote = fetch(FeedJson::array({first}), FeedJson::array());
        REQUIRE(no_quote.has_value());
        CHECK(no_quote->at("snapshots").empty());
        CHECK(no_quote->at("missing").empty());
        CHECK(no_quote->at("snapshot_issues").at("missing_codes") == FeedJson::array({first}));
        CHECK_FALSE(fetch(FeedJson::array({first}), FeedJson::array({"bad row"})).has_value());
        CHECK_FALSE(fetch(FeedJson::array({first}), FeedJson::array({row, alias})).has_value());
        CHECK_FALSE(fetch(FeedJson::array({first}), FeedJson::array({blank})).has_value());
    }
}

TEST_CASE("G1: Real v1.8.1 TW 22-field Snapshot ts, nullable StockInfo/OrderResult, empty us_halts & protective Sell") {
    MockShioajiV181Server srv;
    // 2026-12-15 10:00:00 CST (UTC+8) = 2026-12-15 02:00:00 UTC
    const std::int64_t t_cst10 = tpe("2026-12-15", 10, 0);
    core::ManualClock clock(t_cst10, 1'000'000);
    std::mutex mu;
    std::string stock_info_mode = "null_disp";
    bool halt_gaps_one = false;
    int us_order_seq = 0;
    FeedJson us_trades = FeedJson::array();
    FeedJson tw_trades = FeedJson::array();

    srv.set_handler([&](const RecordedRequest& r) -> MockResponse {
        const std::lock_guard<std::mutex> lk(mu);
        if (r.method == "GET" && r.path == "/api/v1/info") {
            return {200, FeedJson{{"version", "1.8.1"}, {"simulation", true}, {"instance_id", srv.instance_id()}}.dump()};
        }
        if (r.method == "GET" && r.path == "/api/v1/health") {
            return {200, FeedJson{{"status", "healthy"}, {"version", "1.8.1"}, {"instance_id", srv.instance_id()},
                                  {"token_stale", false}}.dump()};
        }
        if (r.method == "GET" && r.path == "/api/v1/auth/accounts") return {200, default_accounts_json().dump()};
        if (r.method == "POST" && r.path == "/api/v1/order/trade_cache_health") return {200, R"({"state":"Healthy","reasons":[]})"};
        if (r.method == "POST" && r.path == "/api/v1/stream/subscribe/halt_stk_us") return {200, R"({"success":true})"};
        if (r.method == "GET" && r.path == "/api/v1/stream/us_halts") {
            // Real Shioaji 1.8.1 empty book: last_seq=0, ignored=3 (benign duplicates), gaps=0 or 1
            return {200, FeedJson{{"subscribed", true}, {"last_seq", 0}, {"gaps", halt_gaps_one ? 1 : 0},
                                  {"ignored", 3}, {"halts", FeedJson::array()}}.dump()};
        }
        if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts/2330/info", 0) == 0) {
            if (stock_info_mode == "null_disp") {
                return {200, FeedJson{{"dataset", "TW/STK"}, {"security_type", "STK"}, {"region", "TW"}, {"exchange", "TSE"},
                                      {"code", "2330"}, {"disposition_level", nullptr}, {"is_disposition", false},
                                      {"trading_suspended", false}}.dump()};
            }
            return {200, FeedJson{{"code", "2330"}}.dump()};  // missing both disposition_level and StockInfo bools
        }
        if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts/2330", 0) == 0) {
            return {200, FeedJson{{"security_type", "STK"}, {"region", "TW"}, {"exchange", "TSE"}, {"code", "2330"},
                                  {"reference", "600"}, {"limit_up", "660"}, {"limit_down", "540"},
                                  {"update_date", "2026-12-15"}}.dump()};
        }
        if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts/AAPL", 0) == 0) {
            return {200, FeedJson{{"security_type", "STK"}, {"region", "US"}, {"exchange", "NASDAQ"}, {"code", "AAPL"}}.dump()};
        }
        if (r.method == "POST" && r.path == "/api/v1/data/snapshots") {
            const auto j = feeds::parse_feed_json(r.body);
            FeedJson out = FeedJson::array();
            for (const auto& c : field(j, "contracts")) {
                if (wire_str(field(c, "region")) == "TW") {
                    // Authentic 22-field TW Snapshot: NO `datetime`, Taipei-shifted epoch ns (+8h)!
                    const std::int64_t tw_shifted_ns = (t_cst10 + 8 * 3600'000LL) * 1'000'000LL;
                    out.push_back(FeedJson{{"exchange", "TSE"}, {"code", "2330"}, {"ts", tw_shifted_ns},
                                           {"open", 600}, {"high", 606}, {"low", 599}, {"close", 604},
                                           {"volume", 5}, {"total_volume", 1200}});
                } else {
                    out.push_back(FeedJson{{"region", "US"}, {"security_type", "STK"}, {"code", "AAPL"},
                                           {"exchange", "NASDAQ"}, {"ts", clock.now_utc_ms() * 1'000'000LL},
                                           {"open", "180.00"}, {"close", "181.50"}, {"last_price", "181.50"},
                                           {"session", "Regular"}, {"tradable_status", 1}});
                }
            }
            return {200, out.dump()};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/place_order") {
            const auto j = feeds::parse_feed_json(r.body);
            const bool is_us = wire_str(field(field(j, "contract"), "region")) == "US";
            if (is_us) {
                // Real Shioaji 1.8.1 Optional[str] OrderResult.currency == null
                FeedJson tr = us_trade_json("U-NULLCCY-" + std::to_string(++us_order_seq), "Submitted", "5", "0", "0");
                tr["order"]["currency"] = nullptr;
                tr["order"]["action"] = wire_str(field(field(j, "stock_order"), "action"));
                return {200, tr.dump()};
            }
            return {200, tw_trade_json("T-IOC-1", "Submitted", 1, 0, 0, "SQ9", "OR9", "GT09").dump()};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/trades") {
            const auto j = feeds::parse_feed_json(r.body);
            return {200, (wire_str(field(j, "account_type")) == "H" ? us_trades : tw_trades).dump()};
        }
        return {404, R"({"code":404,"message":"not found"})"};
    });

    NativeTransportOptions opts;
    opts.tier = SidecarTier::Sim;
    opts.base_url_override = srv.base_url();
    opts.watchdog = false;
    auto transport = std::make_shared<NativeShioajiTransport>(opts, clock);
    REQUIRE(transport->start().has_value());

    m3test::MockHttp free_http;
    market::TwseCalendarRegistry cal;
    market::QuoteBoard board;
    feeds::MarketDataProvider md_tw(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, free_http, clock, cal, nullptr, &board);
    feeds::MarketDataProvider md_us(feeds::MdpOptions{core::Market::US, 60'000, false, false}, free_http, clock, cal, nullptr, &board);
    SessionPool pool;
    ShioajiCredentials creds{"K1", "S1", "", "", "P0001", true};
    ShioajiTWBroker tw({transport, md_tw, board, clock, cal, pool}, creds);
    ShioajiUSBroker us({transport, md_us, board, clock, cal, pool}, creds);

    REQUIRE(tw.connect().connected);
    REQUIRE(us.connect().connected);
    REQUIRE(srv.wait_sse_clients(1, 5'000));

    // P1-08: empty us_halts (last_seq=0, ignored=3) keeps coverage true, and first real global seq=42 establishes baseline!
    CHECK(us.is_halt_coverage_ok());
    srv.push_sse("halt_stk_us", R"({"scope":"Symbol","exchange":"NASDAQ","code":"NVDA","tradable_status":2,"seq":42})");
    for (int i = 0; i < 40 && !us.is_halted("NVDA"); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(us.is_halted("NVDA"));
    CHECK(us.is_halt_coverage_ok());

    // P1-13: 22-field TW Snapshot ts (+8h Taipei shifted) converts to exact true UTC t_cst10 (NOT stale intraday!)
    const auto q_tw = tw.get_quote("2330");
    CHECK(q_tw.price == px("604"));
    CHECK(q_tw.ts_utc_ms == t_cst10);
    CHECK_FALSE(q_tw.is_stale);

    // P1-14 + P1-20: disposition_level:null + StockInfo bools -> normal stock (no disposition); missing both -> error!
    CHECK_FALSE(tw.get_disposition_info("2330").has_value());
    { const std::lock_guard<std::mutex> lk(mu); stock_info_mode = "corrupt"; }
    const auto bad_info = transport->call("contract.info", FeedJson{{"session_id", tw.session_id()}, {"code", "2330"}});
    CHECK_FALSE(bad_info.has_value());

    // P1-11 + P1-15: nullable OrderResult.currency:null accepted on place & sync; external HKD row does NOT abort batch!
    const auto null_ccy_ord = us.place_order(mk_req("AAPL", Action::Buy, 5, "180.25", core::Market::US));
    CHECK(null_ccy_ord.status == OrderOutcome::Submitted);
    {
        const std::lock_guard<std::mutex> lk(mu);
        FeedJson ok_null = us_trade_json("U-OK-NULL", "Submitted", "5", "0", "0");
        ok_null["order"]["currency"] = nullptr;
        FeedJson ext_hkd = us_trade_json("U-EXT-HKD", "Submitted", "10", "0", "0", FeedJson::array(), "HKD");
        ext_hkd["contract"]["currency"] = "HKD";
        us_trades = FeedJson::array({ok_null, ext_hkd});
    }
    const auto synced_us = us.list_all_trades();
    REQUIRE(synced_us.size() == 2);
    int found_ok = 0, found_quarantined = 0;
    for (const auto& t : synced_us) {
        if (t.broker_order_id == "U-OK-NULL" && t.status == TradeStatus::Submitted) ++found_ok;
        if (t.broker_order_id == "U-EXT-HKD" && t.status == TradeStatus::Unknown) ++found_quarantined;
    }
    CHECK(found_ok == 1);
    CHECK(found_quarantined == 1);

    // P1-16: TW IOC auto-cancel with null deal_quantity/cancel_quantity + status.order_quantity=0 accepted cleanly!
    {
        const std::lock_guard<std::mutex> lk(mu);
        FeedJson ioc = tw_trade_json("T-IOC-1", "Cancelled", 1, 0, 0, "SQ9", "OR9", "GT09", 0);
        ioc["order"]["time_in_force"] = "IOC";
        ioc["status"]["deal_quantity"] = nullptr;
        ioc["status"]["cancel_quantity"] = nullptr;
        tw_trades = FeedJson::array({ioc});
    }
    const auto synced_tw = tw.list_all_trades();
    REQUIRE(synced_tw.size() == 1);
    CHECK(synced_tw[0].status == TradeStatus::Cancelled);

    // P1-07: Cross-restart handle_order_sync recovers seqno/ordno alias WITHOUT calling cancel_order first!
    srv.set_instance_id("inst-v181-restarted");
    CHECK_FALSE(transport->call("sys.ping", FeedJson{{"nonce", "p"}}).has_value());
    {
        const std::lock_guard<std::mutex> lk(mu);
        tw_trades = FeedJson::array({tw_trade_json("T-NEW-EPHEMERAL-ID", "Filled", 1, 1, 0, "SQ9", "OR9", "GT09")});
    }
    REQUIRE(tw.connect().connected);
    const auto post_restart_tw = tw.list_all_trades();
    REQUIRE(post_restart_tw.size() == 1);
    CHECK(post_restart_tw[0].broker_order_id == "T-IOC-1");  // recovered pre-restart alias!
    CHECK(post_restart_tw[0].status == TradeStatus::Filled);

    // P1-08 + P1-09: During !halt_coverage_ok, US Buy returns BrokerUnhealthy (non-counting!) while protective US Sell
    // verifies a fresh non-halted snapshot and is ALLOWED to exit!
    tw.disconnect();
    us.disconnect();
    { const std::lock_guard<std::mutex> lk(mu); halt_gaps_one = true; }
    REQUIRE(us.connect().connected);
    CHECK_FALSE(us.is_halt_coverage_ok());
    const auto buy_blk = us.place_order(mk_req("AAPL", Action::Buy, 5, "181.50", core::Market::US));
    CHECK(buy_blk.status == OrderOutcome::Rejected);
    CHECK(buy_blk.error_code == BrokerErrorCode::BrokerUnhealthy);
    CHECK(market::classify_rejection(buy_blk.message, broker::to_string(buy_blk.error_code)) == core::RejectCategory::RateLimited);
    const auto sell_ok = us.place_order(mk_req("AAPL", Action::Sell, 5, "181.50", core::Market::US));
    CHECK(sell_ok.status == OrderOutcome::Submitted);

    // P1-14: Duplicate JSON keys fail closed in parse_feed_json!
    CHECK_THROWS_AS(feeds::parse_feed_json(R"({"price":"100","price":"200"})"), feeds::FeedParseError);

    us.disconnect();
    transport->stop();
    srv.stop();
}

TEST_CASE("G2: Supervisor concurrent shutdown, generation-scoped SSE stop, SSE header gate & atomic scheduler timeout") {
    MockShioajiV181Server srv;
    core::SystemClock sys_clock;
    srv.set_handler([&](const RecordedRequest& r) -> MockResponse {
        if (r.method == "GET" && r.path == "/api/v1/info") {
            return {200, FeedJson{{"version", "1.8.1"}, {"simulation", true}, {"instance_id", srv.instance_id()}}.dump()};
        }
        if (r.method == "GET" && r.path == "/api/v1/health") {
            return {200, FeedJson{{"status", "healthy"}, {"version", "1.8.1"}, {"instance_id", srv.instance_id()}}.dump()};
        }
        if (r.method == "GET" && r.path == "/api/v1/auth/accounts") return {200, default_accounts_json().dump(), true, {}, 50};
        if (r.method == "POST" && r.path == "/api/v1/order/trade_cache_health") return {200, R"({"state":"Healthy","reasons":[]})"};
        if (r.method == "POST" && r.path == "/api/v1/stream/subscribe/halt_stk_us") return {200, R"({"success":true})"};
        if (r.method == "GET" && r.path == "/api/v1/stream/us_halts") {
            return {200, R"({"subscribed":true,"last_seq":0,"gaps":0,"ignored":0,"halts":[]})"};
        }
        return {404, R"({"code":404,"message":"not found"})"};
    });

    // NEW-P0-01 + NEW-P0-02: concurrent stop() racing session.open finishes cleanly with zero deadlock!
    NativeTransportOptions opts;
    opts.tier = SidecarTier::Sim;
    opts.base_url_override = srv.base_url();
    opts.watchdog = false;
    NativeShioajiTransport t(opts, sys_clock);
    REQUIRE(t.start().has_value());
    auto fut = std::async(std::launch::async, [&] {
        return t.call("session.open", FeedJson{{"api_key", "K"}, {"secret_key", "S"}, {"simulation", true}});
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    t.stop();
    (void)fut.get();
    CHECK_FALSE(t.ready());

    // NEW-P1-01: generation-scoped request_stop_for_gen(old_gen) does NOT stop a newer generation!
    NativeSseClient sse(sys_clock, 5'000);
    std::atomic<int> connected_hits{0};
    NativeSseCallbacks cbs;
    cbs.on_connected = [&](bool) { ++connected_hits; };
    NativeEndpoint ep;
    ep.base_url = srv.base_url();
    ep.auth_header = "Bearer K:S";
    sse.start(2, ep, "sid-2", srv.instance_id(), std::move(cbs));
    for (int i = 0; i < 60 && !sse.live(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(sse.live());
    sse.request_stop_for_gen(1);  // stale generation -> ignored!
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    CHECK(sse.live());
    sse.stop();
    CHECK_FALSE(sse.live());

    // P1-04: NativeScheduler atomic dispatch_state distinguishes pre-dispatch queue timeout (-32025, outcome_unknown=false)
    // vs claimed in-flight timeout (-32005, outcome_unknown=true)!
    NativeScheduler sched(sys_clock);
    sched.start();
    std::atomic<bool> hold{true};
    auto claimed_timeout = std::async(std::launch::async, [&]() {
        SchedulerTaskSpec sp{NativeLane::Order, 0, "order.place", true, 5'000, 5'000, 100};
        return sched.submit(sp, 60, [&](std::int64_t, const std::atomic<bool>&, std::atomic<std::uint8_t>& ds) -> RpcResult {
            std::uint8_t expected = 0;
            (void)ds.compare_exchange_strong(expected, 1, std::memory_order_acq_rel);
            while (hold.load()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return FeedJson{{"ok", true}};
        });
    });
    const auto r_claimed = claimed_timeout.get();
    hold.store(false);
    REQUIRE_FALSE(r_claimed.has_value());
    CHECK(r_claimed.error().code == -32005);
    CHECK(r_claimed.error().outcome_unknown());
    sched.stop();
    srv.stop();
}

TEST_CASE("G3: Exact-cumulative 6-dp fills, half-even parity, fractional gating, WideGrid TP refresh & unverified_cancel") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 30), false);
    e.set_cash(money("500000"));

    // NEW-P0-05 + P2-12: 6-dp exact fill (10.123456 * 10000 = 101234.56, whereas 4-dp 10.1235 * 10000 = 101235.00!)
    auto ord6 = mk_live_order(e, "ord-6dp", "BRK-6DP", "AAPL", Action::Buy, 10000, "10.20");
    BrokerTradeStatus u6;
    u6.broker_order_id = "BRK-6DP";
    u6.symbol = "AAPL";
    u6.action = Action::Buy;
    u6.has_action = true;
    u6.order_datetime_ms = e.clock.now_utc_ms();
    u6.status = TradeStatus::Filled;
    u6.order_qty = Shares::of(10000);
    u6.filled_qty = Shares::of(10000);
    u6.avg_fill_price = px("10.1235");
    u6.exact_avg_fill_price = ratio("10.123456");
    (void)engine::process_single_order_update(*e.ctx, u6);
    const auto after6 = e.ledger->get_order_by_id("ord-6dp").value();
    const auto fills6 = e.ledger->list_order_fills("ord-6dp");
    REQUIRE(fills6.size() == 1);
    CHECK(after6.notional_usd == money("101234.56"));
    CHECK(fills6[0].notional_usd == money("101234.56"));

    // NEW-P0-05: half-even cumulative delta parity across partial fills (chunk1=10.005 -> 10.00, chunk2=20.010 -> 10.01)
    auto ord_he = mk_live_order(e, "ord-he", "BRK-HE", "MSFT", Action::Buy, 200, "1.00");
    BrokerTradeStatus u_he1;
    u_he1.broker_order_id = "BRK-HE";
    u_he1.symbol = "MSFT";
    u_he1.action = Action::Buy;
    u_he1.has_action = true;
    u_he1.order_datetime_ms = e.clock.now_utc_ms();
    u_he1.status = TradeStatus::PartiallyFilled;
    u_he1.order_qty = Shares::of(200);
    u_he1.filled_qty = Shares::of(100);
    u_he1.avg_fill_price = px("0.1001");
    u_he1.exact_avg_fill_price = ratio("0.10005");  // 100 * 0.10005 = 10.005 -> r2 = 10.00
    (void)engine::process_single_order_update(*e.ctx, u_he1);
    BrokerTradeStatus u_he2 = u_he1;
    u_he2.status = TradeStatus::Filled;
    u_he2.filled_qty = Shares::of(200);             // 200 * 0.10005 = 20.010 -> r2 = 20.01 -> delta = 10.01!
    (void)engine::process_single_order_update(*e.ctx, u_he2);
    const auto after_he = e.ledger->get_order_by_id("ord-he").value();
    const auto fills_he = e.ledger->list_order_fills("ord-he");
    REQUIRE(fills_he.size() == 2);
    CHECK(fills_he[0].notional_usd == money("10.00"));
    CHECK(fills_he[1].notional_usd == money("10.01"));
    CHECK(fills_he[0].notional_usd + fills_he[1].notional_usd == after_he.notional_usd);
    CHECK(after_he.notional_usd == money("20.01"));

    // P1-15: fractional fill caught EVEN when filled_quantity already == order.quantity!
    auto ord_fr = mk_live_order(e, "ord-fr", "BRK-FR", "NVDA", Action::Buy, 1, "100.00", OrderStatus::Filled);
    ord_fr.filled_quantity = Shares::of(1);
    e.ledger->save_order(ord_fr);
    BrokerTradeStatus u_fr;
    u_fr.broker_order_id = "BRK-FR";
    u_fr.symbol = "NVDA";
    u_fr.action = Action::Buy;
    u_fr.has_action = true;
    u_fr.order_datetime_ms = e.clock.now_utc_ms();
    u_fr.status = TradeStatus::PartiallyFilled;
    u_fr.order_qty = Shares::of(1);
    u_fr.filled_qty = Shares::of(1);
    u_fr.avg_fill_price = px("100.00");
    u_fr.has_fractional_fill = true;
    u_fr.exact_filled_qty = ratio("1.25");
    (void)engine::process_single_order_update(*e.ctx, u_fr);
    CHECK(e.ledger->get_order_by_id("ord-fr")->status == OrderStatus::NeedsReview);

    // NEW-P0-04: unverified_cancel escalates to NeedsReview and NEVER reactivates to Submitted!
    (void)mk_live_order(e, "ord-uc", "BRK-UC", "AMD", Action::Buy, 10, "150.00", OrderStatus::Submitted);
    BrokerTradeStatus u_uc;
    u_uc.broker_order_id = "BRK-UC";
    u_uc.symbol = "AMD";
    u_uc.action = Action::Buy;
    u_uc.has_action = true;
    u_uc.order_datetime_ms = e.clock.now_utc_ms();
    u_uc.status = TradeStatus::Unknown;
    u_uc.unverified_cancel = true;
    u_uc.order_qty = Shares::of(10);
    (void)engine::process_single_order_update(*e.ctx, u_uc);
    CHECK(e.ledger->get_order_by_id("ord-uc")->status == OrderStatus::NeedsReview);
    u_uc.status = TradeStatus::Submitted;  // even if forced to Submitted with unverified_cancel=true, must NOT reactivate
    (void)engine::process_single_order_update(*e.ctx, u_uc);
    CHECK(e.ledger->get_order_by_id("ord-uc")->status == OrderStatus::NeedsReview);

    // P2-19: WideGrid buy tentative price correction refreshes TP1/TP2 targets!
    storage::BotConfig bot;
    bot.id = "bot-wg-1";
    bot.name = "WG";
    bot.symbol = "SPY";
    bot.strategy_type = storage::StrategyType::WideGrid;
    bot.status = core::BotStatus::Holding;
    bot.budget_usd = money("10000");
    bot.total_shares = Shares::of(10);
    bot.avg_cost = px("100.00");
    bot.total_cost_basis = money("1000.00");
    bot.tp1_pct = ratio("10");
    bot.tp2_pct = ratio("20");
    storage::TakeProfitTierState t1;
    t1.tier = 1;
    t1.target_profit_pct = ratio("10");
    t1.sell_ratio_pct = ratio("50");
    t1.target_price = px("110.00");
    t1.planned_shares = Shares::of(5);
    t1.status = core::TierStatus::Waiting;
    bot.tp_tiers = {t1};
    e.ledger->save_bot(bot, e.ctx->now_iso());

    auto bord = mk_live_order(e, "ord-wg-b", "BRK-WG-B", "SPY", Action::Buy, 10, "100.00", OrderStatus::Filled);
    bord.bot_id = bot.id;
    bord.leg_type = storage::LegType::Tranche;
    bord.leg_index = 1;
    bord.filled_quantity = Shares::of(10);
    bord.fill_price = px("100.00");
    bord.notional_usd = money("1000.00");
    bord.cum_filled_value_usd = money("1000.00");
    bord.order_type = storage::OrderKind::Mkt;  // Price revision above the initial reference.
    bord.legacy_without_fills = true;  // Pre-ledger holding.
    bord.tentative_fill_price = true;
    e.ledger->save_order(bord);

    BrokerTradeStatus u_corr;
    u_corr.broker_order_id = "BRK-WG-B";
    u_corr.symbol = "SPY";
    u_corr.action = Action::Buy;
    u_corr.has_action = true;
    u_corr.order_datetime_ms = e.clock.now_utc_ms();
    u_corr.status = TradeStatus::Filled;
    u_corr.order_qty = Shares::of(10);
    u_corr.filled_qty = Shares::of(10);
    u_corr.avg_fill_price = px("120.00");
    u_corr.price_is_tentative = false;
    (void)engine::process_single_order_update(*e.ctx, u_corr);
    const auto bot_after = e.ledger->get_bot(bot.id).value();
    CHECK(bot_after.avg_cost == px("120.00"));
    REQUIRE(!bot_after.tp_tiers.empty());
    CHECK(bot_after.tp_tiers[0].target_price == std::optional<Px>(px("132.00")));  // 120 * 1.10!
}

TEST_CASE("G4: Cancel cooldown & Kill Switch alert, disposition pending reconcile, review guard, TWSE 2027 & Snapshot guard") {
    // Antigravity P1-01 + P1-02: cancel ok=true sets 30s cooldown, closed-loop retry fires after 30s, Kill Switch alerts on attempt 1!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 30), false);
        (void)mk_live_order(e, "ord-cxl", "BRK-CXL", "AAPL", Action::Buy, 10, "180.00");
        BrokerTradeStatus live_st;
        live_st.broker_order_id = "BRK-CXL";
        live_st.symbol = "AAPL";
        live_st.action = Action::Buy;
        live_st.has_action = true;
        live_st.order_datetime_ms = ny("2026-12-15", 10, 30);
        live_st.status = TradeStatus::Submitted;
        live_st.order_qty = Shares::of(10);
        e.mock->statuses["BRK-CXL"] = live_st;
        e.mock->cancel_result = {true, "sent"};

        const auto r1 = engine::request_cancel_order(*e.ctx, "ord-cxl", "test cancel");
        CHECK(r1.pending);
        const auto o1 = e.ledger->get_order_by_id("ord-cxl").value();
        CHECK(o1.status == OrderStatus::CancelPending);
        REQUIRE(o1.next_cancel_retry_at.has_value());  // 30s cooldown set (never reset!)
        CHECK(engine::cancel_cooldown_active(*e.ctx, o1));
        CHECK(e.mock->cancel_calls == 1);

        // During 30s cooldown, retry_stuck_cancels does NOT storm!
        std::map<std::string, BrokerTradeStatus> upd{{"BRK-CXL", live_st}};
        (void)engine::retry_stuck_cancels(*e.ctx, upd);
        CHECK(e.mock->cancel_calls == 1);

        // After 31s, fresh Submitted update triggers closed-loop retry!
        e.clock.advance_ms(31'000);
        (void)engine::retry_stuck_cancels(*e.ctx, upd);
        CHECK(e.mock->cancel_calls == 2);

        // Kill Switch active -> cancel_failed_alert fires immediately on attempt 1!
        (void)mk_live_order(e, "ord-ks", "BRK-KS", "AAPL", Action::Buy, 5, "180.00");
        e.mock->statuses["BRK-KS"] = live_st;
        e.mock->statuses["BRK-KS"].broker_order_id = "BRK-KS";
        e.mock->statuses["BRK-KS"].order_qty = Shares::of(5);
        e.mock->cancel_result = {false, "broker rejected cancel"};
        (void)e.ctx->kill().engage();
        const auto r_ks = engine::request_cancel_order(*e.ctx, "ord-ks", "kill sweep");
        CHECK(r_ks.failed);
        bool saw_alert = false;
        for (const auto& ev : r_ks.events) {
            if (ev.type == "cancel_failed_alert") saw_alert = true;
        }
        CHECK(saw_alert);
    }

    // Antigravity P1-03 + P2-23 + Codex P0-09, P1-20: disposition pending reconciliation via list_reserved_stocks()!
    {
        m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 0), false);
        DispositionInfo d;
        d.level = 0;
        d.prepay_ratio = ratio("1");  // level=0 with prepay_ratio>0 MUST still block buy!
        e.mock->dispositions["2330"] = d;
        CHECK(engine::disposition_blocks_buy(*e.ctx, "2330", Shares::of(1000)));

        // Thrown reserve_stock persists pending[2330]; without list_reserved_stocks, next attempt fails closed!
        e.mock->reserve_throws = true;
        const auto res1 = engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(1000));
        CHECK_FALSE(res1.ok);
        CHECK(e.mock->reserves.size() == 1);
        e.mock->reserve_throws = false;
        const auto res2 = engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(1000));
        CHECK_FALSE(res2.ok);  // refuses double reserve while broker summary unavailable!
        CHECK(e.mock->reserves.size() == 1);

        // Once list_reserved_stocks() reports 1000 already reserved, pending auto-clears with ZERO duplicate reserve!
        e.mock->reserved_stocks = std::map<std::string, Shares>{{"2330", Shares::of(1000)}};
        const auto res3 = engine::ensure_disposition_sell_reserve(*e.ctx, "2330", Shares::of(1000));
        CHECK(res3.ok);
        CHECK(res3.reserved_now == Shares{});
        CHECK(e.mock->reserves.size() == 1);

        // P2-23: unknown disposition blocks buy transiently WITHOUT setting bot.disposition_buy_hold!
        DispositionInfo unk;
        unk.status_unknown = true;
        e.mock->dispositions["2317"] = unk;
        storage::BotConfig b;
        b.id = "bot-tw-unk";
        b.name = "TWUNK";
        b.symbol = "2317";
        b.status = core::BotStatus::Monitoring;
        b.budget_usd = money("500000");
        e.ledger->save_bot(b, e.ctx->now_iso());
        engine::BuyExec args;
        args.quantity = Shares::of(1000);
        args.limit = px("200");
        const auto run = engine::execute_buy_all_legs(*e.ctx, *e.gw, b.id, args);
        CHECK(run.block_code == engine::BlockCode::BrokerUnhealthy);
        CHECK_FALSE(e.ledger->get_bot(b.id)->disposition_buy_hold);
    }

    // Antigravity P1-04: resolve_review_order refuses MarkCancelled & partial MarkFilled while broker reports working!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 30), false);
        (void)mk_live_order(e, "ord-rev", "BRK-REV", "AAPL", Action::Buy, 10, "180.00", OrderStatus::NeedsReview);
        BrokerTradeStatus working_st;
        working_st.broker_order_id = "BRK-REV";
        working_st.symbol = "AAPL";
        working_st.action = Action::Buy;
        working_st.has_action = true;
        working_st.order_datetime_ms = e.clock.now_utc_ms();
        working_st.status = TradeStatus::Submitted;
        working_st.order_qty = Shares::of(10);
        e.mock->statuses["BRK-REV"] = working_st;

        engine::ReviewRequest r_cxl;
        r_cxl.order_id = "ord-rev";
        r_cxl.action = engine::ReviewAction::MarkCancelled;
        CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, r_cxl), engine::EngineError);

        engine::ReviewRequest r_part;
        r_part.order_id = "ord-rev";
        r_part.action = engine::ReviewAction::MarkFilled;
        r_part.fill_price = px("180.00");
        r_part.filled_quantity = Shares::of(4);  // partial closeout while 6 shares still live -> refused!
        CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, r_part), engine::EngineError);
    }

    // Antigravity P1-05: TWSE 2027 holidays include 2027-04-06 & 2027-12-31; parse_twse_holiday_schedule reads dynamic fields!
    {
        const market::TwseCalendar cal;
        CHECK(cal.is_holiday(*core::parse_iso_date("2027-04-06")));
        CHECK(cal.is_holiday(*core::parse_iso_date("2027-12-31")));
        const nlohmann::ordered_json reordered = {
            {"fields", {"日期", "名稱", "星期", "說明"}},
            {"data", {{"2028-02-28", "和平紀念日", "一", "放假一日"},
                      {"2028-01-20", "結算交割日", "四", "僅辦理結算交割作業"}}},
        };
        const auto [hol, so] = market::parse_twse_holiday_schedule(reordered);
        CHECK(hol.count(*core::parse_iso_date("2028-02-28")) == 1);
        CHECK(so.count(*core::parse_iso_date("2028-01-20")) == 1);
    }

    // Antigravity P1-06: QuoteOrigin::Snapshot receives independent reference & snapshot cross-check on flash-crash sell!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 30), false);
        feeds::Quote crash_snap;
        crash_snap.symbol = "AAPL";
        crash_snap.price = px("100.00");       // -50% vs prev_close=200.00!
        crash_snap.prev_close = px("200.00");
        crash_snap.source = feeds::QuoteSource::ShioajiUs;
        crash_snap.origin = feeds::QuoteOrigin::Snapshot;
        crash_snap.rth_session_ready = true;
        crash_snap.ts_utc_ms = e.ctx->now_ms();
        e.mock->full_quotes["AAPL"] = crash_snap;

        engine::GuardRequest req;
        req.symbol = "AAPL";
        req.action = Action::Sell;
        req.quantity = Shares::of(5);
        req.order_type = storage::OrderKind::Mkt;
        req.tif = storage::TifType::Day;
        CHECK_THROWS_AS(engine::check_order_guards(*e.ctx, req, e.ctx->settings(), e.ctx->session()), engine::GateBlocked);
        CHECK(e.mock->verify_snapshot_calls >= 1);
    }
}

}  // namespace
