// Wave R10 Broker, Native Protocol, SSE, Disposition, Sidecar & Snapshot/API regression suite (Round 8 + AG R8):
//   R8-01 (P0: unsequenced duplicate deals 6+6=12 > order_qty=10 quarantined in parse_trade_deals_and_status)
//   R8-08 (halt_stk_us carrying {"type":"heartbeat"} rejected as halt_malformed, NOT heartbeat)
//   R8-09 + AG-R8-P1-2/R8-18 + AG-R8-P1-3 + R8-19 (confirmed last_seq=0 catches seq=2 gap; raw server_cov=true
//     covering attach overflow clears on connect; on_disconnected clears stale attach overflow; US protective sell
//     retries snapshot once on mid-RPC peer relogin)
//   R8-10 + R8-12 + R8-21 (contradictory contract.code vs code & share vs reserved_share & inner response.error ->
//     OutcomeUnknown; live broker refuses pinning empty broker_id or bool account_id; disposition_from rejects
//     0.000000001 / 1.000000001 sub-1e-8 fractional strings)
//   R8-14 + R8-15 + R8-29 + AG-R8-P1-1 + AG-R8-P3-1 + AG-R8-P3-2 (unpriced empty-deals cancel quarantined; 2-row
//     null-first same-seq deal merges price cleanly; TW Filled+deal=3+cancel=7 upgrades to Cancelled while
//     Filled+deal=10+cancel=1 stays Unconfirmed; extreme deal+cancel & raw_qty*1000 overflow localized; CancelSent)
//   R8-25 + R8-26 + R8-28 (non-blocking LedgerDb::try_lock_guard + degraded_busy_summary; DashboardCache
//     get_any_stale_meta cross-version tracking & RenderResult.version; kill_flag_unknown fail-closed summary)
#include "m3_env.hpp"
#include "m4b_support.hpp"
#include "native_mock_v181.hpp"

#include "api/dashboard_live.hpp"
#include "api/dto.hpp"
#include "broker/native/native_protocol.hpp"
#include "broker/native/native_sse.hpp"
#include "broker/native/native_transport.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "market/status_map.hpp"

#include <atomic>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace gt;
using namespace gt::broker;
using namespace gt::broker::native;
using core::Action;
using core::BrokerType;
using core::Money;
using core::Px;
using core::Ratio;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::ratio;

namespace {

class ScriptedTransport : public IShioajiTransport {
public:
    ShioajiTransportKind transport_kind{ShioajiTransportKind::Http};
    SidecarTier tier_val{SidecarTier::Sim};
    std::function<RpcResult(const std::string&, const FeedJson&)> handler;
    std::mutex mu;
    std::vector<std::pair<std::string, FeedJson>> calls;
    std::map<std::string, SidecarRpc::EventHandler> handlers;

    tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
    void stop() override {}
    RpcResult call(const std::string& method, FeedJson params, int) override {
        {
            const std::lock_guard<std::mutex> lk(mu);
            calls.emplace_back(method, params);
        }
        if (handler) return handler(method, params);
        return FeedJson::object();
    }
    void add_event_handler(const std::string& key, SidecarRpc::EventHandler cb) override {
        const std::lock_guard<std::mutex> lk(mu);
        handlers[key] = std::move(cb);
    }
    void add_restart_handler(const std::string&, std::function<void(int)>) override {}
    void remove_handlers(const std::string& key) override {
        const std::lock_guard<std::mutex> lk(mu);
        handlers.erase(key);
    }
    void emit_event(const std::string& method, const FeedJson& params) {
        std::vector<SidecarRpc::EventHandler> copy;
        {
            const std::lock_guard<std::mutex> lk(mu);
            for (const auto& [_, cb] : handlers) copy.push_back(cb);
        }
        for (const auto& cb : copy) cb(method, params);
    }
    [[nodiscard]] bool ready() const override { return true; }
    [[nodiscard]] int generation() const override { return 1; }
    [[nodiscard]] SidecarTier tier() const noexcept override { return tier_val; }
    [[nodiscard]] ShioajiTransportKind kind() const noexcept override { return transport_kind; }
    [[nodiscard]] std::string last_error() const override { return {}; }
};

struct BrokerHarness {
    std::shared_ptr<ScriptedTransport> tr = std::make_shared<ScriptedTransport>();
    core::ManualClock clock{ny("2026-12-15", 11, 0), 100'000};
    m3test::MockHttp http;
    market::QuoteBoard board;
    market::TwseCalendarRegistry cal;
    feeds::MarketDataProvider md{feeds::MdpOptions{core::Market::US, 60'000, true, true}, http, clock, cal};
    SessionPool pool;
    ShioajiCredentials creds{"key", "sec", "", "", "", true};

    ShioajiDeps deps() { return ShioajiDeps{tr, md, board, clock, cal, pool}; }
};

}  // namespace

TEST_SUITE("native.shioaji.r8.wave10.broker") {

TEST_CASE("W10-B1: R8-01 P0 over-qty deals, R8-29 null-first seq merge, R8-14 empty-deals unpriced cancel, R8-15/AG-R8-P1-1/P3-1/P3-2") {
    // 1. R8-01 (P0): unsequenced duplicate deals (6 + 6 = 12 > order_qty = 10) MUST set deal_conflict + Unknown!
    {
        BrokerTradeStatus st;
        st.broker_order_id = "OVQ-1";
        st.symbol = "NVDA";
        st.action = Action::Buy;
        st.has_action = true;
        st.order_qty = Shares::of(10);
        FeedJson w = {{"deal_quantity", 6}};
        FeedJson status = {{"status", "PartFilled"}, {"deal_quantity", 6},
                           {"deals", FeedJson::array({
                               {{"quantity", 6}, {"price", "100.00"}, {"ts", 1765800001000LL}},
                               {{"quantity", 6}, {"price", "100.00"}, {"ts", 1765800001000LL}},
                           })}};
        parse_trade_deals_and_status(w, status, px("100.00"), 1, true, "PartFilled", st);
        CHECK(st.deal_conflict);
        CHECK(st.status == TradeStatus::Unknown);
        CHECK(st.deal_data_anomaly);
        CHECK_FALSE(st.unverified_cancel);
        CHECK(st.deals.empty());
    }

    // 2. R8-29: 2-row null-first same-seq deal ([null, 100]) cleanly merges price -> exact gross $200.00, no conflict!
    {
        BrokerTradeStatus st;
        st.broker_order_id = "SEQ-MERGE";
        st.symbol = "AAPL";
        st.action = Action::Buy;
        st.has_action = true;
        st.order_qty = Shares::of(2);
        FeedJson w = {{"deal_quantity", 2}};
        FeedJson status = {{"status", "Filled"}, {"deal_quantity", 2},
                           {"deals", FeedJson::array({
                               {{"seq", "S1"}, {"quantity", 2}, {"price", nullptr}, {"ts", 1765800001000LL}},
                               {{"seq", "S1"}, {"quantity", 2}, {"price", "100.00"}, {"ts", 1765800001000LL}},
                           })}};
        parse_trade_deals_and_status(w, status, px("99.00"), 1, true, "Filled", st);
        CHECK_FALSE(st.deal_conflict);
        CHECK(st.status == TradeStatus::Filled);
        CHECK(st.filled_qty == Shares::of(2));
        REQUIRE(st.exact_cum_gross.has_value());
        CHECK(*st.exact_cum_gross == money("200.00"));
        CHECK_FALSE(st.price_is_tentative);
    }

    // 3. R8-14: positive deal_quantity=3 + cancel_quantity=7 with EMPTY deals[] and order_price=100 MUST stay quarantined!
    {
        BrokerTradeStatus st;
        st.broker_order_id = "UNP-EMPTY";
        st.symbol = "AAPL";
        st.action = Action::Buy;
        st.has_action = true;
        st.order_qty = Shares::of(10);
        FeedJson w = {{"deal_quantity", 3}};
        FeedJson status = {{"status", "Cancelled"}, {"deal_quantity", 3}, {"cancel_quantity", 7},
                           {"deals", FeedJson::array()}};
        parse_trade_deals_and_status(w, status, px("100.00"), 1, true, "Cancelled", st);
        CHECK(st.filled_qty == Shares::of(3));
        CHECK(st.status == TradeStatus::Unknown);
        CHECK(st.unverified_cancel);
        CHECK(st.price_is_tentative);
    }

    // 4. AG-R8-P1-1 + R8-15 + AG-R8-P3-2: TW Filled + deal=3 + cancel=7 (Q=10) upgrades cleanly to Cancelled,
    //    contradictory Filled + deal=10 + cancel=1 stays Unconfirmed, extreme deal+cancel never overflows, CancelSent!
    {
        AccountSelector s_acct{"S", "9A95", "S123456", "", true};
        FeedJson tw_part_cancel{
            {"contract", {{"code", "2330"}}},
            {"order", {{"id", "tw-pc-1"}, {"action", "Buy"}, {"order_lot", "IntradayOdd"},
                       {"quantity", 10}, {"account", s_acct.to_json()}}},
            {"status", {{"status", "Filled"}, {"deal_quantity", 3}, {"cancel_quantity", 7}, {"order_quantity", 10},
                        {"deals", FeedJson::array({{{"seq", "1"}, {"quantity", 3}, {"price", "1000"}}})}}},
        };
        CHECK(verify_tw_cancel_evidence(Ratio::from_units(10), Ratio{}, Ratio{}, tw_part_cancel, s_acct, "tw-pc-1", true) ==
              CancelVerifyOutcome::ConfirmedCancelled);

        FeedJson tw_contra = tw_part_cancel;
        tw_contra["status"]["deal_quantity"] = 10;
        tw_contra["status"]["cancel_quantity"] = 1;
        CHECK(verify_tw_cancel_evidence(Ratio::from_units(10), Ratio{}, Ratio{}, tw_contra, s_acct, "tw-pc-1", true) ==
              CancelVerifyOutcome::Unconfirmed);

        // R8-15: extreme deal_quantity + cancel_quantity MUST NOT overflow Decimal::operator+!
        FeedJson tw_huge = tw_part_cancel;
        tw_huge["status"]["status"] = "Cancelled";
        tw_huge["status"]["deal_quantity"] = "90000000000";
        tw_huge["status"]["cancel_quantity"] = "90000000000";
        tw_huge["status"]["deals"] = FeedJson::array();
        CHECK_NOTHROW((void)verify_tw_cancel_evidence(Ratio::from_units(10), Ratio{}, Ratio{}, tw_huge, s_acct, "tw-pc-1", true));

        // AG-R8-P3-2: CancelSent & PreCancel map to non-terminal Submitted/PartiallyFilled (NEVER terminal Cancelled)!
        CHECK(market::map_shioaji_status("CancelSent", Shares::of(0), Shares::of(10)) == core::OrderStatus::Submitted);
        CHECK(market::map_shioaji_status("PreCancel", Shares::of(0), Shares::of(10)) == core::OrderStatus::Submitted);
        CHECK(market::map_shioaji_status("CancelSent", Shares::of(3), Shares::of(10)) == core::OrderStatus::PartiallyFilled);
    }

    // 5. R8-15 + AG-R8-P3-1: extreme TW raw_qty*1000 overflow & negative raw_qty localized per trade without aborting batch!
    {
        BrokerHarness h;
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") {
                return FeedJson{
                    {"session_id", "sid-tw-ov"}, {"login_id", 10}, {"lease_epoch", 1}, {"simulation", true}, {"reused", false},
                    {"stock_account", FeedJson{{"broker_id", "9A95"}, {"account_id", "S100"}, {"signed", true}}},
                };
            }
            if (m == "session.ca_expiry") return FeedJson{{"expire_at", nullptr}};
            if (m == "order.sync") {
                const FeedJson acct{{"account_type", "S"}, {"broker_id", "9A95"}, {"account_id", "S100"}};
                return FeedJson{{"trades", FeedJson::array({
                    FeedJson{{"order_id", "BAD-OV"}, {"status", "Submitted"},
                             {"trade", {{"contract", {{"code", "2330"}}},
                                        {"order", {{"id", "BAD-OV"}, {"action", "Buy"}, {"order_lot", "Common"},
                                                   {"quantity", 90000000000000000LL}, {"price", "1000"}, {"account", acct}}},
                                        {"status", {{"status", "Submitted"}, {"deal_quantity", 0}}}}}},
                    FeedJson{{"order_id", "BAD-NEG"}, {"status", "Submitted"},
                             {"trade", {{"contract", {{"code", "2330"}}},
                                        {"order", {{"id", "BAD-NEG"}, {"action", "Buy"}, {"order_lot", "IntradayOdd"},
                                                   {"quantity", -5}, {"price", "1000"}, {"account", acct}}},
                                        {"status", {{"status", "Submitted"}, {"deal_quantity", 0}}}}}},
                    FeedJson{{"order_id", "GOOD-1"}, {"status", "Submitted"},
                             {"trade", {{"contract", {{"code", "2317"}}},
                                        {"order", {{"id", "GOOD-1"}, {"action", "Buy"}, {"order_lot", "IntradayOdd"},
                                                   {"quantity", 10}, {"price", "200"}, {"account", acct}}},
                                        {"status", {{"status", "Submitted"}, {"deal_quantity", 0}}}}}},
                })}};
            }
            return FeedJson::object();
        };
        ShioajiTWBroker tw(h.deps(), h.creds);
        REQUIRE(tw.connect().connected);
        const auto trades = tw.list_all_trades();
        REQUIRE(trades.size() == 3);
        const auto find_t = [&](const std::string& oid) -> const BrokerTradeStatus* {
            for (const auto& t : trades) if (t.broker_order_id == oid) return &t;
            return nullptr;
        };
        REQUIRE(find_t("BAD-OV") != nullptr);
        CHECK(find_t("BAD-OV")->deal_conflict);
        CHECK(find_t("BAD-OV")->status == TradeStatus::Unknown);
        REQUIRE(find_t("BAD-NEG") != nullptr);
        CHECK(find_t("BAD-NEG")->deal_conflict);
        CHECK(find_t("BAD-NEG")->status == TradeStatus::Unknown);
        REQUIRE(find_t("GOOD-1") != nullptr);
        CHECK_FALSE(find_t("GOOD-1")->deal_conflict);
        CHECK(find_t("GOOD-1")->status == TradeStatus::Submitted);
        CHECK(find_t("GOOD-1")->order_qty == Shares::of(10));
    }
}

TEST_CASE("W10-B2: R8-08 halt heartbeat spoof, R8-09 zero-watermark gap, AG-R8-P1-2/R8-18 cover clear, AG-R8-P1-3 disconnect clear, R8-19 sell retry") {
    // 1. R8-08: event: halt_stk_us carrying {"type":"heartbeat"} MUST be rejected as halt_malformed (NOT heartbeat)!
    {
        NativeReportIdentity rep_id;
        const auto ev = normalize_sse_event("sid-1", "halt_stk_us", FeedJson{{"type", "heartbeat"}}, 1000, rep_id, 1000);
        REQUIRE(ev.has_value());
        CHECK(ev->is_halt);
        CHECK(ev->halt_malformed);
        CHECK_FALSE(ev->is_heartbeat);
    }

    // 2. AG-R8-P1-2/R8-18 + AG-R8-P1-3: initial snapshot covering pre-attach overflow (watermark 260 >= 257) clears
    //    coverage immediately on connect; disconnect clears stale attach overflow for subsequent clean reconnect!
    {
        BrokerHarness h;
        std::atomic<int> opens{0};
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") {
                const int n = ++opens;
                if (n == 1) {
                    for (int i = 1; i <= 257; ++i) {
                        h.tr->emit_event("evt.halt", FeedJson{{"session_id", "sid-cov"}, {"login_id", 10}, {"region", "US"},
                                                              {"seq", i}, {"scope", "symbol"}, {"code", "NVDA"}, {"is_halted", false}});
                    }
                    return FeedJson{
                        {"session_id", "sid-cov"}, {"login_id", 10}, {"lease_epoch", 1}, {"simulation", true}, {"reused", false},
                        {"us_account", FeedJson{{"broker_id", "9A95"}, {"account_id", "H100"}, {"signed", true}}},
                        {"us_halts", FeedJson::array()}, {"halt_coverage_ok", true}, {"halt_snapshot_gen", 1}, {"watermark_seq", 260},
                    };
                }
                return FeedJson{
                    {"session_id", "sid-cov-2"}, {"login_id", 20}, {"lease_epoch", 2}, {"simulation", true}, {"reused", false},
                    {"us_account", FeedJson{{"broker_id", "9A95"}, {"account_id", "H100"}, {"signed", true}}},
                    {"us_halts", FeedJson::array()}, {"halt_coverage_ok", true}, {"halt_snapshot_gen", 1}, {"watermark_seq", 0},
                };
            }
            if (m == "session.ca_expiry") return FeedJson{{"expire_at", nullptr}};
            if (m == "order.sync") return FeedJson{{"trades", FeedJson::array()}};
            return FeedJson::object();
        };
        ShioajiUSBroker us(h.deps(), h.creds);
        REQUIRE(us.connect().connected);
        CHECK(us.is_halt_coverage_ok());  // AG-R8-P1-2 / R8-18: raw server_cov=true + watermark 260 >= 257 clears!

        // Disconnect & reconnect cleanly (AG-R8-P1-3): prior session overflow cleared on disconnect!
        us.disconnect();
        REQUIRE(us.connect().connected);
        CHECK(us.is_halt_coverage_ok());
    }

    // 2b. R8-09: real NativeShioajiTransport + MockShioajiV181Server with last_seq=0, ignored=0 ->
    //     dropping seq=1 and pushing seq=2 over SSE MUST detect gap and degrade halt_coverage_ok!
    {
        gt::native_test::MockShioajiV181Server srv;
        core::ManualClock clk{ny("2026-12-15", 11, 0), 100'000};
        srv.set_handler([&srv](const gt::native_test::RecordedRequest& r) -> gt::native_test::MockResponse {
            if (r.method == "GET" && r.path == "/api/v1/info") {
                return {200, FeedJson{{"version", "1.8.1"}, {"simulation", true}, {"instance_id", srv.instance_id()}}.dump()};
            }
            if (r.method == "GET" && r.path == "/api/v1/health") {
                return {200, FeedJson{{"status", "healthy"}, {"version", "1.8.1"}, {"instance_id", srv.instance_id()},
                                      {"token_stale", false}}.dump()};
            }
            if (r.method == "GET" && r.path == "/api/v1/auth/accounts") return {200, gt::native_test::default_accounts_json().dump()};
            if (r.method == "POST" && r.path == "/api/v1/order/trade_cache_health") return {200, R"({"state":"Healthy","reasons":[]})"};
            if (r.method == "POST" && r.path == "/api/v1/stream/subscribe/halt_stk_us") return {200, R"({"success":true})"};
            if (r.method == "GET" && r.path == "/api/v1/stream/us_halts") {
                return {200, R"({"subscribed":true,"last_seq":0,"gaps":0,"ignored":0,"halts":[]})"};
            }
            if (r.method == "POST" && r.path == "/api/v1/order/trades") return {200, "[]"};
            if (r.method == "GET" && r.path == "/api/v1/auth/ca_expire") return {200, R"({"expire_at":null})"};
            return {200, "{}"};
        });
        NativeTransportOptions opts;
        opts.tier = SidecarTier::Sim;
        opts.base_url_override = srv.base_url();
        opts.watchdog = false;
        auto tr = std::make_shared<NativeShioajiTransport>(opts, clk);
        REQUIRE(tr->start().has_value());
        m3test::MockHttp mh;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::US, 60'000, false, false}, mh, clk, cal, nullptr, &board);
        SessionPool pool;
        ShioajiCredentials creds{"K", "S", "", "", "P", true};
        ShioajiUSBroker us({tr, md, board, clk, cal, pool}, creds);
        REQUIRE(us.connect().connected);
        REQUIRE(srv.wait_sse_clients(1, 5'000));
        CHECK(us.is_halt_coverage_ok());
        srv.push_sse("halt_stk_us", R"({"scope":"Symbol","exchange":"NASDAQ","code":"AAPL","tradable_status":2,"seq":2})");
        for (int i = 0; i < 40 && us.is_halt_coverage_ok(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK_FALSE(us.is_halt_coverage_ok());
    }

    // 3. R8-19: US protective Sell retries live snapshot once when 1st snapshot fails due to mid-RPC peer relogin!
    {
        BrokerHarness h;
        std::atomic<int> snap_calls{0};
        std::atomic<int> place_calls{0};
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") {
                return FeedJson{
                    {"session_id", "sid-sell"}, {"login_id", 10}, {"lease_epoch", 1}, {"simulation", true}, {"reused", false},
                    {"us_account", FeedJson{{"broker_id", "9A95"}, {"account_id", "H100"}, {"signed", true}}},
                    {"us_halts", FeedJson::array()}, {"halt_coverage_ok", true}, {"halt_snapshot_gen", 1}, {"watermark_seq", 1},
                };
            }
            if (m == "session.ca_expiry") return FeedJson{{"expire_at", nullptr}};
            if (m == "order.sync") return FeedJson{{"trades", FeedJson::array()}};
            if (m == "quote.snapshots") {
                const int sc = ++snap_calls;
                if (sc == 1) {
                    // Simulate mid-RPC peer relogin bumping login_id from 10 -> 11!
                    h.tr->emit_event("evt.session", FeedJson{{"session_id", "sid-sell"}, {"kind", "relogin"},
                                                             {"login_id", 11}, {"lease_epoch", 2},
                                                             {"us_account", FeedJson{{"broker_id", "9A95"}, {"account_id", "H100"}, {"signed", true}}}});
                }
                return FeedJson{{"snapshots", FeedJson::array({FeedJson{
                    {"code", "AAPL"}, {"exchange", "NASDAQ"}, {"close", "150.00"}, {"last_price", "150.00"},
                    {"buy_price", "149.95"}, {"sell_price", "150.05"},
                    {"ts", h.clock.now_utc_ms() * 1'000'000LL}, {"session", "Regular"}, {"tradable_status", 1},
                }})}};
            }
            if (m == "order.place") {
                ++place_calls;
                auto trade = native_test::us_trade_json("US-SELL-1", "Submitted", "1", "0", "0");
                trade["order"]["action"] = "Sell";
                trade["order"]["account"]["account_id"] = "H100";
                trade["status"].erase("order_ts");
                return FeedJson{{"order_id", "US-SELL-1"}, {"status", "Submitted"}, {"trade", trade}};
            }
            return FeedJson::object();
        };
        ShioajiUSBroker us(h.deps(), h.creds);
        REQUIRE(us.connect().connected);
        // Trigger halt_coverage degraded so US Sell enters protective snapshot verification path:
        h.tr->emit_event("evt.halt", FeedJson{{"session_id", "sid-sell"}, {"login_id", 10}, {"region", "US"},
                                              {"scope", "snapshot"}, {"snapshot_gen", 2}, {"watermark_seq", 2},
                                              {"halts", FeedJson::array()}, {"halt_coverage_ok", false}});
        CHECK_FALSE(us.is_halt_coverage_ok());
        BrokerOrderRequest req;
        req.symbol = core::Symbol("AAPL");
        req.action = Action::Sell;
        req.order_type = core::OrderType::Lmt;
        req.tif = TifType::Day;
        req.quantity = Shares::of(1);
        req.limit_price = core::OrderPx::snap(px("150"), px("0.01"), core::Round::HalfUp).value();
        const auto res = us.place_order(req);
        CHECK(snap_calls.load() == 2);
        CHECK(place_calls.load() == 1);
        CHECK(res.status == OrderOutcome::Submitted);
    }
}

TEST_CASE("W10-B3: R8-10 reserve field contradiction, R8-12 strict live account pin, R8-21 sub-1e-8 disposition") {
    // 1. R8-10: contradictory contract.code vs code, share vs reserved_share, inner response.error, non-string error -> OutcomeUnknown!
    CHECK(parse_reserve_response_checked(
              FeedJson{{"status", true}, {"contract", {{"code", "2330"}}}, {"code", "2317"}, {"share", 1000}},
              "2330", Shares::of(1000)).kind == ReserveOutcomeKind::OutcomeUnknown);
    CHECK(parse_reserve_response_checked(
              FeedJson{{"status", true}, {"code", "2330"}, {"share", 1000}, {"reserved_share", 500}},
              "2330", Shares::of(1000)).kind == ReserveOutcomeKind::OutcomeUnknown);
    CHECK(parse_reserve_response_checked(
              FeedJson{{"status", true}, {"code", "2330"}, {"share", 1000}, {"response", {{"error", "busy"}}}},
              "2330", Shares::of(1000)).kind == ReserveOutcomeKind::OutcomeUnknown);
    CHECK(parse_reserve_response_checked(
              FeedJson{{"status", false}, {"error", 42}}, "2330", Shares::of(1000)).kind ==
          ReserveOutcomeKind::OutcomeUnknown);

    // 2. R8-21: exact raw-decimal integer validation rejects sub-1e-8 fractions while accepting exact integer strings!
    CHECK(disposition_from(FeedJson{{"disposition_level", "0.000000001"}}).status_unknown);
    CHECK(disposition_from(FeedJson{{"disposition_level", "1.000000001"}}).status_unknown);
    CHECK(disposition_from(FeedJson{{"disposition_max_lots_single_order", "2.0000000001"}}).status_unknown);
    const auto valid_d = disposition_from(FeedJson{{"disposition_level", "1"}, {"disposition_max_lots_single_order", "2.0"}});
    CHECK_FALSE(valid_d.status_unknown);
    CHECK(valid_d.level == 1);
    CHECK(valid_d.max_lots_single_order == 2);

    // 3. R8-12: live TW & US brokers refuse incomplete identity (empty broker_id or boolean account_id)!
    {
        BrokerHarness h;
        h.tr->tier_val = SidecarTier::Live;
        h.creds.simulation = false;
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") {
                return FeedJson{
                    {"session_id", "sid-live-bad"}, {"login_id", 1}, {"lease_epoch", 1}, {"simulation", false}, {"reused", false},
                    {"stock_account", FeedJson{{"broker_id", ""}, {"account_id", "S100"}, {"signed", true}}},
                };
            }
            return FeedJson::object();
        };
        ShioajiTWBroker tw(h.deps(), h.creds);
        const auto st = tw.connect();
        CHECK_FALSE(st.connected);
    }
    {
        BrokerHarness h;
        h.tr->tier_val = SidecarTier::Live;
        h.creds.simulation = false;
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") {
                return FeedJson{
                    {"session_id", "sid-live-bad-us"}, {"login_id", 1}, {"lease_epoch", 1}, {"simulation", false}, {"reused", false},
                    {"us_account", FeedJson{{"broker_id", "9A95"}, {"account_id", true}, {"signed", true}}},
                    {"us_halts", FeedJson::array()}, {"halt_coverage_ok", true}, {"halt_snapshot_gen", 1}, {"watermark_seq", 1},
                };
            }
            return FeedJson::object();
        };
        ShioajiUSBroker us(h.deps(), h.creds);
        const auto st = us.connect();
        CHECK_FALSE(st.connected);
    }
}

TEST_CASE("W10-B4: R8-25 non-blocking LedgerDb summary, R8-26 stale dashboard version meta, R8-28 kill_flag_unknown fail-closed") {
    // 1. R8-28: account_summary_from_snapshot with kill_flag_unknown=true NEVER renders kill_switch=false!
    m4a::TempDir tdir;
    storage::DataStoreOptions opt;
    opt.data_dir = tdir.path();
    opt.mode = storage::OpenMode::ReadWrite;
    storage::DataStore store(std::move(opt));
    const std::string now_iso = "2026-12-15T16:00:00Z";
    auto& ledger = store.ledger(BrokerType::ShioajiLive);
    {
        api::dto::AccountSummarySnapshotInput in;
        in.pools = ledger.get_pools(now_iso);
        in.kill_switch_active = true;
        in.kill_switch_persisted = false;
        in.kill_latched = false;
        in.kill_flag_unknown = true;
        const auto row = api::dto::account_summary_from_snapshot(store, BrokerType::ShioajiLive, BrokerType::ShioajiLive, in);
        CHECK(row["kill_switch"] == true);
        CHECK(row["kill_switch_unknown"] == true);
        CHECK(row["kill_switch_state"] == "unknown");
        CHECK(row["broker_message"] == "急停狀態待確認，暫停新委託");
    }

    // 2. R8-25: while another thread holds LedgerDb::mutex_ (via atomic()), try_account_summary_nonblocking returns
    //    std::nullopt immediately without blocking, and degraded_busy_summary fails closed!
    {
        std::promise<void> locked_p, release_p;
        auto locked_f = locked_p.get_future();
        auto release_f = release_p.get_future();
        std::thread holder([&] {
            ledger.atomic([&] {
                locked_p.set_value();
                release_f.wait();
            });
        });
        locked_f.wait();
        const auto nb = api::dto::try_account_summary_nonblocking(store, BrokerType::ShioajiLive, BrokerType::ShioajiLive, now_iso);
        CHECK_FALSE(nb.has_value());
        const auto deg = api::dto::degraded_busy_summary(store, BrokerType::ShioajiLive, BrokerType::ShioajiLive,
                                                         "帳本忙碌", false, true, true, "實盤美股");
        CHECK(deg["kill_switch"] == true);
        CHECK(deg["kill_switch_unknown"] == true);
        CHECK(deg["valuation_stale"] == true);
        CHECK(deg["valuation_incomplete"] == true);
        release_p.set_value();
        holder.join();
        const auto ok = api::dto::try_account_summary_nonblocking(store, BrokerType::ShioajiLive, BrokerType::ShioajiLive, now_iso);
        CHECK(ok.has_value());
    }

    // 3. R8-26: DashboardCache::get_any_stale_meta preserves rendered version & flags cross_version=true on newer version!
    {
        api::DashboardCache cache;
        cache.put(BrokerType::ShioajiLive, 1, 1'000, api::Json{{"summary", {{"total_net_worth_usd", 10000.0}}}});
        const auto stale_same = cache.get_any_stale_meta(BrokerType::ShioajiLive, 1, 5'000);
        REQUIRE(stale_same.has_value());
        CHECK(stale_same->version == 1);
        CHECK_FALSE(stale_same->cross_version);
        const auto stale_cross = cache.get_any_stale_meta(BrokerType::ShioajiLive, 2, 5'000);
        REQUIRE(stale_cross.has_value());
        CHECK(stale_cross->version == 1);
        CHECK(stale_cross->cross_version);
    }
}

}  // TEST_SUITE
