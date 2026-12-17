// Wave R8 Broker, Session, Halt, Kill-Switch & Cache regression suite covering Round 6 findings:
//   C01 (PendingCancel/Cancelling non-terminal + unknown cancel tokens -> Unknown)
//   C02 (unpriced deals still accumulate quantity; 3 dealt null-price + 7 cancelled -> Unknown/unverified_cancel)
//   M13 / M15 / H17 (sub-1e-8 truncation rejection, duplicate seq conflict quarantine, chronological deal sorting)
//   H05 (identity conflict blocks blind initial cancel AND retry_stuck_cancels)
//   H01 / H02 / H03 / M01 (run_read_uncancellable kill sweep, epoch-fenced unlock, monotonic kill notify_seq)
//   H06 / M16 / L01 / AG-P3-01 (Python reserve echo check + scrubbed messages + malformed disposition fail-closed)
//   H07 / H08 / H09 / H10 / H11 / H12 / M02 / M06 (login_id fencing, peer relogin drift, US halt preservation,
//     snapshot watermark_seq regression guard, malformed halt coverage fail-closed, tradable_status==1 snapshot gate)
//   H13 / M07 / M08 / AG-P2-01 (DashboardCache concurrent single-flight + epoch invalidation + shared_ptr safety)
#include "m3_env.hpp"
#include "m4b_support.hpp"

#include "api/app_context.hpp"
#include "api/dashboard_live.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "market/status_map.hpp"

#include <asio/io_context.hpp>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace gt;
using namespace gt::broker;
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

storage::OrderRecord mk_ord(m4a::Env& e, const std::string& id, const std::string& bid, const std::string& sym,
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

class ScriptedTransport : public IShioajiTransport {
public:
    ShioajiTransportKind transport_kind{ShioajiTransportKind::Python};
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

TEST_SUITE("native.shioaji.r6.wave8.broker") {

TEST_CASE("W8-1: C01 PendingCancel non-terminal + C02/M15/H17 unpriced deals, sub-1e-8 & seq conflict & chronological sort") {
    // C01: in-flight cancel states stay non-terminal (working Submitted/PartiallyFilled), NEVER terminal Cancelled!
    for (const char* s : {"PendingCancel", "Cancelling", "CancelSubmitted", "PendingCancelation", "WaitCancel", "CancelPending"}) {
        CHECK(market::map_shioaji_status(s, Shares::of(0), Shares::of(10)) == OrderStatus::Submitted);
        CHECK_FALSE(core::is_terminal(market::map_shioaji_status(s, Shares::of(0), Shares::of(10))));
    }
    CHECK(market::map_shioaji_status("Cancelled", Shares::of(0), Shares::of(10)) == OrderStatus::Cancelled);
    CHECK(market::map_shioaji_status("CancelUnknown", Shares::of(0), Shares::of(10)) == OrderStatus::Unknown);

    // C02: 3 dealt shares with NULL price + 7 cancelled (Cancelled status, deal_quantity=0) -> MUST keep 3 shares & quarantine!
    {
        BrokerTradeStatus st;
        st.order_qty = Shares::of(10);
        FeedJson w = {{"deal_quantity", 0}};
        FeedJson status = {{"status", "Cancelled"}, {"deal_quantity", 0}, {"cancel_quantity", 7},
                           {"deals", FeedJson::array({{{"seq", "1"}, {"quantity", 3}, {"price", nullptr}}})}};
        parse_trade_deals_and_status(w, status, std::nullopt, 1, true, "Cancelled", st);
        CHECK(st.filled_qty == Shares::of(3));
        CHECK(st.status == TradeStatus::Unknown);
        CHECK(st.unverified_cancel);
    }

    // M15a: sub-1e-8 positive quantity ("0.000000001") MUST NOT silently parse as 0 -> rejected as corrupt/Unknown!
    {
        BrokerTradeStatus st;
        st.order_qty = Shares::of(1);
        FeedJson w = {{"deal_quantity", "0.000000001"}};
        FeedJson status = {{"status", "PartFilled"}, {"deal_quantity", "0.000000001"}, {"deals", FeedJson::array()}};
        parse_trade_deals_and_status(w, status, px("100"), 1, true, "PartFilled", st);
        CHECK(st.status == TradeStatus::Unknown);
        CHECK(st.deal_data_anomaly);
        CHECK_FALSE(st.unverified_cancel);
    }

    // M15b: duplicate deal seq with conflicting price (100 vs 101) -> quarantined as corrupt/Unknown!
    {
        BrokerTradeStatus st;
        st.order_qty = Shares::of(2);
        FeedJson w = {{"deal_quantity", 1}};
        FeedJson status = {{"status", "PartFilled"}, {"deal_quantity", 1},
                           {"deals", FeedJson::array({{{"seq", "D1"}, {"quantity", 1}, {"price", "100"}},
                                                      {{"seq", "D1"}, {"quantity", 1}, {"price", "101"}}})}};
        parse_trade_deals_and_status(w, status, px("100"), 1, true, "PartFilled", st);
        CHECK(st.status == TradeStatus::Unknown);
        CHECK(st.price_conflict);
        CHECK(st.deal_data_anomaly);
        CHECK_FALSE(st.unverified_cancel);
    }

    // H17: reverse-ordered deals (newest-first) sorted chronologically by ts; mixed ts/missing across prices cleared!
    {
        BrokerTradeStatus st;
        st.order_qty = Shares::of(200);
        FeedJson w = {{"deal_quantity", 200}};
        FeedJson status = {{"status", "Filled"}, {"deal_quantity", 200},
                           {"deals", FeedJson::array({
                               {{"seq", "2"}, {"quantity", 100}, {"price", "8.00"}, {"ts", 1765800002000LL}},
                               {{"seq", "1"}, {"quantity", 100}, {"price", "9.00"}, {"ts", 1765800001000LL}},
                           })}};
        parse_trade_deals_and_status(w, status, px("9"), 1, true, "Filled", st);
        REQUIRE(st.deals.size() == 2);
        CHECK(st.deals[0].price == px("9"));
        CHECK(st.deals[1].price == px("8"));

        BrokerTradeStatus st_mixed;
        st_mixed.order_qty = Shares::of(200);
        FeedJson status_mixed = {{"status", "Filled"}, {"deal_quantity", 200},
                                 {"deals", FeedJson::array({
                                     {{"seq", "2"}, {"quantity", 100}, {"price", "8.00"}, {"ts", 1765800002000LL}},
                                     {{"seq", "1"}, {"quantity", 100}, {"price", "9.00"}},
                                 })}};
        parse_trade_deals_and_status(w, status_mixed, px("9"), 1, true, "Filled", st_mixed);
        CHECK(st_mixed.deals.empty());
    }
}

TEST_CASE("W8-2: H05 identity conflict blocks blind initial request_cancel_order AND retry_stuck_cancels") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
    const auto ord = mk_ord(e, "ord-h05", "BRK-H05", "NVDA", Action::Buy, 10, "100.00", OrderStatus::Submitted);

    // Feed mismatched symbol/side report -> quarantined to NeedsReview + identity_conflict KV.
    BrokerTradeStatus bad;
    bad.broker_order_id = "BRK-H05";
    bad.symbol = "AAPL";
    bad.action = Action::Sell;
    bad.has_action = true;
    bad.order_qty = Shares::of(10);
    bad.status = TradeStatus::Submitted;
    (void)engine::process_single_order_update(*e.ctx, bad);
    REQUIRE(e.ledger->get_order_by_id(ord.id)->status == OrderStatus::NeedsReview);
    CHECK(e.ledger->get_kv("identity_conflict:" + ord.id).has_value());

    // Initial cancel request MUST refuse blind broker cancel (zero cancel RPCs sent!).
    const std::int64_t cancels_before = e.mock->cancel_calls;
    const auto cr = engine::request_cancel_order(*e.ctx, ord.id, "manual cancel");
    CHECK_FALSE(cr.confirmed);
    CHECK(e.mock->cancel_calls == cancels_before);

    // retry_stuck_cancels MUST also skip sending blind cancel when identity_conflict is latched!
    auto row = *e.ledger->get_order_by_id(ord.id);
    row.user_cancel_requested = true;
    e.ledger->save_order(row);
    std::map<std::string, BrokerTradeStatus> broker_map;
    broker_map["BRK-H05"] = bad;
    (void)engine::retry_stuck_cancels(*e.ctx, broker_map);
    CHECK(e.mock->cancel_calls == cancels_before);
}

TEST_CASE("W8-3: H01/H02/M01 KillSwitch epoch-checked unlock, monotonic notify_seq & uncancellable strand dispatch") {
    m4a::Env e(BrokerType::Paper, ny("2026-12-15", 11, 0), false);

    // M01: KillSwitch change listener gets monotonically increasing seq; release cannot downgrade newer engage!
    std::vector<std::pair<bool, std::uint64_t>> log_ev;
    e.ctx->kill().set_change_listener([&](bool active, std::uint64_t seq) { log_ev.emplace_back(active, seq); });
    const std::uint64_t ep1 = e.ctx->kill().engage();
    REQUIRE(ep1 >= 1);
    REQUIRE(!log_ev.empty());
    CHECK(log_ev.back().first == true);
    const std::uint64_t seq1 = log_ev.back().second;

    // H02: release(expected_epoch) fails when a newer kill bumped epoch since snapshot was taken!
    const std::uint64_t ep2 = e.ctx->kill().engage();
    CHECK(ep2 > ep1);
    CHECK(log_ev.back().second > seq1);
    CHECK_THROWS_AS(e.ctx->kill().release(ep1), engine::EngineError);
    CHECK(e.ctx->kill().latched());
    // Matching current epoch unlocks cleanly.
    CHECK_NOTHROW(e.ctx->kill().release(ep2));
    CHECK_FALSE(e.ctx->kill().latched());
    CHECK(log_ev.back().first == false);
    CHECK(log_ev.back().second > seq1);

    // H01: uncancellable strand dispatch executes EVEN if strand was congested longer than timeout!
    asio::io_context ioc;
    auto guard = asio::make_work_guard(ioc);
    std::thread worker([&] { ioc.run(); });
    {
        m4a::Env e2(BrokerType::Paper, ny("2026-12-15", 11, 0), false);
        engine::EngineDeps deps;
        deps.account = BrokerType::Paper;
        deps.ledger = e2.ledger.get();
        deps.broker = e2.broker;
        deps.clock = &e2.clock;
        deps.calendar = &e2.cal;
        deps.settings = [p = &e2.settings]() { return *p; };
        engine::AccountActor actor(ioc.get_executor(), std::move(deps));
        (void)actor.start();

        std::atomic<bool> block_release{false};
        std::atomic<bool> blocker_entered{false};
        actor.post_async([&](engine::EngineContext&, engine::OrderGateway&) {
            blocker_entered.store(true);
            while (!block_release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        });
        while (!blocker_entered.load()) std::this_thread::sleep_for(std::chrono::milliseconds(2));

        std::atomic<bool> ran_after_timeout{false};
        auto done = std::make_shared<std::promise<int>>();
        auto fut = done->get_future();
        actor.post_async([done, &ran_after_timeout](engine::EngineContext&, engine::OrderGateway&) {
            ran_after_timeout.store(true);
            done->set_value(42);
        });
        CHECK(fut.wait_for(std::chrono::milliseconds(25)) == std::future_status::timeout);
        block_release.store(true);
        REQUIRE(fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        CHECK(fut.get() == 42);
        CHECK(ran_after_timeout.load());
        actor.quiesce();
    }
    guard.reset();
    ioc.stop();
    worker.join();
}

TEST_CASE("W8-4: H06/M16/L01/AG-P3-01 reserve echo check, scrubbed broker messages & malformed disposition fail-closed") {
    // H06: Python reserve_stock response with status=true but short qty, wrong symbol, OR missing echo -> OutcomeUnknown!
    const auto short_qty = parse_reserve_response_checked(
        FeedJson{{"status", true}, {"info", {{"code", "2330"}, {"share", 100}}}, {"msg", "ok"}}, "2330", Shares::of(1000));
    CHECK(short_qty.kind == ReserveOutcomeKind::OutcomeUnknown);

    const auto wrong_sym = parse_reserve_response_checked(
        FeedJson{{"status", true}, {"info", {{"code", "2317"}, {"share", 1000}}}, {"msg", "ok"}}, "2330", Shares::of(1000));
    CHECK(wrong_sym.kind == ReserveOutcomeKind::OutcomeUnknown);

    const auto missing_echo = parse_reserve_response_checked(
        FeedJson{{"response", {{"status", true}, {"info", "ok"}}}}, "2330", Shares::of(1000));
    CHECK(missing_echo.kind == ReserveOutcomeKind::OutcomeUnknown);

    const auto exact_ok = parse_reserve_response_checked(
        FeedJson{{"response", {{"status", true}, {"contract", {{"code", "2330"}}}, {"share", 1000}, {"info", "ok"}}}},
        "2330", Shares::of(1000));
    CHECK(exact_ok.kind == ReserveOutcomeKind::Accepted);

    // L01 / AG-P3-01: failed response scrubs internal tokens ("status=False", raw JSON) from user message!
    const auto bad_fail = parse_reserve_response_checked(
        FeedJson{{"status", false}, {"info", {{"err", "internal_raw_code"}}}, {"msg", "status=False raw_trace"}}, "2330", Shares::of(1000));
    CHECK(bad_fail.kind == ReserveOutcomeKind::Rejected);
    CHECK(bad_fail.message.find("status=False") == std::string::npos);
    CHECK(bad_fail.message.find("internal_raw_code") == std::string::npos);

    // M16: malformed disposition fields (boolean, negative, non-numeric string) set status_unknown=true!
    CHECK(disposition_from(FeedJson{{"disposition_level", -1}}).status_unknown);
    CHECK(disposition_from(FeedJson{{"disposition_level", true}}).status_unknown);
    CHECK(disposition_from(FeedJson{{"disposition_level", "bad"}}).status_unknown);
    CHECK(disposition_from(FeedJson{{"disposition_prepay_ratio", "-0.5"}}).status_unknown);
    CHECK(disposition_from(FeedJson{{"disposition_max_lots_single_order", "abc"}}).status_unknown);
    const auto clean_di = disposition_from(FeedJson{{"disposition_level", 1}, {"disposition_max_lots_single_order", 5},
                                                    {"disposition_max_lots_total_orders", 20}, {"disposition_prepay_ratio", "1.0"}});
    CHECK_FALSE(clean_di.status_unknown);
    CHECK(clean_di.level == 1);
    CHECK(clean_di.max_lots_single_order == 5);
}

TEST_CASE("W8-5: H07/H08/H10/H11/H12/M02/M06 login_id fencing, peer drift, US halt preservation & tradable_status==1 gate") {
    BrokerHarness h;
    h.tr->transport_kind = ShioajiTransportKind::Http;
    std::int64_t snap_tradable_status = 0;  // 0 = omitted, 1 = explicit tradable, 2 = halted
    std::string snap_code = "NVDA";
    std::atomic<int> open_n{0};

    h.tr->handler = [&](const std::string& method, const FeedJson&) -> RpcResult {
        if (method == "session.open") {
            const int n = ++open_n;
            // Emit live halt BEFORE session.open finishes returning -> tests H10 pending_attach_halts preservation!
            if (n == 1) {
                h.tr->emit_event("evt.halt", FeedJson{{"session_id", "sid-w8"}, {"login_id", 10}, {"region", "US"},
                                                      {"seq", 5}, {"scope", "symbol"}, {"code", "TSLA"},
                                                      {"is_halted", true}});
            }
            return FeedJson{
                {"session_id", "sid-w8"}, {"login_id", 10}, {"lease_epoch", 1}, {"simulation", true},
                {"reused", false},
                {"us_account", FeedJson{{"broker_id", "9A95"}, {"account_id", "H100"}, {"signed", true}}},
                {"us_halts", FeedJson::array()}, {"halt_coverage_ok", true},
                {"halt_snapshot_gen", 1}, {"watermark_seq", 3},
            };
        }
        if (method == "session.ca_expiry") return FeedJson{{"expire_at", nullptr}};
        if (method == "order.sync") return FeedJson{{"trades", FeedJson::array()}};
        if (method == "quote.snapshots") {
            FeedJson row = {{"code", snap_code}, {"close", "150.0"}, {"open", "149.0"},
                            {"ts", h.clock.now_utc_ms()}, {"session", "Regular"}};
            if (snap_tradable_status > 0) row["tradable_status"] = snap_tradable_status;
            FeedJson arr = FeedJson::array();
            arr.push_back(std::move(row));
            return FeedJson{{"snapshots", std::move(arr)}};
        }
        return FeedJson::object();
    };

    ShioajiUSBroker us(h.deps(), h.creds);
    REQUIRE(us.connect().connected);

    // H10: live halt seq=5 (> snapshot watermark_seq=3) that arrived before on_connected MUST survive!
    CHECK(us.is_halted("TSLA"));
    CHECK(us.is_halt_coverage_ok());

    // H07: subsequent RPCs include login_id=10 in params!
    (void)us.list_all_trades();
    bool saw_login_id = false;
    {
        const std::lock_guard<std::mutex> lk(h.tr->mu);
        for (const auto& [m, p] : h.tr->calls) {
            if (m == "order.sync" && p.contains("login_id") && p["login_id"].get<std::int64_t>() == 10) saw_login_id = true;
        }
    }
    CHECK(saw_login_id);

    // H11: stale snapshot watermark_seq regression (watermark=2 < watermark_seq=3) MUST NOT erase TSLA halt!
    h.tr->emit_event("evt.halt", FeedJson{{"session_id", "sid-w8"}, {"login_id", 10}, {"region", "US"},
                                          {"scope", "snapshot"}, {"snapshot_gen", 2}, {"watermark_seq", 2},
                                          {"halts", FeedJson::array()}, {"halt_coverage_ok", true}});
    CHECK(us.is_halted("TSLA"));

    // H12: malformed halt frame (missing is_halted) MUST degrade halt_coverage_ok to false!
    h.tr->emit_event("evt.halt", FeedJson{{"session_id", "sid-w8"}, {"login_id", 10}, {"region", "US"},
                                          {"seq", 6}, {"scope", "symbol"}, {"code", "AAPL"}});
    CHECK_FALSE(us.is_halt_coverage_ok());

    // M06: verify_live_snapshot_quote requires matching code AND explicit tradable_status == 1!
    snap_tradable_status = 0;  // omitted
    auto q_missing = us.verify_live_snapshot_quote("NVDA");
    REQUIRE(q_missing.has_value());
    CHECK_FALSE(q_missing->halt_status_verified);

    snap_code = "WRONG";
    snap_tradable_status = 1;
    CHECK_FALSE(us.verify_live_snapshot_quote("NVDA").has_value());

    snap_code = "NVDA";
    snap_tradable_status = 1;
    auto q_ok = us.verify_live_snapshot_quote("NVDA");
    REQUIRE(q_ok.has_value());
    CHECK(q_ok->halt_status_verified);

    // H08: peer relogin event advertising a DRIFTED account_id ("H999" != "H100") MUST degrade broker!
    h.tr->emit_event("evt.session", FeedJson{{"session_id", "sid-w8"}, {"kind", "relogin"},
                                             {"login_id", 11}, {"lease_epoch", 2},
                                             {"us_account", FeedJson{{"broker_id", "9A95"}, {"account_id", "H999"}, {"signed", true}}}});
    CHECK_FALSE(us.is_healthy());
}

TEST_CASE("W8-6: H13/AG-P2-01 DashboardCache single-flight coalesces 15 concurrent callers and epoch bumps refresh") {
    api::DashboardCache cache;
    std::atomic<int> render_calls{0};
    std::atomic<bool> gate{false};

    std::vector<std::thread> threads;
    std::vector<int> results(15, 0);
    for (int i = 0; i < 15; ++i) {
        threads.emplace_back([&, i] {
            auto [flight, is_leader] = cache.join_or_start_render(BrokerType::ShioajiLive, 1);
            if (is_leader) {
                const int n = ++render_calls;
                while (!gate.load()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
                api::DashboardCache::RenderResult res;
                res.ok = true;
                res.body = std::make_shared<const api::Json>(api::Json{{"seq", n}});
                cache.put(BrokerType::ShioajiLive, 1, 1000, *res.body, flight->epoch);
                cache.finish_render(BrokerType::ShioajiLive, flight, std::move(res));
            }
            const auto rr = flight->fut.get();
            REQUIRE(rr.ok);
            REQUIRE(rr.body != nullptr);
            results[static_cast<std::size_t>(i)] = (*rr.body)["seq"].get<int>();
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    gate.store(true);
    for (auto& t : threads) t.join();

    // All 15 concurrent callers coalesced into EXACTLY 1 render!
    CHECK(render_calls.load() == 1);
    for (int v : results) CHECK(v == 1);
    REQUIRE(cache.get(BrokerType::ShioajiLive, 1, 1005).has_value());

    // Invalidation bumps epoch so stale epoch puts are rejected and next render gets fresh leader!
    const auto [old_flight, old_leader] = cache.join_or_start_render(BrokerType::ShioajiLive, 2);
    CHECK(old_leader);
    cache.invalidate(BrokerType::ShioajiLive);
    cache.put(BrokerType::ShioajiLive, 2, 1010, api::Json{{"seq", 99}}, old_flight->epoch);
    CHECK_FALSE(cache.get(BrokerType::ShioajiLive, 2, 1010).has_value());
    cache.finish_render(BrokerType::ShioajiLive, old_flight, api::DashboardCache::RenderResult{});
}

}  // TEST_SUITE
