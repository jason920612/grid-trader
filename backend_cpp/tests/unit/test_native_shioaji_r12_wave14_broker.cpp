// Wave R14 Broker, Native Protocol, Reserve & Dashboard Stamp regression suite (Round 12 + AG R12):
//   R12-02 + NEW-R12-P1-2 (P0/P1: native cancel overcoverage d+c>q, exact d+c==q, merged-max contradiction, archived checks)
//   R12-04 (P0: undated native sync never injects rollover_day, excluded from alias_by_current & fast-cancel, unknown TW lot refused)
//   R12-07 + NEW-R12-P2-2 (P1/P2: irreversible canonical_trade_date:"CONFLICT" in native; date_conflict clears order_datetime_ms & trade_date_ymd)
//   R12-08 (P1: native INTL/SUBBROKERAGE/US -> H and STOCK/TW -> S account aliases in matching & normalization)
//   R12-10 + NEW-R12-P3-2 (P1/P3: staged TW lot_mult_ immune to contradictory/ambiguous rows; place_order rejects contradicting order_lot; archived lot/seq checks)
//   R12-16 (P2: native handle_order_cancel returns cancel_dispatched=false on refusal & true on POST)
//   R12-18 + NEW-R12-P3-4 (P2/P3: unified reserve schema/echo validator before Rejected & Accepted; structured info preserved)
//   R12-19 + NEW-R12-P3-1 (P2/P3: symmetric fail-closed invalid LedgerStamp on get_meta, get_overlay_meta, and account_row)
#include "m3_env.hpp"
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"
#include "native_mock_v181.hpp"

#include "api/dashboard_live.hpp"
#include "api/routes_accounts.hpp"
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

class ScriptedTransport14 : public IShioajiTransport {
public:
    ShioajiTransportKind transport_kind{ShioajiTransportKind::Http};
    SidecarTier tier_val{SidecarTier::Sim};
    std::function<RpcResult(const std::string&, const FeedJson&)> handler;
    std::mutex mu;
    std::map<std::string, SidecarRpc::EventHandler> handlers;

    tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
    void stop() override {}
    RpcResult call(const std::string& method, FeedJson params, int) override {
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
    [[nodiscard]] bool ready() const override { return true; }
    [[nodiscard]] int generation() const override { return 1; }
    [[nodiscard]] SidecarTier tier() const noexcept override { return tier_val; }
    [[nodiscard]] ShioajiTransportKind kind() const noexcept override { return transport_kind; }
    [[nodiscard]] std::string last_error() const override { return {}; }
};

struct BrokerHarness14 {
    std::shared_ptr<ScriptedTransport14> tr = std::make_shared<ScriptedTransport14>();
    core::ManualClock clock{ny("2026-12-15", 10, 0), 100'000};
    m3test::MockHttp http;
    market::QuoteBoard board;
    market::TwseCalendarRegistry cal;
    feeds::MarketDataProvider md{feeds::MdpOptions{core::Market::US, 60'000, true, true}, http, clock, cal};
    SessionPool pool;
    ShioajiCredentials creds{"k", "s", "", "", "", true};

    ShioajiDeps deps() { return ShioajiDeps{tr, md, board, clock, cal, pool}; }
};

std::shared_ptr<SessionSnapshot> make_mock_snap14(const std::string& base_url) {
    auto s = std::make_shared<SessionSnapshot>();
    s->session_id = "sid-r14";
    s->login_id = 1;
    s->lease_epoch = 1;
    s->daemon_gen = 1;
    s->simulation = true;
    s->endpoint.base_url = base_url;
    s->endpoint.auth_header = "Bearer mock-tok";
    s->instance_id = "inst-v181-01";
    s->s_acct = AccountSelector{"S", "9A95", "0123456", "P0001", true};
    s->h_acct = AccountSelector{"H", "9A95", "H999999", "P0001", true};
    return s;
}

}  // namespace

TEST_SUITE("native_shioaji_r12_wave14_broker") {

TEST_CASE("W14-B1: R12-02/NEW-R12-P1-2 cancel overcoverage & archived checks; R12-07/NEW-R12-P2-2 irreversible CONFLICT") {
    const AccountSelector tw_acct{"S", "9A95", "0123456", "P0001", true};
    const AccountSelector us_acct{"H", "9A95", "H999999", "P0001", true};

    // 1. R12-02: TW & US verify_*_cancel_evidence reject overcoverage (d+c>q), accept exact d+c==q & TW IOC/FOK obs_c==0!
    {
        FeedJson tw_over = native_test::tw_trade_json("OV-TW", "Cancelled", 10, 4, 7, "SQ1", "OR1");
        tw_over["status"]["order_ts"] = 1797213600;
        CHECK(verify_tw_cancel_evidence(Ratio::from_units(10), Ratio{}, Ratio{}, tw_over, tw_acct, "OV-TW", true) ==
              CancelVerifyOutcome::Unconfirmed);

        FeedJson tw_exact = native_test::tw_trade_json("EX-TW", "Cancelled", 10, 4, 6, "SQ2", "OR2");
        tw_exact["status"]["order_ts"] = 1797213600;
        CHECK(verify_tw_cancel_evidence(Ratio::from_units(10), Ratio{}, Ratio{}, tw_exact, tw_acct, "EX-TW", true) ==
              CancelVerifyOutcome::ConfirmedCancelled);

        // R28-S1-P1-01: TW IOC/FOK auto-cancel exception requires ZERO fills (partial fill with missing/zero cancel_qty is Unconfirmed).
        FeedJson tw_ioc_part = native_test::tw_trade_json("IOC-TW", "Cancelled", 10, 4, 0, "SQ3", "OR3");
        tw_ioc_part["order"]["time_in_force"] = "IOC";
        tw_ioc_part["order"]["order_type"] = "IOC";
        tw_ioc_part["status"]["order_quantity"] = 0;
        tw_ioc_part["status"]["order_ts"] = 1797213600;
        CHECK(verify_tw_cancel_evidence(Ratio::from_units(10), Ratio{}, Ratio{}, tw_ioc_part, tw_acct, "IOC-TW", true) ==
              CancelVerifyOutcome::Unconfirmed);

        // Zero-fill TW IOC/FOK auto-cancel with explicit status.order_quantity == 0 remains ConfirmedCancelled (D12).
        FeedJson tw_ioc_zero = native_test::tw_trade_json("IOC-TW-ZERO", "Cancelled", 10, 0, 0, "SQ3Z", "OR3Z");
        tw_ioc_zero["order"]["time_in_force"] = "IOC";
        tw_ioc_zero["order"]["order_type"] = "IOC";
        tw_ioc_zero["status"]["order_quantity"] = 0;
        tw_ioc_zero["status"]["order_ts"] = 1797213600;
        CHECK(verify_tw_cancel_evidence(Ratio::from_units(10), Ratio{}, Ratio{}, tw_ioc_zero, tw_acct, "IOC-TW-ZERO", true) ==
              CancelVerifyOutcome::ConfirmedCancelled);

        FeedJson us_over = native_test::us_trade_json("OV-US", "Cancelled", "10", "10", "5", FeedJson::array(), "USD", "H999999");
        us_over["status"]["order_ts"] = 1797213600;
        CHECK(verify_us_cancel_evidence(Ratio::from_units(10), Ratio{}, Ratio{}, us_over, us_acct, "OV-US", true) ==
              CancelVerifyOutcome::Unconfirmed);

        // enforce_cancel_evidence_on_wire quarantines overcovering raw trade!
        FeedJson norm_ov = normalize_trade_wire(us_over, {}, true);
        enforce_cancel_evidence_on_wire(norm_ov, us_over, true, us_acct, nullptr, true);
        CHECK(norm_ov.value("unverified_cancel", false));
        CHECK(norm_ov.value("status", "") == "Unknown");
    }

    // 2. R12-10 + NEW-R12-P1-2: archived prior-day row checks lot_mult, seqno/ordno, AND d+c<=q!
    {
        NativeSessionState st;
        FeedJson d1 = native_test::tw_trade_json("ARC-1", "Cancelled", 10, 6, 4, "SQ-A", "OR-A");
        d1["status"]["order_ts"] = 1797213600;  // 2026-12-14
        REQUIRE(remember_trade_locked(st, 1, d1, tw_acct, "2026-12-14"));
        // Roll over same broker_order_id on 2026-12-15 -> archives 2026-12-14 into archived_trades_by_day!
        FeedJson d2 = native_test::tw_trade_json("ARC-1", "Submitted", 5, 0, 0, "SQ-B", "OR-B");
        d2["status"]["order_ts"] = 1797300000;  // 2026-12-15
        REQUIRE(remember_trade_locked(st, 1, d2, tw_acct, "2026-12-15"));
        REQUIRE(st.archived_trades_by_day.count({make_trade_key(tw_acct, "ARC-1"), "2026-12-14"}) == 1U);

        // Archived update with contradicting order_lot (IntradayOdd vs Common) -> MUST reject & mark conflicted!
        FeedJson bad_lot = d1;
        bad_lot["order"]["order_lot"] = "IntradayOdd";
        CHECK_FALSE(remember_trade_locked(st, 1, bad_lot, tw_acct, "2026-12-14"));
        CHECK(st.archived_trades_by_day.at({make_trade_key(tw_acct, "ARC-1"), "2026-12-14"}).conflicted);

        // Archived update with merged maxima contradiction (max_d(6) + max_c(6) = 12 > 10) -> MUST reject & poison!
        FeedJson d1b = native_test::tw_trade_json("ARC-2", "Cancelled", 10, 6, 4, "SQ-2", "OR-2");
        d1b["status"]["order_ts"] = 1797213600;
        REQUIRE(remember_trade_locked(st, 1, d1b, tw_acct, "2026-12-14"));
        FeedJson d2b = native_test::tw_trade_json("ARC-2", "Submitted", 5, 0, 0, "SQ-2N", "OR-2N");
        d2b["status"]["order_ts"] = 1797300000;
        REQUIRE(remember_trade_locked(st, 1, d2b, tw_acct, "2026-12-15"));
        FeedJson bad_merge = d1b;
        bad_merge["status"]["deal_quantity"] = 4;
        bad_merge["status"]["cancel_quantity"] = 6;  // max_d(6) + max_c(6) = 12 > 10!
        CHECK_FALSE(remember_trade_locked(st, 1, bad_merge, tw_acct, "2026-12-14"));
        CHECK(st.archived_trades_by_day.at({make_trade_key(tw_acct, "ARC-2"), "2026-12-14"}).conflicted);
    }

    // 3. R12-07 + NEW-R12-P2-2: incoming canonical_trade_date:"CONFLICT" is irreversible; shioaji_deals clears dates!
    {
        FeedJson raw = native_test::us_trade_json("CONF-1", "Submitted", "10", "0", "0", FeedJson::array(), "USD", "H1");
        raw["status"]["order_ts"] = 1797213600;
        raw["status"]["canonical_trade_date"] = "CONFLICT";
        const FeedJson norm = normalize_trade_wire(raw, {}, true);
        CHECK(norm["trade"]["status"].value("canonical_trade_date", "") == "CONFLICT");

        // Common parser (shioaji_deals.cpp): date conflict MUST clear BOTH order_datetime_ms AND trade_date_ymd!
        BrokerHarness14 h;
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") {
                return FeedJson{{"session_id", "sid-us14"}, {"login_id", 1}, {"accounts", FeedJson::array()},
                                {"us_account", {{"broker_id", "9A95"}, {"account_id", "H1"}, {"signed", true}}},
                                {"us_halts", FeedJson::array()}, {"halt_coverage_ok", true}, {"publish_seq", 1}};
            }
            if (m == "order.sync") return FeedJson{{"trades", FeedJson::array({norm})}};
            return FeedJson::object();
        };
        ShioajiUSBroker us(h.deps(), h.creds);
        REQUIRE(us.connect().connected);
        const auto m = us.sync_open_orders_multi({"CONF-1"}, true);
        REQUIRE(m.count("CONF-1") == 1U);
        REQUIRE(m.at("CONF-1").size() == 1U);
        const auto& parsed = m.at("CONF-1")[0];
        CHECK(parsed.identity_conflict);
        CHECK(parsed.status == TradeStatus::Unknown);
        CHECK_FALSE(parsed.order_datetime_ms.has_value());
        CHECK(parsed.trade_date_ymd.empty());
    }
}

TEST_CASE("W14-B2: R12-04 undated sync & cancel_dispatched; R12-08 native aliases; R12-10/NEW-R12-P3-2 TW lot staging") {
    // 1. R12-04 + R12-16: undated sync row gets trading_day_proven=false, excluded from alias_by_current & fast-cancel,
    //    and handle_order_cancel sets cancel_dispatched=false on refusal & true on POST!
    {
        native_test::MockShioajiV181Server srv;
        std::atomic<int> cancel_posts{0};
        bool return_undated = true;
        bool return_unknown_lot = false;
        srv.set_handler([&](const native_test::RecordedRequest& req) -> native_test::MockResponse {
            if (req.path == "/api/v1/order/trades") {
                FeedJson t = native_test::tw_trade_json("TW-UND14", "Submitted", 1, 0, 0);
                if (return_undated) {
                    t["status"].erase("order_ts");
                    t["status"].erase("order_datetime");
                    t["order"].erase("trade_date");
                } else {
                    t["status"]["order_datetime"] = "2026-12-15 09:30:00";
                    t["status"].erase("order_ts");
                }
                if (return_unknown_lot) t["order"].erase("order_lot");
                return {200, FeedJson::array({t}).dump()};
            }
            if (req.path == "/api/v1/order/cancel_order") {
                ++cancel_posts;
                return {200, R"({"status":"ok"})"};
            }
            return {200, "{}"};
        });
        core::ManualClock clk{ny("2026-12-15", 10, 0), 100'000};
        auto snap = make_mock_snap14(srv.base_url());
        RequestFence fence{snap, clk.now_mono_ms() + 10'000, nullptr, nullptr, nullptr};
        NativeSessionState st;
        st.active_snap = snap;
        st.sse_live = true;
        st.s_baseline = true;
        st.s_baseline_day = "2026-12-15";
        st.s_health_ok = true;

        const auto synced = handle_order_sync(st, fence, clk, FeedJson{{"account", "stock"}, {"refresh", true}}, false, {});
        REQUIRE(synced.has_value());
        const auto tk = make_trade_key(snap->s_acct, "TW-UND14");
        REQUIRE(st.trades_by_alias.count(tk) == 1U);
        CHECK_FALSE(st.trades_by_alias.at(tk).trading_day_proven);
        CHECK(st.trades_by_alias.at(tk).trading_day.empty());
        CHECK(st.alias_by_current.empty());

        ProtocolTiming timing;
        timing.tw_cancel_poll_step_ms = 5;
        timing.tw_cancel_poll_window_ms = 200;
        // Undated row MUST refuse POST and report cancel_dispatched=false!
        const auto c_und = handle_order_cancel(
            st, fence, clk,
            FeedJson{{"order_id", "TW-UND14"}, {"market", "TW"}, {"symbol", "2330"}, {"action", "Buy"},
                     {"quantity", 1000}, {"order_date", "2026-12-15"}},
            timing, false, {});
        REQUIRE_FALSE(c_und.has_value());
        CHECK(cancel_posts.load() == 0);
        CHECK(c_und.error().data.value("cancel_dispatched", true) == false);

        // Dated row with missing/unknown TW order_lot MUST ALSO refuse POST!
        return_undated = false;
        return_unknown_lot = true;
        const auto c_lot = handle_order_cancel(
            st, fence, clk,
            FeedJson{{"order_id", "TW-UND14"}, {"market", "TW"}, {"symbol", "2330"}, {"action", "Buy"},
                     {"quantity", 1000}, {"order_date", "2026-12-15"}},
            timing, false, {});
        REQUIRE_FALSE(c_lot.has_value());
        CHECK(cancel_posts.load() == 0);
        CHECK(c_lot.error().data.value("cancel_dispatched", true) == false);
    }

    // 2. R12-08: native trade_matches_account & normalize_trade_wire canonicalize INTL/SUBBROKERAGE/US & STOCK/TW!
    {
        const AccountSelector us_acct{"H", "9A95", "H1", "P1", true};
        const AccountSelector tw_acct{"S", "9A95", "S1", "P1", true};
        for (const char* at : {"INTL", "SUBBROKERAGE", "US", "AccountType.H"}) {
            FeedJson tr = native_test::us_trade_json("AL-US", "Submitted", "5", "0", "0", FeedJson::array(), "USD", "H1");
            tr["order"]["account"] = {{"account_type", at}, {"broker_id", "9A95"}, {"account_id", "H1"}};
            CHECK(trade_matches_account(tr, us_acct));
            const FeedJson nw = normalize_trade_wire(tr, {}, true);
            CHECK(nw["trade"]["order"]["account"].value("account_type", "") == "H");
        }
        for (const char* at : {"STOCK", "TW", "AccountType.S"}) {
            FeedJson tr = native_test::tw_trade_json("AL-TW", "Submitted", 1, 0, 0);
            tr["order"]["account"] = {{"account_type", at}, {"broker_id", "9A95"}, {"account_id", "S1"}};
            CHECK(trade_matches_account(tr, tw_acct));
            const FeedJson nw = normalize_trade_wire(tr, {}, false);
            CHECK(nw["trade"]["order"]["account"].value("account_type", "") == "S");
        }
    }

    // 3. R12-10 + NEW-R12-P3-2: ambiguous same-day TW batch MUST NOT contaminate lot_mult_; contradicting place_order echo quarantines!
    {
        BrokerHarness14 h;
        int phase = 0;
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") {
                return FeedJson{{"session_id", "sid-tw14"}, {"login_id", 1}, {"accounts", FeedJson::array()},
                                {"stock_account", {{"broker_id", "9A95"}, {"account_id", "S1"}, {"signed", true}}}};
            }
            if (m == "order.sync") {
                if (phase == 0) {
                    // Ambiguous same-day duplicate: two rows for TW-CONT on 2026-12-15 (one IntradayOdd, one Common)!
                    return FeedJson{{"trades", FeedJson::array({
                        FeedJson{{"order_id", "TW-CONT"}, {"status", "Submitted"}, {"deal_quantity", 0}, {"cancel_quantity", 0},
                                 {"trade", {{"contract", {{"code", "2330"}}},
                                            {"order", {{"id", "TW-CONT"}, {"action", "Buy"}, {"quantity", 1}, {"order_lot", "IntradayOdd"},
                                                       {"price", 600}, {"account", {{"account_type", "S"}, {"account_id", "S1"}}}}},
                                            {"status", {{"status", "Submitted"}, {"order_datetime", "2026-12-15 09:10:00"},
                                                        {"deal_quantity", 0}, {"cancel_quantity", 0}, {"deals", FeedJson::array()}}}}}},
                        FeedJson{{"order_id", "TW-CONT"}, {"status", "Submitted"}, {"deal_quantity", 0}, {"cancel_quantity", 0},
                                 {"trade", {{"contract", {{"code", "2330"}}},
                                            {"order", {{"id", "TW-CONT"}, {"action", "Buy"}, {"quantity", 1}, {"order_lot", "Common"},
                                                       {"price", 600}, {"account", {{"account_type", "S"}, {"account_id", "S1"}}}}},
                                            {"status", {{"status", "Submitted"}, {"order_datetime", "2026-12-15 09:10:00"},
                                                        {"deal_quantity", 0}, {"cancel_quantity", 0}, {"deals", FeedJson::array()}}}}}},
                    })}};
                }
                // Next sync omits order_lot -> MUST stay Unknown (proving ambiguous batch did NOT contaminate lot_mult_!)
                return FeedJson{{"trades", FeedJson::array({
                    FeedJson{{"order_id", "TW-CONT"}, {"status", "Submitted"}, {"deal_quantity", 0}, {"cancel_quantity", 0},
                             {"trade", {{"contract", {{"code", "2330"}}},
                                        {"order", {{"id", "TW-CONT"}, {"action", "Buy"}, {"quantity", 1},
                                                   {"price", 600}, {"account", {{"account_type", "S"}, {"account_id", "S1"}}}}},
                                        {"status", {{"status", "Submitted"}, {"order_datetime", "2026-12-15 09:10:00"},
                                                    {"deal_quantity", 0}, {"cancel_quantity", 0}, {"deals", FeedJson::array()}}}}}},
                })}};
            }
            if (m == "order.place") {
                // Request is 1000 sh Common, but broker echoes contradicting IntradayOdd -> MUST quarantine to Unknown!
                return FeedJson{{"order_id", "TW-PECHO"}, {"status", "Submitted"},
                                {"trade", {{"contract", {{"code", "2330"}}},
                                           {"order", {{"id", "TW-PECHO"}, {"action", "Buy"}, {"quantity", 1}, {"order_lot", "IntradayOdd"},
                                                      {"price", 600}, {"account", {{"account_type", "S"}, {"account_id", "S1"}}}}},
                                           {"status", {{"status", "Submitted"}, {"order_datetime", "2026-12-15 09:30:00"},
                                                       {"deal_quantity", 0}, {"cancel_quantity", 0}, {"deals", FeedJson::array()}}}}}};
            }
            return FeedJson::object();
        };
        ShioajiTWBroker tw(h.deps(), h.creds);
        REQUIRE(tw.connect().connected);
        const auto m0 = tw.sync_open_orders_multi({"TW-CONT"}, true);
        REQUIRE(m0.count("TW-CONT") == 1U);
        CHECK(m0.at("TW-CONT")[0].identity_conflict);
        phase = 1;
        const auto m1 = tw.sync_open_orders_multi({"TW-CONT"}, true);
        REQUIRE(m1.count("TW-CONT") == 1U);
        CHECK(m1.at("TW-CONT")[0].identity_conflict);
        CHECK(m1.at("TW-CONT")[0].status == TradeStatus::Unknown);

        // NEW-R12-P3-2: place_order echoing contradicting order_lot quarantines to Unknown (never overwrites lot_mult_!)
        BrokerOrderRequest req;
        req.symbol = core::Symbol("2330");
        req.action = Action::Buy;
        req.quantity = Shares::of(1000);
        req.order_type = core::OrderType::Lmt;
        req.tif = storage::TifType::Rod;
        req.limit_price = core::OrderPx::snap(px("600.00"), px("1.00"), core::Round::HalfEven).value();
        const auto pr = tw.place_order(req);
        CHECK(pr.status == OrderOutcome::Unknown);
    }
}

TEST_CASE("W14-B3: R12-18/NEW-R12-P3-4 symmetric reserve schema validation; R12-19/NEW-R12-P3-1 fail-closed invalid stamps") {
    // 1. R12-18 + NEW-R12-P3-4: common & native reserve validators reject bad exchange/region/security_type/data/info/broker_id
    //    on status:false BEFORE returning Rejected; valid structured info object preserved on clean reject!
    {
        CHECK(parse_reserve_response_checked(
                  FeedJson{{"status", false}, {"data", 123}, {"info", "err"}}, "2330", Shares::of(1000), "S1", "9A95")
                  .kind == ReserveOutcomeKind::OutcomeUnknown);
        CHECK(parse_reserve_response_checked(
                  FeedJson{{"status", false}, {"info", 456}}, "2330", Shares::of(1000), "S1", "9A95")
                  .kind == ReserveOutcomeKind::OutcomeUnknown);
        CHECK(parse_reserve_response_checked(
                  FeedJson{{"status", false}, {"contract", {{"code", "2330"}, {"exchange", "NASDAQ"}}}, {"info", "err"}},
                  "2330", Shares::of(1000), "S1", "9A95")
                  .kind == ReserveOutcomeKind::OutcomeUnknown);
        CHECK(parse_reserve_response_checked(
                  FeedJson{{"status", false}, {"account", {{"broker_id", "OTHER"}, {"account_id", "S1"}, {"account_type", "S"}}}},
                  "2330", Shares::of(1000), "S1", "9A95")
                  .kind == ReserveOutcomeKind::OutcomeUnknown);
        CHECK(parse_reserve_response_checked(
                  FeedJson{{"status", false}, {"account", {{"broker_id", "9A95"}, {"account_id", "S1"}, {"account_type", "H"}}}},
                  "2330", Shares::of(1000), "S1", "9A95")
                  .kind == ReserveOutcomeKind::OutcomeUnknown);

        native_test::MockShioajiV181Server srv;
        int rmode = 0;
        srv.set_handler([&](const native_test::RecordedRequest& req) -> native_test::MockResponse {
            if (req.path.find("/api/v1/contract") == 0) {
                return {200, R"({"security_type":"STK","region":"TW","exchange":"TSE","code":"2330"})"};
            }
            if (req.path == "/api/v1/order/reserve_stock") {
                if (rmode == 0) return {200, R"({"status":false,"contract":{"code":"2330","exchange":"OTC","region":"TW","security_type":"STK"},"info":"bad_exch"})"};
                if (rmode == 1) return {200, R"({"status":false,"contract":{"code":"2330","exchange":"TSE","region":"US","security_type":"STK"},"info":"bad_reg"})"};
                if (rmode == 2) return {200, R"({"status":false,"contract":{"code":"2330","exchange":"TSE","region":"TW","security_type":"FUT"},"info":"bad_sec"})"};
                return {200, R"({"status":false,"info":{"contract":{"code":"2330","exchange":"TSE"},"share":1000},"msg":"額度不足"})"};
            }
            return {200, "{}"};
        });
        core::ManualClock clk{ny("2026-12-15", 10, 0), 100'000};
        auto snap = make_mock_snap14(srv.base_url());
        RequestFence fence{snap, clk.now_mono_ms() + 10'000, nullptr, nullptr, nullptr};
        NativeSessionState st;
        st.active_snap = snap;
        st.contracts[{"TW", "2330"}] = CachedContract{"TW", "2330", "TSE", "STK", "2026-12-15",
                                                      FeedJson{{"security_type", "STK"}, {"region", "TW"}, {"exchange", "TSE"}, {"code", "2330"}}};
        const FeedJson p = {{"code", "2330"}, {"share", 1000}};
        for (int m : {0, 1, 2}) {
            rmode = m;
            const auto r = handle_stock_reserve(st, fence, clk, p, {});
            REQUIRE_FALSE(r.has_value());
            CHECK(r.error().outcome_unknown());
        }
        // Clean reject with structured object info preserves info object & sets clean msg!
        rmode = 3;
        const auto ok_rej = handle_stock_reserve(st, fence, clk, p, {});
        INFO("ok_rej err=" << (ok_rej.has_value() ? std::string() : ok_rej.error().message));
        REQUIRE(ok_rej.has_value());
        CHECK((*ok_rej)["response"]["info"].is_object());
        CHECK(parse_reserve_response_checked(*ok_rej, "2330", Shares::of(1000), "0123456", "9A95").kind ==
              ReserveOutcomeKind::Rejected);
    }

    // 2. R12-19 + NEW-R12-P3-1: get_meta & get_overlay_meta fail closed symmetrically when EITHER expected OR cached stamp is invalid!
    {
        api::DashboardCache cache;
        storage::LedgerStamp valid_s;
        valid_s.valid = true;
        valid_s.data_version = 10;
        storage::LedgerStamp invalid_s;
        cache.put(BrokerType::Paper, 1, 1'000, api::Json{{"ok", true}}, std::nullopt, valid_s);
        CHECK(cache.get_meta(BrokerType::Paper, 1, 1'100, valid_s).has_value());
        CHECK_FALSE(cache.get_meta(BrokerType::Paper, 1, 1'100, invalid_s).has_value());  // invalid expected -> MISS!

        cache.put(BrokerType::Paper, 1, 1'000, api::Json{{"ok", true}}, std::nullopt, invalid_s);
        CHECK_FALSE(cache.get_meta(BrokerType::Paper, 1, 1'100, valid_s).has_value());    // invalid cached -> MISS!

        cache.put_overlay(BrokerType::Paper, 1, 1'000, api::Json{{"connected", true}}, std::nullopt, valid_s);
        CHECK(cache.get_overlay_meta(BrokerType::Paper, 1, 1'100, false, 300'000, valid_s).has_value());
        CHECK_FALSE(cache.get_overlay_meta(BrokerType::Paper, 1, 1'100, false, 300'000, invalid_s).has_value());
        const auto st_inv = cache.get_overlay_meta(BrokerType::Paper, 1, 1'100, true, 300'000, invalid_s);
        REQUIRE(st_inv.has_value());
        CHECK(st_inv->cross_version);
        CHECK(st_inv->stale_fallback);
    }
}

}  // TEST_SUITE
