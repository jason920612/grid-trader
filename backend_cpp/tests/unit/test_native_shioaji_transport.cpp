// Qualification test suite for zero-Python C++20 NativeShioajiTransport (Shioaji v1.8.1 HTTP + SSE).
#include "doctest_include.hpp"

#include "api/server_args.hpp"
#include "broker/native/native_http_client.hpp"
#include "broker/native/native_protocol.hpp"
#include "broker/native/native_report_identity.hpp"
#include "broker/native/native_sse.hpp"
#include "broker/native/native_transport.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "broker/us_halt_book.hpp"
#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "m3_mock_http.hpp"
#include "native_mock_v181.hpp"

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

namespace {

core::Px px(const char* s) { return core::parse_px(s).value(); }

BrokerOrderRequest make_req(const char* sym, core::Action a, std::int64_t qty, const char* limit, core::Market m,
                            TifType tif = TifType::Day, core::OrderType ot = core::OrderType::Lmt,
                            std::string custom = {}) {
    BrokerOrderRequest r;
    r.symbol = core::Symbol(sym);
    r.action = a;
    r.quantity = core::Shares::of(qty);
    r.order_type = ot;
    r.tif = tif;
    r.custom_field = std::move(custom);
    if (limit != nullptr) {
        r.limit_price = core::OrderPx::snap(px(limit), m == core::Market::TW ? px("0.01") : px("0.0001"), core::Round::HalfEven).value();
    }
    return r;
}

}  // namespace

TEST_SUITE("native.shioaji.v181") {

TEST_CASE("TC01: Pure ADR 0003 report identity, ADR 0004/US cancel verifiers, UsHaltBook, reserve & CLI") {
    NativeReportIdentity rid(1'500);
    const std::string big1 = "v1:SO:C6U5mMWBd:BOKZbRr:999999999999999999999999999";
    const std::string big2 = "v1:SO:C6U5mMWBd:BOKZbRr:1000000000000000000000000000";
    const std::string big4 = "v1:SO:C6U5mMWBd:BOKZbRr:1000000000000000000000000002";
    const std::string big3 = "v1:SO:C6U5mMWBd:BOKZbRr:1000000000000000000000000001";
    CHECK(rid.observe("", 100) == ReportIdOutcome::Untrackable);
    CHECK(rid.observe(big1, 100) == ReportIdOutcome::Baseline);
    CHECK(rid.observe(big1, 101) == ReportIdOutcome::Duplicate);
    CHECK(rid.observe(big2, 102) == ReportIdOutcome::InOrder);
    CHECK(rid.observe(big4, 1000) == ReportIdOutcome::GapOpened);
    CHECK(rid.has_open_gaps());
    CHECK(rid.poll_expired_gaps(2000).empty());
    CHECK(rid.observe(big3, 2100) == ReportIdOutcome::LateFill);
    CHECK_FALSE(rid.has_open_gaps());
    CHECK(rid.observe("v1:SO:C6U5mMWBd:BOKZbRr:1000000000000000000000000005", 3000) == ReportIdOutcome::GapOpened);
    CHECK(rid.poll_expired_gaps(4600).size() == 1);
    CHECK(rid.poll_expired_gaps(5000).empty());

    AccountSelector s_acct{"S", "9A95", "0123456", "P0001", true};
    const core::Ratio q1 = core::Ratio::from_units(1);
    const FeedJson tw234 = tw_trade_json("T1", "Submitted", 1, 0, 1, "SQ1", "OR1", "GT1", 0);
    CHECK(verify_tw_cancel_evidence(q1, {}, {}, tw234, s_acct, "T1", true) == CancelVerifyOutcome::ConfirmedCancelled);
    CHECK(verify_tw_cancel_evidence(q1, {}, {}, tw234, s_acct, "T1", false) == CancelVerifyOutcome::Unconfirmed);
    CHECK(verify_tw_cancel_evidence(q1, {}, {}, tw_trade_json("T1", "PendingSubmit", 1, 0, 1), s_acct, "T1", true) ==
          CancelVerifyOutcome::Unconfirmed);
    CHECK(verify_tw_cancel_evidence(core::Ratio::from_units(2), {}, {}, tw_trade_json("T1", "Submitted", 2, 0, 1), s_acct,
                                    "T1", true) == CancelVerifyOutcome::Unconfirmed);

    AccountSelector h_acct{"H", "9A95", "0123456", "P0001", true};
    const core::Ratio q10 = core::Ratio::from_units(10);
    CHECK(verify_us_cancel_evidence(q10, {}, {}, us_trade_json("U1", "Submitted", "10", "0", "10"), h_acct, "U1", true) ==
          CancelVerifyOutcome::Unconfirmed);
    CHECK(verify_us_cancel_evidence(q10, core::Ratio::from_units(2), {}, us_trade_json("U1", "Inactive", "10", "2", "8"),
                                    h_acct, "U1", true) == CancelVerifyOutcome::ConfirmedCancelled);
    CHECK(verify_us_cancel_evidence(q10, {}, {}, us_trade_json("U1", "Filled", "10", "10", "0"), h_acct, "U1", true) ==
          CancelVerifyOutcome::Filled);

    UsHaltBook hb;
    hb.note_symbol_exchange("AAPL", "NASDAQ");
    hb.note_symbol_exchange("IBM", "NYSE");
    hb.apply_event("Exchange", "NASDAQ", "", true);
    hb.apply_event("Exchange", "NYSE", "", true);
    CHECK(hb.is_halted("AAPL"));
    CHECK(hb.is_halted("IBM"));
    CHECK(hb.is_halted("UNKNOWN_EX"));
    hb.apply_event("Exchange", "NASDAQ", "", false);
    CHECK_FALSE(hb.is_halted("AAPL"));
    CHECK(hb.is_halted("IBM"));
    hb.apply_event("Market", "", "", true);
    hb.apply_event("Symbol", "NASDAQ", "AAPL", false);
    CHECK(hb.is_halted("AAPL"));

    // P0-09 strict reserve_stock response verification: non-canonical shapes MUST fail closed!
    CHECK_FALSE(parse_reserve_response(FeedJson::object()).first);
    CHECK_FALSE(parse_reserve_response(FeedJson{{"response", FeedJson{{"status", false}, {"info", "no shares"}}}}).first);
    CHECK_FALSE(parse_reserve_response(FeedJson{{"success", true}}).first);
    CHECK_FALSE(parse_reserve_response(FeedJson{{"status", 0}}).first);
    CHECK_FALSE(parse_reserve_response(FeedJson{{"status", "accepted"}}).first);
    CHECK_FALSE(parse_reserve_response(FeedJson{{"status", false}, {"response", FeedJson{{"status", true}}}}).first);
    CHECK(parse_reserve_response(FeedJson{{"response", FeedJson{{"status", true}, {"info", "ok"}}}}).first);

    // P0-05 & P1-01 & P1-14 & P1-16 pure guards:
    CHECK_FALSE(immediate_place_rejection(FeedJson{{"order_id", ""}, {"status", "Failed"}, {"msg", "price out of band"}}).has_value());
    CHECK(immediate_place_rejection(FeedJson{{"order_id", ""}, {"status", "Failed"},
        {"trade", native_test::tw_trade_json("", "Failed", 1, 0, 0)}}).has_value());
    CHECK_FALSE(immediate_place_rejection(FeedJson{{"order_id", ""}, {"status", "Failed"}, {"deal_quantity", 1}}).has_value());
    CHECK_FALSE(immediate_place_rejection(FeedJson{{"order_id", ""}, {"status", "Failed"},
                                                   {"deals", FeedJson::array({FeedJson{{"quantity", "1"}}})}})
                    .has_value());
    CHECK_FALSE(inspect_cancel_response(FeedJson{{"status", "CancelPending"}}).first.has_value());
    CHECK(inspect_cancel_response(FeedJson{{"status", "Cancelled"}}).first == true);
    CHECK_FALSE(wire_int(FeedJson("123.5")).has_value());
    CHECK(wire_int(FeedJson("123.00")) == std::optional<std::int64_t>(123));
    CHECK_FALSE(parse_us_balance(FeedJson{{"currency", "USD"}, {"status", "Fetched"}, {"acc_balance", "500"}},
                                 FeedJson::array())
                    .has_value());
    CHECK_FALSE(parse_us_balance(
                    FeedJson::array({FeedJson{{"currency", "USD"}, {"status", "Fetched"}, {"buying_power", "10"}, {"balance", "10"}},
                                     FeedJson{{"currency", "USD"}, {"status", "Fetched"}, {"buying_power", "20"}, {"balance", "20"}}}),
                    FeedJson::array())
                    .has_value());
    // P1-01 US partial-fill + cancel idempotency (2 filled + 8 cancelled, broker reports status="Filled")
    CHECK(verify_us_cancel_evidence(q10, core::Ratio::from_units(2), core::Ratio::from_units(8),
                                    us_trade_json("U1", "Filled", "10", "2", "8"), h_acct, "U1", true) ==
          CancelVerifyOutcome::ConfirmedCancelled);
    // P0-10 monotonic seq gating on UsHaltBook: older resume NEVER clears newer halt!
    UsHaltBook seq_hb;
    seq_hb.apply_event("Symbol", "NASDAQ", "NVDA", true, 20);
    seq_hb.apply_event("Symbol", "NASDAQ", "NVDA", false, 15);
    CHECK(seq_hb.is_halted("NVDA"));
    seq_hb.apply_event("Symbol", "NASDAQ", "NVDA", false, 21);
    CHECK_FALSE(seq_hb.is_halted("NVDA"));

    const storage::EnvLookup empty_env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
    const auto defaults = api::parse_server_args({"gridtrader_cpp"}, empty_env);
    REQUIRE(std::holds_alternative<api::ServerArgs>(defaults));
    CHECK(std::get<api::ServerArgs>(defaults).shioaji_transport == ShioajiTransportKind::Python);
    const auto parsed =
        api::parse_server_args({"gridtrader_cpp", "--shioaji-transport=http", "--shioaji-bin", "/opt/shioaji"}, empty_env);
    REQUIRE(std::holds_alternative<api::ServerArgs>(parsed));
    CHECK(std::get<api::ServerArgs>(parsed).shioaji_transport == ShioajiTransportKind::Http);
    CHECK(std::get<api::ServerArgs>(parsed).shioaji_bin == "/opt/shioaji");
    const auto bad_parsed = api::parse_server_args({"gridtrader_cpp", "--shioaji-transport=grpc"}, empty_env);
    CHECK(std::holds_alternative<api::ServerArgsError>(bad_parsed));
}

TEST_CASE("TC02-TC06: End-to-end TW + US brokers over NativeShioajiTransport with mock v1.8.1 HTTP+SSE") {
    MockShioajiV181Server srv;
    core::ManualClock clock(core::from_taipei({core::parse_iso_date("2026-12-15").value(), {9, 30, 0, 0}}), 1'000'000);
    {
        NativeTransportOptions bad_live;
        bad_live.tier = SidecarTier::Live;
        bad_live.base_url_override = srv.base_url();
        NativeShioajiTransport live_t(bad_live, clock);
        CHECK_FALSE(live_t.start().has_value());
    }

    std::mutex st_mu;
    std::atomic<int> place_hits{0};
    std::atomic<int> sub_trade_s_hits{0};
    std::atomic<int> sub_trade_h_hits{0};
    bool s_already_subscribed = false;
    bool h_already_subscribed = false;
    std::string next_place_mode = "ok";
    std::string settlement_mode = "ok";
    std::string reserve_mode = "ok";
    FeedJson active_tw_trades = FeedJson::array();
    FeedJson active_us_trades = FeedJson::array();

    srv.set_handler([&](const RecordedRequest& r) -> MockResponse {
        const std::lock_guard<std::mutex> lk(st_mu);
        if (r.method == "GET" && r.path == "/api/v1/info") {
            return {200, FeedJson{{"name", "Shioaji API Server"}, {"version", "1.8.1"}, {"simulation", true}, {"instance_id", srv.instance_id()}}.dump()};
        }
        if (r.method == "GET" && r.path == "/api/v1/health") {
            return {200, FeedJson{{"status", "healthy"}, {"version", "1.8.1"}, {"instance_id", srv.instance_id()}, {"token_stale", false}, {"ca_expired", false}}.dump()};
        }
        if (const auto it = r.headers.find("authorization"); it == r.headers.end() || it->second != "Bearer KEY1:SEC1") {
            return {401, R"({"code":401,"message":"Unauthorized"})"};
        }
        if (r.method == "GET" && r.path == "/api/v1/auth/accounts") return {200, default_accounts_json().dump()};
        if (r.method == "POST" && r.path == "/api/v1/order/trade_cache_health") {
            const auto j = feeds::parse_feed_json(r.body);
            const bool subbed = (wire_str(field(j, "account_type")) == "H") ? h_already_subscribed : s_already_subscribed;
            return subbed ? MockResponse{200, R"({"state":"Healthy","reasons":[]})"}
                          : MockResponse{200, R"({"state":"Degraded","reasons":[{"event_type":"StockOrder","reason":"NotSubscribed"}]})"};
        }
        if (r.method == "POST" && r.path == "/api/v1/auth/subscribe_trade") {
            const auto j = feeds::parse_feed_json(r.body);
            if (wire_str(field(j, "account_type")) == "H") { ++sub_trade_h_hits; h_already_subscribed = true; }
            else { ++sub_trade_s_hits; s_already_subscribed = true; }
            return {200, FeedJson{{"account", j}, {"subscribe_trade", true}, {"ts", 1797300000}}.dump()};
        }
        if (r.method == "POST" && r.path == "/api/v1/stream/subscribe/halt_stk_us") return {200, R"({"success":true})"};
        if (r.method == "GET" && r.path == "/api/v1/stream/us_halts") {
            return {200, R"({"subscribed":true,"last_seq":10,"gaps":0,"ignored":0,"halts":[]})"};
        }
        if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts/2330/info", 0) == 0) {
            return {200, FeedJson{{"dataset", "TW/STK"}, {"security_type", "STK"}, {"region", "TW"}, {"exchange", "TSE"},
                                  {"code", "2330"}, {"reference", "600"}, {"limit_up", "660"}, {"limit_down", "540"},
                                  {"update_date", "2026-12-15"}, {"trading_suspended", false}, {"disposition_level", 0}}.dump()};
        }
        if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts/2330", 0) == 0) {
            return {200, FeedJson{{"security_type", "STK"}, {"region", "TW"}, {"exchange", "TSE"}, {"code", "2330"},
                                  {"reference", "600"}, {"limit_up", "660"}, {"limit_down", "540"}, {"update_date", "2026-12-15"}}.dump()};
        }
        if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts/AAPL", 0) == 0) {
            return {200, FeedJson{{"security_type", "STK"}, {"region", "US"}, {"exchange", "NASDAQ"}, {"code", "AAPL"}}.dump()};
        }
        if (r.method == "POST" && r.path == "/api/v1/data/snapshots") {
            const auto j = feeds::parse_feed_json(r.body);
            FeedJson out = FeedJson::array();
            for (const auto& c : field(j, "contracts")) {
                if (wire_str(field(c, "region")) == "TW") {
                    out.push_back(FeedJson{{"region", "TW"}, {"code", "2330"}, {"exchange", "TSE"},
                                           {"datetime", "2026-12-15T09:30:00"}, {"open", 600}, {"close", 605},
                                           {"volume", 10}, {"total_volume", 500}});
                } else {
                    out.push_back(FeedJson{{"region", "US"}, {"security_type", "STK"}, {"code", "AAPL"}, {"exchange", "NASDAQ"},
                                           {"ts", clock.now_utc_ms() * 1'000'000LL}, {"open", 180.0}, {"close", 181.25},
                                           {"last_price", 181.25}, {"session", "Regular"}, {"tradable_status", 1}});
                }
            }
            return {200, out.dump()};
        }
        if (r.method == "POST" && (r.path == "/api/v1/stream/subscribe" || r.path == "/api/v1/stream/unsubscribe")) {
            return {200, R"({"success":true,"message":""})"};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/place_order") {
            ++place_hits;
            const auto j = feeds::parse_feed_json(r.body);
            const bool is_us = wire_str(field(field(j, "contract"), "region")) == "US";
            if (next_place_mode == "http409") {
                return {409, R"({"code":409,"message":"OrderOutcomeUnknown: gateway timeout","details":{"error_code":"OrderOutcomeUnknown"}})"};
            }
            if (next_place_mode == "http400_unknown") {
                return {400, R"({"code":400,"message":"OrderOutcomeUnknown: legacy wrapper"})"};
            }
            if (next_place_mode == "missing_inst") {
                MockResponse mr{200, tw_trade_json("T-NOINST", "Submitted", 1, 0, 0).dump()};
                mr.send_instance_header = false;
                return mr;
            }
            if (next_place_mode == "failed_empty_id") {
                return {200, (is_us ? us_trade_json("", "Failed", "5", "0", "0") : tw_trade_json("", "Failed", 1, 0, 0)).dump()};
            }
            if (next_place_mode == "wrong_ccy") {
                return {200, us_trade_json("U-BADCCY", "Submitted", "5", "0", "0", FeedJson::array(), "TWD").dump()};
            }
            if (is_us) {
                const FeedJson tr = us_trade_json("U-ORD-1", "Submitted", "5", "0", "0");
                active_us_trades = FeedJson::array({tr});
                return {200, tr.dump()};
            }
            const FeedJson tr = tw_trade_json("T-ORD-1", "Submitted", 1, 0, 0, "SQ1", "OR1",
                                              wire_str(field(field(j, "stock_order"), "custom_field")));
            active_tw_trades = FeedJson::array({tr});
            return {200, tr.dump()};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/trades") {
            const auto j = feeds::parse_feed_json(r.body);
            return {200, (wire_str(field(j, "account_type")) == "H" ? active_us_trades : active_tw_trades).dump()};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/cancel_order") {
            const auto j = feeds::parse_feed_json(r.body);
            const FeedJson tr = tw_trade_json(wire_str(field(j, "trade_id")), "Submitted", 1, 0, 1, "SQ1", "OR1", "GT12AB", 0);
            active_tw_trades = FeedJson::array({tr});
            return {200, tr.dump()};
        }
        if (r.method == "POST" && r.path == "/api/v1/portfolio/settlements") {
            if (settlement_mode == "http502") return {502, R"({"code":502,"message":"ServerError: settlements 502 GTRA"})"};
            if (settlement_mode == "null") return {200, "null"};
            return {200, "[]"};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/reserve_stock") {
            const int sh = (reserve_mode == "mismatch_share") ? 500 : 1000;
            return {200, FeedJson{{"contract", {{"security_type", "STK"}, {"exchange", "TSE"}, {"code", "2330"}}},
                                  {"account", {{"account_type", "S"}, {"broker_id", "9A95"}, {"account_id", "0123456"}}},
                                  {"share", sh}, {"status", true}, {"info", "reserved"}}.dump()};
        }
        return {404, R"({"code":404,"message":"unhandled mock path"})"};
    });

    NativeTransportOptions opts;
    opts.tier = SidecarTier::Sim;
    opts.base_url_override = srv.base_url();
    opts.watchdog = false;
    opts.timing.tw_cancel_poll_step_ms = 20;
    opts.timing.tw_cancel_poll_window_ms = 100;
    opts.timing.us_cancel_delays_ms[0] = 20;
    opts.timing.us_cancel_delays_ms[1] = 20;
    opts.timing.us_cancel_delays_ms[2] = 20;

    auto transport = std::make_shared<NativeShioajiTransport>(opts, clock);
    const auto hello = transport->start();
    REQUIRE(hello.has_value());
    CHECK(wire_str(field(*hello, "transport")) == "http");
    CHECK(transport->generation() == 1);

    m3test::MockHttp free_http;
    market::TwseCalendarRegistry cal;
    market::QuoteBoard board;
    feeds::MarketDataProvider md_tw(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, free_http, clock, cal, nullptr, &board);
    feeds::MarketDataProvider md_us(feeds::MdpOptions{core::Market::US, 60'000, false, false}, free_http, clock, cal, nullptr, &board);
    SessionPool pool;

    ShioajiCredentials creds{"KEY1", "SEC1", "", "", "P0001", true};
    ShioajiTWBroker tw({transport, md_tw, board, clock, cal, pool}, creds);
    ShioajiUSBroker us({transport, md_us, board, clock, cal, pool}, creds);

    REQUIRE(tw.connect().connected);
    CHECK(transport->generation() == 1);
    REQUIRE(us.connect().connected);
    CHECK(sub_trade_s_hits.load() == 1);
    CHECK(sub_trade_h_hits.load() == 1);
    REQUIRE(srv.wait_sse_clients(1, 5'000));
    CHECK(transport->halt_coverage_ok());

    srv.clear_recorded();
    auto tw_ord = tw.place_order(make_req("2330", core::Action::Buy, 1000, "600", core::Market::TW, TifType::Rod,
                                          core::OrderType::Lmt, "GT12AB"));
    REQUIRE(tw_ord.status == OrderOutcome::Submitted);
    CHECK(tw_ord.broker_order_id == "T-ORD-1");
    bool saw_tw_place = false;
    for (const auto& rec : srv.recorded()) {
        if (rec.path == "/api/v1/order/place_order") {
            saw_tw_place = true;
            CHECK(rec.headers.at("content-type") == "application/json");
            CHECK(rec.headers.at("authorization") == "Bearer KEY1:SEC1");
            const auto b = feeds::parse_feed_json(rec.body);
            CHECK(wire_str(field(field(b, "stock_order"), "custom_field")) == "GT12AB");
            CHECK(wire_str(field(field(b, "stock_order"), "order_cond")) == "Cash");
            CHECK(field(field(b, "stock_order"), "price").is_string());
        }
    }
    CHECK(saw_tw_place);

    srv.clear_recorded();
    auto us_ord = us.place_order(make_req("AAPL", core::Action::Buy, 5, "180.25", core::Market::US, TifType::Day));
    REQUIRE(us_ord.status == OrderOutcome::Submitted);
    bool saw_us_place = false;
    for (const auto& rec : srv.recorded()) {
        if (rec.path == "/api/v1/order/place_order") {
            saw_us_place = true;
            const auto b = feeds::parse_feed_json(rec.body);
            const FeedJson& so = field(b, "stock_order");
            CHECK(wire_str(field(so, "currency")) == "USD");
            CHECK_FALSE(so.contains("order_lot"));
            CHECK_FALSE(so.contains("order_cond"));
            CHECK_FALSE(so.contains("daytrade_short"));
            CHECK_FALSE(so.contains("custom_field"));
        }
    }
    CHECK(saw_us_place);

    { const std::lock_guard<std::mutex> lk(st_mu); next_place_mode = "failed_empty_id"; }
    CHECK(tw.place_order(make_req("2330", core::Action::Buy, 1000, "600", core::Market::TW, TifType::Rod)).status ==
          OrderOutcome::Rejected);
    CHECK(us.place_order(make_req("AAPL", core::Action::Buy, 5, "180.25", core::Market::US, TifType::Day)).status ==
          OrderOutcome::Rejected);

    for (const char* mode : {"http409", "http400_unknown", "missing_inst"}) {
        { const std::lock_guard<std::mutex> lk(st_mu); next_place_mode = mode; }
        const int before = place_hits.load();
        CHECK(tw.place_order(make_req("2330", core::Action::Buy, 1000, "600", core::Market::TW, TifType::Rod)).status ==
              OrderOutcome::Unknown);
        CHECK(place_hits.load() == before + 1);
    }
    { const std::lock_guard<std::mutex> lk(st_mu); next_place_mode = "wrong_ccy"; }
    CHECK(us.place_order(make_req("AAPL", core::Action::Buy, 5, "180.25", core::Market::US, TifType::Day)).status ==
          OrderOutcome::Unknown);

    const auto sid_r = transport->call("session.open", FeedJson{{"api_key", "KEY1"}, {"secret_key", "SEC1"}, {"simulation", true}});
    REQUIRE(sid_r.has_value());
    const std::string sid = wire_str(field(*sid_r, "session_id"));
    {
        const int before = place_hits.load();
        auto bad_cond = transport->call("order.place",
                                        FeedJson{{"session_id", sid}, {"code", "2330"}, {"action", "Buy"}, {"price_type", "LMT"},
                                                 {"time_in_force", "ROD"}, {"price", "600"}, {"quantity", 1},
                                                 {"order_lot", "Common"}, {"order_cond", "MarginTrading"}});
        REQUIRE_FALSE(bad_cond.has_value());
        CHECK(bad_cond.error().code == -32602);
        CHECK_FALSE(bad_cond.error().outcome_unknown());
        CHECK(place_hits.load() == before);
    }

    {
        const std::lock_guard<std::mutex> lk(st_mu);
        next_place_mode = "ok";
        active_us_trades = FeedJson::array({
            us_trade_json("U-FRAC-1", "PartFilled", "10", "2.5", "0",
                          FeedJson::array({FeedJson{{"seq", "1"}, {"price", "180.25"}, {"quantity", "2.5"}, {"ts", 0}}})),
            tw_trade_json("T-LEAK", "Submitted", 1, 0, 0),
        });
    }
    const auto us_trades = us.list_all_trades();
    REQUIRE(us_trades.size() == 1);
    CHECK(us_trades[0].broker_order_id == "U-FRAC-1");
    CHECK(us_trades[0].has_fractional_fill);
    CHECK(us_trades[0].avg_fill_price == px("180.25"));

    // Post-restart cancel trade_id re-resolution + single-key {"trade_id":...} + TW #234 confirmation!
    srv.set_instance_id("inst-v181-02");
    CHECK_FALSE(transport->call("sys.ping", FeedJson{{"nonce", "n1"}}).has_value());
    CHECK(transport->generation() == 2);
    {
        const std::lock_guard<std::mutex> lk(st_mu);
        active_tw_trades = FeedJson::array({tw_trade_json("T-ORD-2", "Submitted", 1, 0, 0, "SQ1", "OR1", "GT12AB")});
    }
    REQUIRE(tw.connect().connected);
    srv.clear_recorded();
    CHECK(tw.cancel_order("T-ORD-1").first);
    bool saw_cancel = false;
    for (const auto& rec : srv.recorded()) {
        if (rec.path == "/api/v1/order/cancel_order") {
            saw_cancel = true;
            const auto b = feeds::parse_feed_json(rec.body);
            CHECK(b.size() == 1);
            CHECK(wire_str(field(b, "trade_id")) == "T-ORD-2");
        }
    }
    CHECK(saw_cancel);
    const auto after_cancel = tw.get_order_status("T-ORD-1");
    REQUIRE(after_cancel.has_value());
    CHECK(after_cancel->status == TradeStatus::Cancelled);

    // Snapshots timestamp authority, US subscribe wire shape, SSE halt_stk_us, settlements & reserve!
    REQUIRE(us.connect().connected);
    REQUIRE(srv.wait_sse_clients(2, 5'000));
    const auto q_tw = tw.get_quote("2330");
    CHECK(q_tw.price == px("605"));
    CHECK_FALSE(q_tw.is_stale);
    CHECK(q_tw.ts_utc_ms == core::from_taipei({core::parse_iso_date("2026-12-15").value(), {9, 30, 0, 0}}));

    srv.clear_recorded();
    CHECK(us.sync_subscriptions({"AAPL"}, {"AAPL"}, {}) == 1);
    bool saw_us_sub = false;
    for (const auto& rec : srv.recorded()) {
        if (rec.path == "/api/v1/stream/subscribe") {
            saw_us_sub = true;
            const auto b = feeds::parse_feed_json(rec.body);
            CHECK(wire_str(field(b, "quote_type")) == "Tick");
            CHECK_FALSE(b.contains("region"));
            CHECK_FALSE(b.contains("target_code"));
            CHECK_FALSE(b.contains("intraday_odd"));
        }
    }
    CHECK(saw_us_sub);

    srv.push_sse("halt_stk_us", R"({"scope":"Symbol","exchange":"NASDAQ","code":"AAPL","tradable_status":2,"halt_reason":4,"seq":11})");
    for (int i = 0; i < 40 && !us.is_halted("AAPL"); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(25));
    CHECK(us.is_halted("AAPL"));

    { const std::lock_guard<std::mutex> lk(st_mu); settlement_mode = "http502"; }
    const auto sid2 = wire_str(field(*transport->call("session.open", FeedJson{{"api_key", "KEY1"}, {"secret_key", "SEC1"}, {"simulation", true}}), "session_id"));
    CHECK_FALSE(transport->call("account.settlements", FeedJson{{"session_id", sid2}, {"account", "us"}}).has_value());
    { const std::lock_guard<std::mutex> lk(st_mu); settlement_mode = "null"; }
    const auto null_st = transport->call("account.settlements", FeedJson{{"session_id", sid2}, {"account", "us"}});
    REQUIRE(null_st.has_value());
    CHECK(field(*null_st, "settlements").is_null());

    CHECK(tw.reserve_stock("2330", core::Shares::of(1000)).first);
    { const std::lock_guard<std::mutex> lk(st_mu); reserve_mode = "mismatch_share"; }
    CHECK_FALSE(tw.reserve_stock("2330", core::Shares::of(1000)).first);

    tw.disconnect();
    us.disconnect();
    transport->stop();
    srv.stop();
}

TEST_CASE("TC07: Scheduler Order-lane priority preemption & max_queue_ms -32025 pre-dispatch abort") {
    core::SystemClock sys_clock;
    NativeScheduler sched(sys_clock);
    sched.start();

    std::mutex order_mu;
    std::vector<std::string> exec_order;
    std::atomic<bool> gate_release{false};

    auto blocker = std::async(std::launch::async, [&]() {
        SchedulerTaskSpec sp{NativeLane::Order, 1, "order.sync", false, 5'000, 5'000, 500};
        return sched.submit(sp, 5'000, [&](std::int64_t, const std::atomic<bool>&, std::atomic<std::uint8_t>&) -> RpcResult {
            while (!gate_release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            const std::lock_guard<std::mutex> lk(order_mu);
            exec_order.emplace_back("blocker");
            return FeedJson{{"ok", true}};
        });
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(40));

    auto queued_sync = std::async(std::launch::async, [&]() {
        SchedulerTaskSpec sp{NativeLane::Order, 1, "order.sync", false, 5'000, 5'000, 500};
        return sched.submit(sp, 5'000, [&](std::int64_t, const std::atomic<bool>&, std::atomic<std::uint8_t>&) -> RpcResult {
            const std::lock_guard<std::mutex> lk(order_mu);
            exec_order.emplace_back("queued_sync");
            return FeedJson{{"ok", true}};
        });
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    auto queued_place = std::async(std::launch::async, [&]() {
        SchedulerTaskSpec sp{NativeLane::Order, 0, "order.place", true, 5'000, 5'000, 500};
        return sched.submit(sp, 5'000, [&](std::int64_t, const std::atomic<bool>&, std::atomic<std::uint8_t>&) -> RpcResult {
            const std::lock_guard<std::mutex> lk(order_mu);
            exec_order.emplace_back("priority_place");
            return FeedJson{{"ok", true}};
        });
    });
    std::atomic<int> expired_exec_hits{0};
    auto expired_place = std::async(std::launch::async, [&]() {
        SchedulerTaskSpec sp{NativeLane::Order, 0, "order.place", true, 5'000, 30, 500};
        return sched.submit(sp, 5'000, [&](std::int64_t, const std::atomic<bool>&, std::atomic<std::uint8_t>&) -> RpcResult {
            ++expired_exec_hits;
            return FeedJson{{"ok", true}};
        });
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    gate_release.store(true);

    REQUIRE(blocker.get().has_value());
    REQUIRE(queued_place.get().has_value());
    REQUIRE(queued_sync.get().has_value());
    const auto exp_res = expired_place.get();
    REQUIRE_FALSE(exp_res.has_value());
    CHECK(exp_res.error().code == -32025);
    CHECK_FALSE(exp_res.error().outcome_unknown());
    CHECK(expired_exec_hits.load() == 0);

    REQUIRE(exec_order.size() == 3);
    CHECK(exec_order[0] == "blocker");
    CHECK(exec_order[1] == "priority_place");
    CHECK(exec_order[2] == "queued_sync");
    sched.stop();
}

TEST_CASE("TC08: Paranoid P0/P1 regressions - bootstrap deadlock, wrong contract, long 400/404, partial cancel, startup halt & sub-$1") {
    MockShioajiV181Server srv;
    core::ManualClock clock(core::from_taipei({core::parse_iso_date("2026-12-15").value(), {9, 30, 0, 0}}), 2'000'000);
    std::mutex st_mu;
    bool flip_inst_on_accounts = true;
    bool halt_gaps_nonzero = false;
    std::string place_mode = "long400_unknown";
    FeedJson us_trades = FeedJson::array();

    srv.set_handler([&](const RecordedRequest& r) -> MockResponse {
        const std::lock_guard<std::mutex> lk(st_mu);
        if (r.method == "GET" && r.path == "/api/v1/info") {
            return {200, FeedJson{{"version", "1.8.1"}, {"simulation", true}, {"instance_id", srv.instance_id()}}.dump()};
        }
        if (r.method == "GET" && r.path == "/api/v1/health") {
            return {200, FeedJson{{"status", "healthy"}, {"version", "1.8.1"}, {"instance_id", srv.instance_id()}, {"token_stale", false}}.dump()};
        }
        if (r.method == "GET" && r.path == "/api/v1/auth/accounts") {
            if (flip_inst_on_accounts) {
                flip_inst_on_accounts = false;
                return {200, default_accounts_json().dump(), true, "inst-restarted-mid-boot"};
            }
            return {200, default_accounts_json().dump()};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/trade_cache_health") return {200, R"({"state":"Healthy","reasons":[]})"};
        if (r.method == "POST" && r.path == "/api/v1/stream/subscribe/halt_stk_us") return {200, R"({"success":true})"};
        if (r.method == "GET" && r.path == "/api/v1/stream/us_halts") {
            return {200, FeedJson{{"subscribed", true},
                                  {"last_seq", 5},
                                  {"gaps", halt_gaps_nonzero ? 1 : 0},
                                  {"ignored", 0},
                                  {"halts", FeedJson::array({FeedJson{{"scope", "Symbol"}, {"exchange", "NASDAQ"},
                                                                      {"code", "MSFT"}, {"tradable_status", 2}, {"seq", 5}}})}}
                             .dump()};
        }
        if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts/BADSYM", 0) == 0) {
            return {200, FeedJson{{"security_type", "STK"}, {"region", "TW"}, {"exchange", "TSE"}, {"code", "2317"}}.dump()};
        }
        if (r.method == "GET" && r.path.rfind("/api/v1/data/contracts/SUBD", 0) == 0) {
            return {200, FeedJson{{"security_type", "STK"}, {"region", "US"}, {"exchange", "NASDAQ"}, {"code", "SUBD"}}.dump()};
        }
        if (r.method == "POST" && r.path == "/api/v1/data/snapshots") {
            return {200, FeedJson::array({FeedJson{{"region", "US"}, {"security_type", "STK"}, {"code", "SUBD"},
                                                   {"exchange", "NASDAQ"}, {"ts", clock.now_utc_ms() * 1'000'000LL},
                                                   {"open", "0.1251"}, {"close", "0.1251"}, {"session", "Regular"},
                                                   {"tradable_status", 1}}})
                             .dump()};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/place_order") {
            if (place_mode == "long400_unknown") {
                const std::string pad(300, 'x');
                return {400, FeedJson{{"code", 400}, {"message", pad + " OrderOutcomeUnknown tail"}}.dump()};
            }
            if (place_mode == "malformed400") return {400, "{not valid json"};
            if (place_mode == "post404") return {404, R"({"code":404,"message":"route error"})"};
            return {200, us_trade_json("U-SUB-1", "Submitted", "5", "0", "0").dump()};
        }
        if (r.method == "POST" && r.path == "/api/v1/order/trades") return {200, us_trades.dump()};
        if (r.method == "POST" && (r.path == "/api/v1/order/stock_reserve_summary" || r.path == "/api/v1/order/stock_reserve_detail")) {
            return {200, R"({"stocks":[]})"};
        }
        return {404, R"({"code":404,"message":"not found"})"};
    });

    NativeTransportOptions opts;
    opts.tier = SidecarTier::Sim;
    opts.base_url_override = srv.base_url();
    opts.watchdog = false;
    auto transport = std::make_shared<NativeShioajiTransport>(opts, clock);
    REQUIRE(transport->start().has_value());

    // P0-01: X-Shioaji-Instance changing during session.open MUST fail fast with ZERO deadlock!
    const auto fail_boot = transport->call("session.open", FeedJson{{"api_key", "K2"}, {"secret_key", "S2"}, {"simulation", true}});
    CHECK_FALSE(fail_boot.has_value());

    // Second open succeeds, replays startup MSFT halt into ShioajiUSBroker (P0-10)!
    m3test::MockHttp free_http;
    market::TwseCalendarRegistry cal;
    market::QuoteBoard board;
    feeds::MarketDataProvider md_us(feeds::MdpOptions{core::Market::US, 60'000, false, false}, free_http, clock, cal, nullptr, &board);
    SessionPool pool;
    ShioajiCredentials creds{"K2", "S2", "", "", "P0001", true};
    ShioajiUSBroker us({transport, md_us, board, clock, cal, pool}, creds);
    REQUIRE(us.connect().connected);
    CHECK(us.is_halt_coverage_ok());
    CHECK(us.is_halted("MSFT"));

    // P1-19: sub-$1 US quote retains 4 dp precision (0.1251, never rounded to 0.13)!
    const auto q_sub = us.get_quote("SUBD");
    CHECK(q_sub.price == px("0.1251"));

    // P0-06: long 400 OrderOutcomeUnknown, malformed 400, and placement POST 404 ALL fail closed as OrderOutcome::Unknown!
    for (const char* m : {"long400_unknown", "malformed400", "post404"}) {
        { const std::lock_guard<std::mutex> lk(st_mu); place_mode = m; }
        CHECK(us.place_order(make_req("SUBD", core::Action::Buy, 5, "0.1251", core::Market::US, TifType::Day)).status ==
              OrderOutcome::Unknown);
    }

    // P0-04: wrong contract code ("2317" returned for "BADSYM") rejected pre-dispatch!
    const std::string sid = us.session_id();
    const auto bad_ct = transport->call("contract.get", FeedJson{{"session_id", sid}, {"region", "TW"}, {"code", "BADSYM"}});
    CHECK_FALSE(bad_ct.has_value());

    // P0-09: stock.reserve_summary & stock.reserve_detail reconciliation endpoints wired!
    CHECK(transport->call("stock.reserve_summary", FeedJson{{"session_id", sid}}).has_value());
    CHECK(transport->call("stock.reserve_detail", FeedJson{{"session_id", sid}}).has_value());

    // NEW-P0-04 + P0-08: partial-coverage raw Cancelled (Q=10, D=0, C=2) on order.sync MUST fail closed to
    // Unknown + unverified_cancel=true (never falsely expire after close as Submitted!).
    {
        const std::lock_guard<std::mutex> lk(st_mu);
        us_trades = FeedJson::array({us_trade_json("U-BAD-CXL", "Cancelled", "10", "0", "2")});
    }
    const auto synced = us.list_all_trades();
    REQUIRE(synced.size() == 1);
    CHECK(synced[0].status == TradeStatus::Unknown);
    CHECK(synced[0].unverified_cancel);

    // P0-10: halt coverage gap blocks new US placements fail-closed!
    us.disconnect();
    { const std::lock_guard<std::mutex> lk(st_mu); halt_gaps_nonzero = true; }
    REQUIRE(us.connect().connected);
    CHECK_FALSE(us.is_halt_coverage_ok());
    const auto blocked = us.place_order(make_req("SUBD", core::Action::Buy, 5, "0.1251", core::Market::US, TifType::Day));
    CHECK(blocked.status == OrderOutcome::Rejected);

    us.disconnect();
    transport->stop();
    srv.stop();
}

}  // namespace
