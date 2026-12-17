// Round 13 / Wave R15 broker and native regression tests.
#include "m3_env.hpp"
#include "m4b_support.hpp"
#include "native_mock_v181.hpp"

#include "broker/native/native_transport.hpp"
#include "broker/native/native_protocol.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace gt;
using namespace gt::broker;
using namespace gt::broker::native;
using core::Action;
using core::BrokerType;
using core::Px;
using core::Ratio;
using core::Shares;
using m4a::ny;
using m4a::px;

namespace {
class ScriptedTransport15 : public IShioajiTransport {
public:
    ShioajiTransportKind transport_kind{ShioajiTransportKind::Http};
    SidecarTier tier_val{SidecarTier::Sim};
    std::function<RpcResult(const std::string&, const FeedJson&)> handler;
    std::mutex mu;
    std::map<std::string, SidecarRpc::EventHandler> handlers;
    std::atomic<int> cancel_rpcs{0};

    tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
    void stop() override {}
    RpcResult call(const std::string& method, FeedJson params, int) override {
        if (method == "order.cancel") ++cancel_rpcs;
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
    void emit_to_all(const std::string& method, const FeedJson& params) {
        std::vector<SidecarRpc::EventHandler> copy;
        {
            const std::lock_guard<std::mutex> lk(mu);
            for (const auto& [_, fn] : handlers) copy.push_back(fn);
        }
        for (const auto& fn : copy) fn(method, params);
    }
    [[nodiscard]] bool ready() const override { return true; }
    [[nodiscard]] int generation() const override { return 1; }
    [[nodiscard]] SidecarTier tier() const noexcept override { return tier_val; }
    [[nodiscard]] ShioajiTransportKind kind() const noexcept override { return transport_kind; }
    [[nodiscard]] std::string last_error() const override { return {}; }
};

struct BrokerHarness15 {
    std::shared_ptr<ScriptedTransport15> tr = std::make_shared<ScriptedTransport15>();
    core::ManualClock clock{ny("2026-12-15", 10, 0), 100'000};
    m3test::MockHttp http;
    market::QuoteBoard board;
    market::TwseCalendarRegistry cal;
    feeds::MarketDataProvider md{feeds::MdpOptions{core::Market::US, 60'000, true, true}, http, clock, cal};
    SessionPool pool;
    ShioajiCredentials creds{"k", "s", "", "", "", true};

    ShioajiDeps deps() { return ShioajiDeps{tr, md, board, clock, cal, pool}; }
};

std::shared_ptr<SessionSnapshot> make_mock_snap(const std::string& base_url) {
    auto snap = std::make_shared<SessionSnapshot>();
    snap->session_id = "sid-r13";
    snap->login_id = 1;
    snap->lease_epoch = 1;
    snap->daemon_gen = 1;
    snap->simulation = true;
    snap->endpoint.base_url = base_url;
    snap->endpoint.auth_header = "Bearer mock-tok";
    snap->instance_id = "inst-v181-01";
    snap->s_acct = AccountSelector{"S", "9A95", "0123456", "P0001", true};
    snap->h_acct = AccountSelector{"H", "9A95", "0123456", "P0001", true};
    return snap;
}

// Isolate the shared session error path, including the flags before ensure_connected can set them itself.
struct SessionProbe final : ShioajiBrokerBase {
    explicit SessionProbe(BrokerHarness15& h) : ShioajiBrokerBase(h.deps(), h.creds, core::Market::US) {}
    core::BrokerType broker_type() const noexcept override { return core::BrokerType::ShioajiSim; }
    BrokerConnectionStatus get_status() override {
        BrokerConnectionStatus s;
        s.connected = connected_;
        s.degraded = degraded_;
        return s;
    }
    feeds::Quote get_quote(const std::string&) override { return {}; }
    feeds::KbarsResult get_kbars_with_source(const std::string&, int, bool, bool, const std::string&) override { return {}; }
    BrokerOrderResult place_order(const BrokerOrderRequest&) override { return {}; }
    std::string account_kind() const override { return "us"; }
    std::string label() const override { return "測試"; }
    void on_connected(const FeedJson&) override { broker_account_id_ = "mock"; }
    std::optional<BrokerTradeStatus> parse_trade(const FeedJson&) override { return std::nullopt; }
    bool refresh() { return refresh_trades().first; }
    bool forced() const { return force_next_open_; }
    bool cut_off() const { return !connected_ && degraded_ && resync_pending_; }
    void stale_error(const RpcError& err) { handle_session_error(err, session_id_, login_id_ - 1); }
};

FeedJson opened(int login = 1) {
    auto accounts = native_test::default_accounts_json();
    return FeedJson{{"session_id", "sid-15"}, {"login_id", login}, {"accounts", accounts},
                    {"stock_account", accounts[0]}, {"us_account", accounts[1]}, {"us_halts", FeedJson::array()},
                    {"halt_coverage_ok", true}, {"halt_snapshot_gen", login}, {"publish_seq", login}, {"watermark_seq", 0}};
}

FeedJson order_wire(bool tw, const std::string& id, const std::string& status) {
    auto trade = tw ? native_test::tw_trade_json(id, status, 1, 0, 0)
                    : native_test::us_trade_json(id, status, "10", "0", "0");
    trade["status"].erase("order_ts");
    trade["order"]["trade_date"] = "20261215";
    return FeedJson{{"order_id", id}, {"status", status}, {"trade", trade}, {"deal_quantity", 0}, {"cancel_quantity", 0}};
}

BrokerOrderRequest request_for(bool tw) {
    BrokerOrderRequest req;
    req.symbol = core::Symbol(tw ? "2330" : "AAPL");
    req.action = core::Action::Buy;
    req.quantity = Shares::of(tw ? 1000 : 10);
    req.order_type = core::OrderType::Lmt;
    req.tif = tw ? storage::TifType::Rod : storage::TifType::Day;
    req.limit_price = core::OrderPx::snap(px(tw ? "600" : "180.25"), px(tw ? "1" : "0.01"), core::Round::HalfEven).value();
    return req;
}

}  // namespace

TEST_SUITE("native_shioaji_r13_wave15_broker") {

TEST_CASE("W15-B1 Rule 6: first dead-session sync forces a fenced login and full refresh on the next tick") {
    for (const auto kind : {ShioajiTransportKind::Python, ShioajiTransportKind::Http}) {
        for (const std::string signal : {"401", "-32011", "AuthError", "TokenError", "auth subclass", "TOKEN is Expired",
                                         "SolClient SessionNotEstablished", "session NOT established", "ordinary timeout"}) {
            CAPTURE(signal);
            BrokerHarness15 h;
            h.tr->transport_kind = kind;
            RpcError err;
            err.code = signal == "-32011" ? -32011 : -32000;
            err.message = signal;
            if (signal == "401") err.data = FeedJson{{"status_code", 401}};
            if (signal == "AuthError" || signal == "TokenError") {
                err.data = FeedJson{{"exc_type", signal}};
                err.message = "denied";
            }
            if (signal == "auth subclass") err.data = FeedJson{{"exc_mro", FeedJson::array({"Custom", "AuthError"})}};
            int opens = 0, syncs = 0;
            bool forced = false;
            h.tr->handler = [&](const std::string& method, const FeedJson& p) -> RpcResult {
                if (method == "session.open") {
                    forced = p.value("force", false) && p.value("expect_login_id", 0) == 1;
                    return opened(++opens);
                }
                if (method == "order.sync") {
                    if (++syncs == 1) return tl::unexpected(err);
                    return FeedJson{{"trades", FeedJson::array()}};
                }
                return FeedJson::object();
            };
            SessionProbe broker(h);
            REQUIRE(broker.connect().connected);
            REQUIRE(broker.is_healthy());
            broker.stale_error(err);
            REQUIRE_FALSE(broker.forced());
            REQUIRE_FALSE(broker.refresh());
            REQUIRE(syncs == 1);
            const bool dead = signal != "ordinary timeout";
            CHECK(broker.forced() == dead);
            CHECK(broker.cut_off() == dead);
            CHECK_FALSE(broker.is_healthy());
            REQUIRE(broker.ensure_connected());
            CHECK(opens == (dead ? 2 : 1));
            CHECK(forced == dead);
            CHECK(broker.login_id() == opens);
            CHECK(syncs == 2);
            CHECK_FALSE(broker.forced());
            broker.disconnect();
        }
    }
}

TEST_CASE("W15-B1 Rule 6: a read-only SDK query also invalidates a dead session on the first call") {
    BrokerHarness15 h;
    int queries = 0;
    h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
        if (method == "session.open") return opened();
        if (method == "session.usage") {
            ++queries;
            RpcError err;
            err.data = FeedJson{{"session_invalid", true}, {"exc_type", "SessionNotEstablished"}};
            err.message = "unavailable";
            return tl::unexpected(err);
        }
        return FeedJson::object();
    };
    SessionProbe broker(h);
    REQUIRE(broker.connect().connected);
    (void)broker.get_api_usage(true);
    REQUIRE(queries == 1);
    CHECK(broker.forced());
    CHECK(broker.cut_off());
}

TEST_CASE("W15-B1 H02: multi-poll cancel retains the first three deals and rejects later contradictions") {
    for (const int mode : {0, 1, 2, 3}) {
        CAPTURE(mode);
        std::atomic<int> posts{0}, polls{0};
        native_test::MockShioajiV181Server srv;
        srv.set_handler([&](const native_test::RecordedRequest& req) -> native_test::MockResponse {
            if (req.path == "/api/v1/order/cancel_order") {
                ++posts;
                return {200, "{}"};
            }
            if (req.path != "/api/v1/order/trades") return {200, "{}"};
            const int poll = posts.load() == 0 ? 0 : ++polls;
            auto row = native_test::us_trade_json("U15", poll > 1 ? "Cancelled" : "Submitted",
                                                  "10", "0", poll > 1 ? "10" : "0");
            row["status"].erase("order_ts");
            if (poll == 1 && mode < 2) {
                row["status"]["deals"] = FeedJson::array({{{"seq", "1"}, {"quantity", "3"}, {"price", "180"}}});
            }
            if (poll > 1 && (mode == 1 || mode == 3)) row["order"]["quantity"] = "8";
            return {200, FeedJson::array({row}).dump()};
        });
        core::ManualClock clk{ny("2026-12-15", 10, 0), 100'000};
        const auto snap = make_mock_snap(srv.base_url());
        RequestFence fence{snap, clk.now_mono_ms() + 10'000, nullptr, nullptr, nullptr};
        NativeSessionState st;
        st.active_snap = snap;
        ProtocolTiming timing;
        for (auto& delay : timing.us_cancel_delays_ms) delay = 0;
        const auto result = handle_order_cancel(st, fence, clk, FeedJson{{"account", "us"}, {"order_id", "U15"},
            {"symbol", "AAPL"}, {"quantity", 10}, {"action", "Buy"}}, timing, false, {});
        REQUIRE(posts.load() == 1);
        REQUIRE(polls.load() >= 2);
        REQUIRE(result.has_value());
        CHECK(result->at("cancel_dispatched") == true);
        CHECK(result->at("cancel_verified") == (mode == 2));
        if (mode == 2) continue;
        CHECK(result->at("unverified_cancel") == true);
        CHECK(result->at("cancel_evidence_conflict") == true);
        if (mode == 3) CHECK(wire_ratio(result->at("deal_quantity")) == core::Ratio{});
        else {
            CHECK(wire_ratio(result->at("deal_quantity")) == core::Ratio::from_units(3));
            CHECK(result->at("trade").at("status").at("deals").size() == 1);
        }
        CHECK(st.trades_by_alias.at(make_trade_key(snap->h_acct, "U15")).conflicted);
    }
}

TEST_CASE("W15-B1 H04: no date hint does not allow an invalid lot, a missing account or contradictory dates") {
    for (const int mode : {0, 1, 2, 3}) {
        CAPTURE(mode);
        std::atomic<int> posts{0};
        native_test::MockShioajiV181Server srv;
        srv.set_handler([&](const native_test::RecordedRequest& req) -> native_test::MockResponse {
            if (req.path == "/api/v1/order/cancel_order") ++posts;
            if (req.path != "/api/v1/order/trades") return {200, "{}"};
            auto row = native_test::tw_trade_json("TW15", posts.load() ? "Cancelled" : "Submitted", 1, 0, posts.load());
            row["status"].erase("order_ts");
            row["status"]["order_datetime"] = "2026-12-15 09:30:00";
            if (mode == 1) row["order"]["order_lot"] = "NotOdd";
            if (mode == 2) row["order"].erase("account");
            if (mode == 3) row["order"]["trade_date"] = "20261214";
            return {200, FeedJson::array({row}).dump()};
        });
        core::ManualClock clk{ny("2026-12-15", 10, 0), 100'000};
        const auto snap = make_mock_snap(srv.base_url());
        RequestFence fence{snap, clk.now_mono_ms() + 10'000, nullptr, nullptr, nullptr};
        NativeSessionState st;
        st.active_snap = snap;
        ProtocolTiming timing;
        timing.tw_cancel_poll_step_ms = 0;
        const auto r = handle_order_cancel(st, fence, clk, FeedJson{{"account", "stock"}, {"order_id", "TW15"},
                                         {"symbol", "2330"}, {"action", "Buy"}, {"quantity", 1000}}, timing, false, {});
        CHECK(posts.load() == (mode == 0 ? 1 : 0));
        if (mode == 0) {
            REQUIRE(r.has_value());
            CHECK(r->at("cancel_verified") == true);
        } else {
            REQUIRE_FALSE(r.has_value());
            CHECK_FALSE(r.error().data.value("cancel_dispatched", true));
            CHECK_FALSE(r.error().outcome_unknown());
        }
    }
}

TEST_CASE("W15-B1 H06: native session selection, portfolio positions and balance accept each account alias") {
    for (const std::string alias : {"US", "INTL", "SUBBROKERAGE", "STOCK", "TW"}) {
        CAPTURE(alias);
        const bool us = alias != "TW" && alias != "STOCK";
        const std::string canonical = us ? "H" : "S";
        const auto code = us ? "AAPL" : "2330";
        core::ManualClock clock{ny("2026-12-15", 10, 0), 100'000};
        native_test::MockShioajiV181Server srv;
        srv.set_handler([&](const native_test::RecordedRequest& req) -> native_test::MockResponse {
            const auto& path = req.path;
            if (path == "/api/v1/info" || path == "/api/v1/health")
                return {200, FeedJson{{"name", "Shioaji API Server"}, {"status", "healthy"}, {"version", "1.8.1"},
                    {"simulation", true}, {"instance_id", srv.instance_id()}, {"token_stale", false}, {"ca_expired", false}}.dump()};
            if (path == "/api/v1/auth/accounts") {
                auto row = native_test::default_accounts_json()[0];
                row["account_type"] = alias;
                return {200, FeedJson::array({row}).dump()};
            }
            if (path == "/api/v1/order/trade_cache_health") return {200, R"({"state":"Healthy","reasons":[]})"};
            if (path == "/api/v1/auth/subscribe_trade")
                return {200, FeedJson{{"account", feeds::parse_feed_json(req.body)}, {"subscribe_trade", true}}.dump()};
            if (path == "/api/v1/stream/subscribe/halt_stk_us") return {200, R"({"success":true})"};
            if (path == "/api/v1/stream/us_halts") return {200, R"({"subscribed":true,"last_seq":1,"gaps":0,"ignored":0,"halts":[]})"};
            if (path == "/api/v1/order/trades") return {200, "[]"};
            if (path == "/api/v1/portfolio/position_unit" || path == "/api/v1/portfolio/account_balance") {
                if (feeds::parse_feed_json(req.body).at("account_type") != canonical) return {400, "{}"};
                if (path.ends_with("position_unit"))
                    return {200, FeedJson::array({{{"account_type", alias}, {"code", code}, {"quantity", 4}}}).dump()};
                return {200, FeedJson{{"account_type", alias}, {"currency", us ? "USD" : "TWD"},
                                      {"buying_power", 400}, {"balance", 500}}.dump()};
            }
            return {404, "{}"};
        });
        NativeTransportOptions opts;
        opts.tier = SidecarTier::Sim;
        opts.base_url_override = srv.base_url();
        opts.watchdog = false;
        auto transport = std::make_shared<NativeShioajiTransport>(opts, clock);
        REQUIRE(transport->start().has_value());
        const auto r = transport->call("session.open", FeedJson{{"api_key", "mock"}, {"secret_key", "mock"}, {"simulation", true}});
        REQUIRE(r.has_value());
        REQUIRE(r->at(us ? "us_account" : "stock_account").at("account_type") == canonical);
        const FeedJson params{{"session_id", r->at("session_id")}, {"login_id", r->at("login_id")}, {"account", alias}};
        const auto positions = transport->call("account.positions", params);
        REQUIRE(positions.has_value());
        CHECK(positions->at("positions").at(0).at("quantity") == 4);
        CHECK(positions->at("positions").at(0).at("account_type") == canonical);
        const auto balance = transport->call("account.balance", params);
        REQUIRE(balance.has_value());
        CHECK(balance->at("balance").at("account_type") == canonical);
        CHECK(balance->at("balance").at("balance") == 500);
        transport->stop();
    }
}

TEST_CASE("W15-B1 M05: attaching login one drains only its events, preserving future coverage loss") {
    BrokerHarness15 h;
    h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
        if (method == "session.open") {
            for (int login : {1, 2})
                h.tr->emit_to_all("evt.halt", FeedJson{{"session_id", "sid-15"}, {"login_id", login}, {"region", "US"},
                    {"scope", "coverage"}, {"publish_seq", login == 1 ? 2 : 5}, {"halt_coverage_ok", login == 1}});
            return opened();
        }
        return FeedJson{{"trades", FeedJson::array()}};
    };
    ShioajiUSBroker broker(h.deps(), h.creds);
    REQUIRE(broker.connect().connected);
    REQUIRE(broker.login_id() == 1);
    REQUIRE(broker.is_halt_coverage_ok());
    auto peer = opened(2);
    peer["kind"] = "relogin";
    peer["publish_seq"] = 4;
    h.tr->emit_to_all("evt.session", peer);
    REQUIRE(broker.login_id() == 2);
    CHECK_FALSE(broker.is_halt_coverage_ok());
}

TEST_CASE("W15-B1 M06: an OTC inner echo contradicts an otherwise identical TSE reserve") {
    const FeedJson leg{{"contract", {{"code", "2330"}, {"exchange", "TSE"}}}, {"share", 1000}, {"status", true}};
    auto response = leg;
    response["response"] = leg;
    const auto verify = [&] { return parse_reserve_response_checked(response, "2330", Shares::of(1000), "", "").kind; };
    REQUIRE(verify() == ReserveOutcomeKind::Accepted);
    response["response"]["contract"]["exchange"] = "OTC";
    CHECK(verify() == ReserveOutcomeKind::OutcomeUnknown);
}

TEST_CASE("W15-B1 H03 H13: only dated working TW and US acknowledgements qualify, malformed rejection stays unknown") {
    for (bool tw : {false, true}) {
        CAPTURE(tw);
        BrokerHarness15 h;
        FeedJson reply;
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") return opened();
            if (m == "order.place") return reply;
            return FeedJson{{"trades", FeedJson::array()}};
        };
        std::unique_ptr<ShioajiBrokerBase> broker;
        if (tw) broker = std::make_unique<ShioajiTWBroker>(h.deps(), h.creds);
        else broker = std::make_unique<ShioajiUSBroker>(h.deps(), h.creds);
        REQUIRE(broker->connect().connected);
        const auto req = request_for(tw);
        for (const std::string state : {"Submitted", "PendingSubmit", "pending_submit", "Inactive", "undated"}) {
            CAPTURE(state);
            reply = order_wire(tw, state, state == "undated" ? "Submitted" : state);
            if (state == "undated") reply["trade"]["order"].erase("trade_date");
            const auto result = broker->place_order(req);
            REQUIRE(result.status == OrderOutcome::Submitted);
            REQUIRE(result.initial_trade);
            const bool pending = state != "Submitted" && state != "undated";
            CHECK(result.initial_trade->status == (pending ? TradeStatus::Unknown : TradeStatus::Submitted));
            CHECK(result.initial_trade->unproven_working == pending);
            CHECK(result.initial_trade->order_qty == req.quantity);
            CHECK(result.initial_trade->has_action);
            CHECK(result.initial_trade->trade_date_ymd == (state == "undated" ? "" : "2026-12-15"));
        }
        for (const std::string inner : {"PendingSubmit", "Inactive"}) {
            reply = order_wire(tw, "normalized", inner);
            reply["status"] = "Submitted";
            const auto normalized = broker->place_order(req);
            CHECK(normalized.status == OrderOutcome::Submitted);
            REQUIRE(normalized.initial_trade);
            CHECK(normalized.initial_trade->status == TradeStatus::Unknown);
            CHECK(normalized.initial_trade->unproven_working);
        }
        reply = order_wire(tw, "unrelated", "Submitted");
        reply["trade"]["order"]["account"]["account_id"] = "other";
        CHECK_FALSE(broker->place_order(req).initial_trade.has_value());
        for (const std::string state : {"Failed", "Rejected"}) {
            reply = order_wire(tw, "bad", state);
            reply["trade"]["status"]["deals"] = 123;
            CHECK(broker->place_order(req).status == OrderOutcome::Unknown);
        }
    }
}

TEST_CASE("W15-B1 H12 M02: corrupt TW place does not seed lot cache and an unrelated clean fill remains usable") {
    BrokerHarness15 h;
    auto bad = order_wire(true, "bad", "Submitted");
    // Both rows pass the early shape guard. The parser must reject the conflicting sequence
    // before committing the Common-lot hint, even though order id, day, and unit all look valid.
    bad["trade"]["status"]["deals"] = FeedJson::array({
        {{"seq", "1"}, {"quantity", 1}, {"price", 600}},
        {{"seq", "1"}, {"quantity", 1}, {"price", 599}}});
    auto good = order_wire(true, "good", "Filled");
    good["deal_quantity"] = 1;
    good["trade"]["status"]["deal_quantity"] = 1;
    good["trade"]["status"]["deals"] = FeedJson::array({{{"seq", "1"}, {"quantity", 1}, {"price", 600}}});
    auto missing = order_wire(true, "bad", "Submitted");
    missing["trade"]["order"].erase("order_lot");
    auto malformed = order_wire(true, "other", "Submitted");
    malformed["trade"]["order"].erase("action");
    auto working = order_wire(true, "working", "Submitted");
    auto pending = order_wire(true, "pending", "PendingSubmit");
    h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
        if (m == "session.open") return opened();
        if (m == "order.place") return bad;
        if (m == "order.sync") return FeedJson{{"trades", FeedJson::array({malformed, missing, good, pending, working})}};
        return FeedJson::object();
    };
    ShioajiTWBroker tw(h.deps(), h.creds);
    REQUIRE(tw.connect().connected);
    REQUIRE(tw.place_order(request_for(true)).status == OrderOutcome::Unknown);
    const auto batch = tw.sync_open_orders_multi({"bad", "good", "pending", "other"}, true);
    CHECK(batch.at("bad").at(0).identity_conflict);
    CHECK(batch.at("other").at(0).identity_conflict);
    CHECK(batch.at("good").at(0).status == TradeStatus::Filled);
    CHECK(batch.at("good").at(0).filled_qty == Shares::of(1000));
    CHECK(batch.at("pending").at(0).status == TradeStatus::Unknown);
    CHECK(batch.at("pending").at(0).unproven_working);
    CHECK(batch.at("pending").at(0).status_detail == "pending_submit");
    CHECK_FALSE(tw.cancel_order_checked("other", {}).ok);
    CHECK(h.tr->cancel_rpcs == 0);
    (void)tw.cancel_order_checked("working", {});
    CHECK(h.tr->cancel_rpcs == 1);
}

TEST_CASE("W15-B1 M04: pre-write transport timeout is definitively unsent") {
    BrokerHarness15 h;
    const auto working = order_wire(true, "TW-ABORT", "Submitted");
    h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
        if (method == "session.open") return opened();
        if (method == "order.sync") return FeedJson{{"trades", FeedJson::array({working})}};
        if (method == "order.cancel") {
            RpcError err;
            err.transport = true;
            err.timeout = true;
            err.message = "aborted before write";
            err.data = FeedJson{{"outcome_unknown", false}, {"cancel_dispatched", false}};
            return tl::unexpected(err);
        }
        return FeedJson::object();
    };
    ShioajiTWBroker tw(h.deps(), h.creds);
    REQUIRE(tw.connect().connected);
    const auto cancel = tw.cancel_order_checked("TW-ABORT", {});
    CHECK(h.tr->cancel_rpcs == 1);
    CHECK_FALSE(cancel.ok);
    CHECK(cancel.dispatch == CancelDispatchState::Unsent);
}

}  // TEST_SUITE
