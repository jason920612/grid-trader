// Wave R9 Broker, Sidecar Kill Gate, Native Cancel Evidence, Deals & Halt Coverage regression suite (Round 7 + AG R7):
//   R7-01 (account pinning across peer relogin drift AND subsequent auto-reconnect on TW + US)
//   R7-03 + AG-P0-1 + AG-P2-1 (dual-account shared SidecarSupervisor monotonic wire_seq vs per-account src_seq)
//   R7-04 + AG-P1-2 + AG-P1-3 (Native TW/US PendingCancel/WaitCancel/CancelPending never promoted to Cancelled; US 0.5+2.5=3.0)
//   R7-05 + R7-15 + R7-16 + R7-17 + R7-18 + AG-P3-3 (deal_conflict quarantine before full-qty fill, 3-row null-first seq
//     conflict, unpriced cancel w/ limit price stays quarantined, mixed-seq sort, 1e8*1e7 overflow localization, sub-1e-8)
//   R7-13 + R7-14 + R7-21 + R7-22 + R7-23 + AG-P3-1 (zero watermark regression rejected, truncated/empty/invalid-status
//     halt_stk_us degrades coverage, attach overflow survives on_connected, stale -32011 doesn't re-degrade, quote login_id)
//   R7-28 + R7-29 + R7-34 + R7-31 (fractional disposition_level=0.5, cross-layer reserve echo & error:false, scrubbed status,
//     DashboardCache cross-version stale overlay metadata)
#include "m3_env.hpp"
#include "m4b_support.hpp"

#include "api/dashboard_live.hpp"
#include "broker/native/native_protocol.hpp"
#include "broker/native/native_sse.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "broker/sidecar_supervisor.hpp"
#include "engine/order_updates.hpp"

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
using core::Money;
using core::OrderStatus;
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
    [[nodiscard]] SidecarTier tier() const noexcept override { return SidecarTier::Sim; }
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

TEST_SUITE("native.shioaji.r7.wave9.broker") {

TEST_CASE("W9-B1: R7-01 account pinning blocks drifted account across peer relogin AND subsequent auto-reconnect (US + TW)") {
    // 1. US broker: pin (9A95, H100) -> peer relogin drifts to H999 -> subsequent reconnect advertising H999 STILL refused!
    {
        BrokerHarness h;
        std::string cur_acct = "H100";
        std::atomic<int> opens{0};
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") {
                const int n = ++opens;
                return FeedJson{
                    {"session_id", "sid-pin-us"}, {"login_id", 10 + n}, {"lease_epoch", n}, {"simulation", true},
                    {"reused", false},
                    {"us_account", FeedJson{{"broker_id", "9A95"}, {"account_id", cur_acct}, {"signed", true}}},
                    {"us_halts", FeedJson::array()}, {"halt_coverage_ok", true}, {"halt_snapshot_gen", 1}, {"watermark_seq", 1},
                };
            }
            if (m == "session.ca_expiry") return FeedJson{{"expire_at", nullptr}};
            if (m == "order.sync") return FeedJson{{"trades", FeedJson::array()}};
            return FeedJson::object();
        };
        ShioajiUSBroker us(h.deps(), h.creds);
        REQUIRE(us.connect().connected);
        CHECK(us.is_healthy());

        cur_acct = "H999";
        h.tr->emit_event("evt.session", FeedJson{{"session_id", "sid-pin-us"}, {"kind", "relogin"},
                                                 {"login_id", 12}, {"lease_epoch", 2},
                                                 {"us_account", FeedJson{{"broker_id", "9A95"}, {"account_id", "H999"}, {"signed", true}}}});
        CHECK_FALSE(us.is_healthy());

        // Subsequent explicit reconnect advertising drifted H999 MUST NOT accept H999 as the new baseline!
        const auto r_drift = us.connect();
        CHECK_FALSE(r_drift.connected);
        CHECK_FALSE(us.is_healthy());

        // Missing us_account on peer relogin also degrades!
        cur_acct = "H100";
        REQUIRE(us.connect().connected);
        h.tr->emit_event("evt.session", FeedJson{{"session_id", "sid-pin-us"}, {"kind", "relogin"},
                                                 {"login_id", 20}, {"lease_epoch", 5}});
        CHECK_FALSE(us.is_healthy());
    }

    // 2. TW broker: pin (9A95, S100) -> drifted reconnect advertising S999 MUST be refused!
    {
        BrokerHarness h;
        std::string cur_acct = "S100";
        std::atomic<int> opens{0};
        h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
            if (m == "session.open") {
                const int n = ++opens;
                return FeedJson{
                    {"session_id", "sid-pin-tw"}, {"login_id", 10 + n}, {"lease_epoch", n}, {"simulation", true},
                    {"reused", false},
                    {"stock_account", FeedJson{{"broker_id", "9A95"}, {"account_id", cur_acct}, {"signed", true}}},
                };
            }
            if (m == "session.ca_expiry") return FeedJson{{"expire_at", nullptr}};
            if (m == "order.sync") return FeedJson{{"trades", FeedJson::array()}};
            return FeedJson::object();
        };
        ShioajiTWBroker tw(h.deps(), h.creds);
        REQUIRE(tw.connect().connected);
        CHECK(tw.is_healthy());

        cur_acct = "S999";
        h.tr->emit_event("evt.session", FeedJson{{"session_id", "sid-pin-tw"}, {"kind", "relogin"},
                                                 {"login_id", 12}, {"lease_epoch", 2},
                                                 {"stock_account", FeedJson{{"broker_id", "9A95"}, {"account_id", "S999"}, {"signed", true}}}});
        CHECK_FALSE(tw.is_healthy());
        CHECK_FALSE(tw.connect().connected);
        CHECK_FALSE(tw.is_healthy());
    }
}

TEST_CASE("W9-B2: R7-03 + AG-P0-1 dual-account shared SidecarSupervisor accepts first US kill after TW init") {
    core::ManualClock clock{ny("2026-12-15", 11, 0), 100'000};
    SupervisorOptions opt;
    opt.process = m3test::sim_config();
    opt.watchdog = false;
    SidecarSupervisor sup(opt, clock);
    const auto hello = sup.start();
    REQUIRE_MESSAGE(hello.has_value(), (hello ? std::string() : hello.error()));

    const auto open = sup.call("session.open", FeedJson{{"api_key", "k"}, {"secret_key", "s"}, {"simulation", true}}, 5'000);
    REQUIRE(open.has_value());
    const std::string sid = open->at("session_id").get<std::string>();

    // Both TW ("stock") and US ("us") initialize with (false, seq=0).
    sup.set_kill_gate("stock", false, 0);
    sup.set_kill_gate("us", false, 0);

    // US engages its VERY FIRST kill (true, src_seq=1) -> MUST NOT be dropped despite prior supervisor wire_seq=2!
    sup.set_kill_gate("us", true, 1);
    FeedJson us_ord{{"session_id", sid}, {"account", "us"}, {"region", "US"}, {"code", "AAPL"}, {"action", "Buy"},
                    {"price_type", "LMT"}, {"time_in_force", "DAY"}, {"price", "190"}, {"quantity", 1}};
    const auto blocked = sup.call("order.place", us_ord, 5'000);
    REQUIRE_FALSE(blocked.has_value());
    CHECK(blocked.error().code == -32026);  // KILL_SWITCH

    // Release US (false, src_seq=2) -> accepted; stale late (true, src_seq=1) -> ignored!
    sup.set_kill_gate("us", false, 2);
    sup.set_kill_gate("us", true, 1);
    const auto allowed = sup.call("order.place", us_ord, 5'000);
    CHECK(allowed.has_value());
    sup.stop();
}

TEST_CASE("W9-B3: R7-04 + AG-P1-2 + AG-P1-3 Native pending-cancel never promoted to Cancelled & US fractional cancel verify") {
    AccountSelector s_acct{"S", "9A95", "0123456", "", true};
    AccountSelector h_acct{"H", "9A95", "H123456", "", true};

    // R7-04 + AG-P1-2: ALL pending-cancel tokens with cancel_quantity == order_quantity MUST stay non-terminal!
    for (const char* tok : {"PendingCancel", "Cancelling", "CancelSubmitted", "PendingCancelation",
                            "WaitCancel", "CancelPending", "PendingCancellation", "Canceling",
                            "CancelRequested", "CancelSent"}) {
        FeedJson raw{
            {"contract", {{"code", "2330"}}},
            {"order", {{"id", "tw-p-1"}, {"action", "Buy"}, {"quantity", 10}, {"account", s_acct.to_json()}}},
            {"status", {{"status", tok}, {"deal_quantity", 0}, {"cancel_quantity", 10}, {"order_quantity", 10},
                        {"deals", FeedJson::array()}}},
        };
        CHECK(verify_tw_cancel_evidence(Ratio::from_units(10), Ratio{}, Ratio{}, raw, s_acct, "tw-p-1", true) ==
              CancelVerifyOutcome::Unconfirmed);
        FeedJson norm = normalize_trade_wire(raw);
        enforce_cancel_evidence_on_wire(norm, raw, false, s_acct, nullptr, true);
        CHECK(norm["status"].get<std::string>() != "Cancelled");
        CHECK(norm["status"].get<std::string>() != "Inactive");

        FeedJson raw_us = raw;
        raw_us["order"]["id"] = "us-p-1";
        raw_us["order"]["account"] = h_acct.to_json();
        CHECK(verify_us_cancel_evidence(Ratio::from_units(10), Ratio{}, Ratio{}, raw_us, h_acct, "us-p-1", true) ==
              CancelVerifyOutcome::Unconfirmed);
    }

    // AG-P1-3: US fractional deal_quantity=0.5 + cancel_quantity=2.5 == order_quantity=3.0 -> ConfirmedCancelled!
    FeedJson raw_us_frac{
        {"contract", {{"code", "NVDA"}}},
        {"order", {{"id", "us-f-1"}, {"action", "Buy"}, {"quantity", "3"}, {"account", h_acct.to_json()}}},
        {"status", {{"status", "Cancelled"}, {"deal_quantity", "0.5"}, {"cancel_quantity", "2.5"}, {"order_quantity", "3"},
                    {"deals", FeedJson::array({{{"seq", "1"}, {"quantity", "0.5"}, {"price", "100"}}})}}},
    };
    CHECK(verify_us_cancel_evidence(ratio("3"), Ratio{}, Ratio{}, raw_us_frac, h_acct, "us-f-1", true) ==
          CancelVerifyOutcome::ConfirmedCancelled);
}

TEST_CASE("W9-B4: R7-05/15/16/17/18 + AG-P3-3 deal_conflict quarantine, null-first seq, unpriced cancel, sort, overflow, sub-1e-8") {
    // R7-05 + AG-P3-3: 3-row null-first duplicate seq conflict ([null, 100, 101]) sets deal_conflict & quarantines BEFORE fill!
    {
        BrokerTradeStatus st;
        st.broker_order_id = "BID-CONF";
        st.symbol = "NVDA";
        st.action = Action::Buy;
        st.has_action = true;
        st.order_qty = Shares::of(10);
        FeedJson w = {{"deal_quantity", 10}};
        FeedJson status = {{"status", "Filled"}, {"deal_quantity", 10},
                           {"deals", FeedJson::array({
                               {{"seq", "S1"}, {"quantity", 10}, {"price", nullptr}},
                               {{"seq", "S1"}, {"quantity", 10}, {"price", "100.00"}},
                               {{"seq", "S1"}, {"quantity", 10}, {"price", "101.00"}},
                           })}};
        parse_trade_deals_and_status(w, status, px("100.00"), 1, true, "Filled", st);
        CHECK(st.deal_conflict);
        CHECK(st.status == TradeStatus::Unknown);
        CHECK_FALSE(st.avg_fill_price.has_value());
        CHECK(st.deals.empty());

        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
        storage::OrderRecord o;
        o.id = "ord-r705";
        o.broker_order_id = "BID-CONF";
        o.broker_type = BrokerType::ShioajiLive;
        o.symbol = "NVDA";
        o.action = Action::Buy;
        o.quantity = Shares::of(10);
        o.limit_price = px("100.00");
        o.status = OrderStatus::Submitted;
        o.submitted_et_date = e.ctx->session().et_date_str;
        o.created_at = e.ctx->now_iso();
        o.updated_at = e.ctx->now_iso();
        e.ledger->save_order(o);

        (void)engine::process_single_order_update(*e.ctx, st);
        const auto after = *e.ledger->get_order_by_id("ord-r705");
        CHECK(after.status == OrderStatus::NeedsReview);  // MUST NOT become Filled!
        CHECK(after.filled_quantity == Shares::of(0));
    }

    // R7-15: unpriced 3-share deal + 7 cancelled WITH valid order_price=100 MUST stay Unknown + unverified_cancel!
    {
        BrokerTradeStatus st;
        st.order_qty = Shares::of(10);
        FeedJson w = {{"deal_quantity", 3}};
        FeedJson status = {{"status", "Cancelled"}, {"deal_quantity", 3}, {"cancel_quantity", 7},
                           {"deals", FeedJson::array({{{"seq", "1"}, {"quantity", 3}, {"price", nullptr}}})}};
        parse_trade_deals_and_status(w, status, px("100.00"), 1, true, "Cancelled", st);
        CHECK(st.filled_qty == Shares::of(3));
        CHECK(st.status == TradeStatus::Unknown);
        CHECK(st.unverified_cancel);
    }

    // R7-16 / R22-P1-01: preserve all timed deals, ordering missing sequences before numeric sequences.
    {
        BrokerTradeStatus st;
        st.order_qty = Shares::of(3);
        FeedJson w = {{"deal_quantity", 3}};
        FeedJson status = {{"status", "Filled"}, {"deal_quantity", 3},
                           {"deals", FeedJson::array({
                               {{"seq", "3"}, {"quantity", 1}, {"price", "10.00"}, {"ts", 1765800001000LL}},
                               {{"quantity", 1}, {"price", "11.00"}, {"ts", 1765800001000LL}},
                               {{"seq", "1"}, {"quantity", 1}, {"price", "12.00"}, {"ts", 1765800001000LL}},
                           })}};
        CHECK_NOTHROW(parse_trade_deals_and_status(w, status, px("11.00"), 1, true, "Filled", st));
        REQUIRE(st.deals.size() == 3);
        CHECK(st.deals[0].seq.empty());
        CHECK(st.deals[0].price == px("11.00"));
        CHECK(st.deals[1].seq == "1");
        CHECK(st.deals[1].price == px("12.00"));
        CHECK(st.deals[2].seq == "3");
        CHECK(st.deals[2].price == px("10.00"));
        CHECK(st.filled_qty == Shares::of(3));
    }

    // R7-17: extreme 100,000,000 * 10,000,000 deal localizes overflow into deal_conflict/Unknown without throwing!
    {
        BrokerTradeStatus st;
        st.order_qty = Shares::of(100'000'000);
        FeedJson w = {{"deal_quantity", 100'000'000}};
        FeedJson status = {{"status", "Filled"}, {"deal_quantity", 100'000'000},
                           {"deals", FeedJson::array({{{"seq", "1"}, {"quantity", 100'000'000}, {"price", "10000000"}}})}};
        CHECK_NOTHROW(parse_trade_deals_and_status(w, status, px("100"), 1, true, "Filled", st));
        CHECK(st.deal_conflict);
        CHECK(st.status == TradeStatus::Unknown);
    }

    // R7-18: non-zero digit past 8dp ("0.000000009" and "1.000000001") rejected as deal_conflict/Unknown!
    for (const char* bad_q : {"0.000000009", "1.000000001"}) {
        BrokerTradeStatus st;
        st.order_qty = Shares::of(1);
        FeedJson w = {{"deal_quantity", bad_q}};
        FeedJson status = {{"status", "PartFilled"}, {"deal_quantity", bad_q}, {"deals", FeedJson::array()}};
        parse_trade_deals_and_status(w, status, px("100"), 1, true, "PartFilled", st);
        CHECK(st.deal_conflict);
        CHECK(st.status == TradeStatus::Unknown);
    }
}

TEST_CASE("W9-B5: R7-13/14/21/22/23 + AG-P3-1 halt watermark regression, malformed SSE, attach overflow, stale -32011, quote login_id") {
    // R7-14: malformed / invalid tradable_status (-1, 99) and empty {} halt_stk_us emit halt_malformed=true!
    NativeReportIdentity rep_id;
    for (const FeedJson& bad_payload : {FeedJson::object(),
                                        FeedJson{{"seq", 1}, {"code", "NVDA"}, {"tradable_status", -1}},
                                        FeedJson{{"seq", 2}, {"code", "NVDA"}, {"tradable_status", 99}}}) {
        const auto ev = normalize_sse_event("sid-1", "halt_stk_us", bad_payload, 1000, rep_id, 1000);
        REQUIRE(ev.has_value());
        CHECK(ev->is_halt);
        CHECK(ev->halt_malformed);
    }

    // R7-13 + R7-23 + R7-21 + R7-22:
    BrokerHarness h;
    std::atomic<int> opens{0};
    h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
        if (m == "session.open") {
            const int n = ++opens;
            if (n == 1) {
                // R7-23: emit 257 halt events BEFORE session.open returns -> triggers attach overflow!
                for (int i = 1; i <= 257; ++i) {
                    h.tr->emit_event("evt.halt", FeedJson{{"session_id", "sid-h"}, {"login_id", 10}, {"region", "US"},
                                                          {"seq", i}, {"scope", "symbol"}, {"code", "TSLA"},
                                                          {"is_halted", true}});
                }
            }
            return FeedJson{
                {"session_id", "sid-h"}, {"login_id", 10}, {"lease_epoch", 1}, {"simulation", true}, {"reused", false},
                {"us_account", FeedJson{{"broker_id", "9A95"}, {"account_id", "H100"}, {"signed", true}}},
                {"us_halts", FeedJson::array({FeedJson{{"scope", "symbol"}, {"code", "NVDA"}, {"is_halted", true}}})},
                {"halt_coverage_ok", true}, {"halt_snapshot_gen", 1}, {"watermark_seq", 10},
            };
        }
        if (m == "session.ca_expiry") return FeedJson{{"expire_at", nullptr}};
        if (m == "order.sync") return FeedJson{{"trades", FeedJson::array()}};
        if (m == "quote.subscribe") return FeedJson::object();
        return FeedJson::object();
    };
    ShioajiUSBroker us(h.deps(), h.creds);
    REQUIRE(us.connect().connected);

    // R7-23: attach overflow (257 > 256, max_seq=257 > snapshot watermark=10) MUST stay degraded after on_connected!
    CHECK_FALSE(us.is_halt_coverage_ok());
    CHECK(us.is_halted("NVDA"));

    // R7-13: snapshot with watermark_seq=0 (regression from 10) MUST NOT clear NVDA halt or restore coverage!
    h.tr->emit_event("evt.halt", FeedJson{{"session_id", "sid-h"}, {"login_id", 10}, {"region", "US"},
                                          {"scope", "snapshot"}, {"snapshot_gen", 2}, {"watermark_seq", 0},
                                          {"halts", FeedJson::array()}, {"halt_coverage_ok", true}});
    CHECK(us.is_halted("NVDA"));
    CHECK_FALSE(us.is_halt_coverage_ok());

    // Snapshot covering overflow_max_seq (watermark_seq=257) cleanly restores coverage!
    h.tr->emit_event("evt.halt", FeedJson{{"session_id", "sid-h"}, {"login_id", 10}, {"region", "US"},
                                          {"scope", "snapshot"}, {"snapshot_gen", 3}, {"watermark_seq", 257},
                                          {"halts", FeedJson::array({FeedJson{{"scope", "symbol"}, {"code", "NVDA"}, {"is_halted", true}}})},
                                          {"halt_coverage_ok", true}});
    CHECK(us.is_halt_coverage_ok());
    CHECK(us.is_halted("NVDA"));

    // R7-21: quote.subscribe carries login_id=10!
    (void)us.sync_subscriptions({"NVDA"}, {}, {});
    bool saw_sub_login = false;
    {
        const std::lock_guard<std::mutex> lk(h.tr->mu);
        for (const auto& [m, p] : h.tr->calls) {
            if (m == "quote.subscribe" && p.contains("login_id") && p["login_id"].get<std::int64_t>() == 10) saw_sub_login = true;
        }
    }
    CHECK(saw_sub_login);

    // R7-22: stale -32011 during place_order AFTER peer relogin bumped login_id MUST NOT degrade the healthy new login!
    h.tr->handler = [&](const std::string& m, const FeedJson&) -> RpcResult {
        if (m == "order.place") {
            h.tr->emit_event("evt.session", FeedJson{{"session_id", "sid-h"}, {"kind", "relogin"},
                                                     {"login_id", 11}, {"lease_epoch", 2},
                                                     {"us_account", FeedJson{{"broker_id", "9A95"}, {"account_id", "H100"}, {"signed", true}}}});
            RpcError err;
            err.code = -32011;
            err.message = "stale session";
            err.method = "order.place";
            return tl::unexpected(std::move(err));
        }
        return FeedJson::object();
    };
    BrokerOrderRequest req;
    req.symbol = core::Symbol("AAPL");
    req.action = Action::Buy;
    req.order_type = core::OrderType::Lmt;
    req.tif = TifType::Day;
    req.quantity = Shares::of(1);
    req.limit_price = core::OrderPx::snap(px("100"), px("0.01"), core::Round::HalfUp).value();
    (void)us.place_order(req);
    CHECK(us.is_healthy());
}

TEST_CASE("W9-B6: R7-28/29/34/31 fractional disposition, cross-layer reserve echo, error:false, whitespace scrub, stale overlay") {
    // R7-28: fractional disposition_level=0.5 rejected as status_unknown=true!
    CHECK(disposition_from(FeedJson{{"disposition_level", 0.5}}).status_unknown);
    CHECK(disposition_from(FeedJson{{"disposition_level", "0.5"}}).status_unknown);
    CHECK(disposition_from(FeedJson{{"disposition_max_lots_single_order", "2.5"}}).status_unknown);

    // R7-29: cross-layer spliced echo (inner has code=2330, outer has code=2317 & share=1000) -> OutcomeUnknown!
    const auto spliced = parse_reserve_response_checked(
        FeedJson{{"code", "2317"}, {"share", 1000}, {"response", {{"status", true}, {"code", "2330"}, {"info", "ok"}}}},
        "2330", Shares::of(1000));
    CHECK(spliced.kind == ReserveOutcomeKind::OutcomeUnknown);

    // R7-29: non-string error:false -> OutcomeUnknown (NEVER confirmed Rejected)!
    const auto err_bool = parse_reserve_response_checked(FeedJson{{"error", false}}, "2330", Shares::of(1000));
    CHECK(err_bool.kind == ReserveOutcomeKind::OutcomeUnknown);

    // R7-34 + R12-18: whitespace-spaced "status = false" scrubbed on Rejected; non-string/non-object info:true -> OutcomeUnknown!
    const auto spaced = parse_reserve_response_checked(
        FeedJson{{"status", false}, {"info", ""}, {"msg", "status = false ; raw_token"}}, "2330", Shares::of(1000));
    CHECK(spaced.kind == ReserveOutcomeKind::Rejected);
    CHECK(spaced.message.find("status") == std::string::npos);
    CHECK(spaced.message.find("raw_token") == std::string::npos);
    const auto bad_info = parse_reserve_response_checked(
        FeedJson{{"status", false}, {"info", true}, {"msg", "status = false ; raw_token"}}, "2330", Shares::of(1000));
    CHECK(bad_info.kind == ReserveOutcomeKind::OutcomeUnknown);
    CHECK(bad_info.message.find("raw_token") == std::string::npos);

    // R7-31: DashboardCache::get_overlay_meta marks cross-version fallback with cross_version=true & stale_fallback=true!
    api::DashboardCache cache;
    cache.put_overlay(BrokerType::ShioajiLive, 1, 1'000, api::Json{{"summary", {{"valuation_stale", false}}}});
    const auto same = cache.get_overlay_meta(BrokerType::ShioajiLive, 1, 1'500, true);
    REQUIRE(same.has_value());
    CHECK_FALSE(same->cross_version);
    CHECK_FALSE(same->stale_fallback);
    const auto cross = cache.get_overlay_meta(BrokerType::ShioajiLive, 2, 1'500, true);
    REQUIRE(cross.has_value());
    CHECK(cross->cross_version);
    CHECK(cross->stale_fallback);
}

}  // TEST_SUITE
