// Wave R27, Track 3A — Broker, Sidecar, Cancel & Quote Safety regression tests.
#include <doctest/doctest.h>

#include "native_broker_fixture.hpp"
#include "broker/shioaji_identity.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/order_sync.hpp"
#include "engine/working_evidence.hpp"

namespace wave27 {
using namespace gt;
using broker::FeedJson;
using broker::TradeStatus;
using core::BrokerType;
using core::OrderStatus;
using core::Shares;
using m4a::px;

FeedJson raw_order(bool tw, const char* state, int dealt, const char* avg = "100") {
    const bool closed = std::string_view(state) == "Cancelled";
    auto row = native_broker_fixture::trade(tw, "R27", state, dealt, closed ? 10 - dealt : 0);
    row["order"]["quantity"] = row["status"]["order_quantity"] = 10;
    if (tw) row["order"]["order_lot"] = "IntradayOdd";
    if (dealt > 0) {
        row["status"]["avg_price"] = avg;
        row["status"]["deals"] = FeedJson::array({
            {{"seq", "one"}, {"quantity", dealt}, {"price", "100"}, {"ts", "2026-12-15T15:00:00.123Z"}}});
    }
    return row;
}

FeedJson order(bool tw, const char* state, int dealt, const char* avg = "100") {
    return broker::native::normalize_trade_wire(raw_order(tw, state, dealt, avg), {}, !tw);
}

// The broker unregisters its handler before destruction. All RPC state is owned by
// the transport so even disconnect, delayed RPCs and failed assertions are safe.
struct Script final : broker::IShioajiTransport {
    broker::SidecarRpc::EventHandler push;
    FeedJson login = native_broker_fixture::opened();
    FeedJson trades = FeedJson::array();
    FeedJson snapshot;
    FeedJson during_rpc;
    FeedJson request;
    int cancel_calls{0};
    bool refuse_first{false};

    tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
    void stop() override {}
    bool ready() const override { return true; }
    int generation() const override { return 1; }
    broker::SidecarTier tier() const noexcept override { return broker::SidecarTier::Sim; }
    broker::ShioajiTransportKind kind() const noexcept override { return broker::ShioajiTransportKind::Python; }
    std::string last_error() const override { return {}; }
    void add_event_handler(const std::string&, broker::SidecarRpc::EventHandler h) override { push = std::move(h); }
    void add_restart_handler(const std::string&, std::function<void(int)>) override {}
    void remove_handlers(const std::string&) override { push = {}; }
    broker::RpcResult call(const std::string& method, FeedJson p, int) override {
        if (method == "session.open") return login;
        if (method == "order.cancel") {
            request = p;
            ++cancel_calls;
            if (refuse_first && cancel_calls == 1) {
                return tl::unexpected(broker::RpcError{-32005, "insufficient SDK budget",
                    {{"outcome_unknown", false}, {"cancel_dispatched", false}}, false, false, method});
            }
            auto reply = order(false, "Cancelled", 3);
            trades = FeedJson::array({reply});
            reply["cancel_verified"] = reply["cancel_dispatched"] = true;
            return reply;
        }
        if (method == "contract.get") return FeedJson{{"contract", {
            {"code", "2330"}, {"exchange", "TSE"}, {"reference", "100"}, {"update_date", "2026-12-15"},
            {"limit_down", "90"}, {"limit_up", "110"}}}};
        if (method == "quote.snapshots") {
            if (during_rpc.is_object()) {
                auto tick = std::move(during_rpc);
                push("evt.tick", tick);
            }
            return FeedJson{{"snapshots", FeedJson::array({snapshot})}};
        }
        return FeedJson{{"trades", trades}};
    }
};

struct Rig {
    native_broker_fixture::Fixture f;
    std::shared_ptr<Script> io = std::make_shared<Script>();
    bool tw;
    std::string sym;
    std::shared_ptr<broker::ShioajiBrokerBase> api;

    explicit Rig(bool taiwan = false, bool no_branch = false) : tw(taiwan), sym(tw ? "2330" : "AAPL") {
        if (tw) f.clock.set_utc_ms(m4a::tpe("2026-12-15", 10));
        if (no_branch) io->login[tw ? "stock_account" : "us_account"].erase("broker_id");
        auto deps = f.deps();
        deps.sidecar = io;
        if (tw) api = std::make_shared<broker::ShioajiTWBroker>(deps, f.simulated);
        else api = std::make_shared<broker::ShioajiUSBroker>(deps, f.simulated);
        REQUIRE(api->connect().connected);
        snap("100", now());
    }
    std::int64_t now() const { return f.clock.now_utc_ms(); }
    void snap(const char* price, std::int64_t ts) {
        io->snapshot = {{"code", sym}, {"session", "Regular"}, {"open", "100"}, {"close", price},
                        {"ts", tw ? ts * 1'000'000 : ts}, {"reference", "100"}, {"tradable_status", 1}};
    }
    FeedJson tick(const char* price, std::int64_t ts) const {
        return {{"code", sym}, {"region", tw ? "TW" : "US"}, {"simtrade", false}, {"intraday_odd", false},
                {"tick", {{"open", "100"}, {"close", price}, {"reference", "100"}, {"volume", 10},
                          {"session", "Regular"}, {"datetime", core::format_iso_utc(ts)}}}};
    }
    void book(const char* bid, const char* ask) {
        io->push("evt.bidask", {{"code", sym}, {"region", tw ? "TW" : "US"}, {"simtrade", false},
            {"bidask", {{"bid_price", FeedJson::array({bid})}, {"ask_price", FeedJson::array({ask})},
                        {"session", "Regular"}, {"datetime", core::format_iso_utc(now())}}}});
    }
    broker::BrokerTradeStatus poll() {
        return api->sync_open_orders({"R27"}, true).at("R27");
    }
};

struct CancelRig {
    Rig rig;
    m4a::Env env{BrokerType::ShioajiSim, rig.now(), false};
    explicit CancelRig(OrderStatus status = OrderStatus::Submitted) {
        env.broker = rig.api;
        env.mock = nullptr;
        env.rebuild();
        env.set_cash(m4a::money("50000"));
        auto o = m4a::draft("AAPL", core::Action::Buy, 10, "110");
        o.broker_type = env.ctx->account();
        o.id = "local";
        o.broker_order_id = "R27";
        o.status = status;
        o.submitted_et_date = o.effective_et_date = "2026-12-15";
        o.created_at = env.ctx->now_iso();
        o.updated_at = o.created_at;
        env.ledger->save_order(o);
        rig.io->trades = FeedJson::array({order(false, "PartFilled", 3, "101")});
    }
    storage::OrderRecord current() const { return env.ledger->get_order_by_id("local").value(); }
    void check_receipt() const {
        CHECK(current().status == OrderStatus::Cancelled);
        CHECK_FALSE(current().next_cancel_retry_at);
        CHECK_FALSE(current().last_cancel_error);
        CHECK_FALSE(env.ledger->get_kv("unverified_cancel:local"));
        CHECK(env.ledger->get_kv("price_conflict:local") == "corroboration");
        CHECK(current().tentative_fill_price);
        CHECK(engine::cancel_fill_floor(*env.ctx, current()) == m4a::ratio("3"));
        CHECK(env.saw("order_cancelled"));
    }
};

TEST_SUITE("wave27.broker_cancel_quote") {
TEST_CASE("R24-P0-01 a pre-dispatch timeout retries the same seven shares while the kill remains latched") {
    CancelRig h;
    h.rig.io->refuse_first = true;
    const auto result = engine::engage_kill_switch(*h.env.ctx, "R27");
    CHECK(result.at("sweep").at("failed") == 1);
    REQUIRE(h.rig.io->cancel_calls == 1);
    REQUIRE(h.current().status == OrderStatus::NeedsReview);
    const auto st = h.rig.poll();
    REQUIRE(st.price_conflict);
    CHECK(st.unproven_working);
    CHECK(st.status == TradeStatus::Unknown);
    CHECK_FALSE(engine::is_affirmatively_working_trade(st));
    REQUIRE(engine::is_affirmatively_working_trade(st, true));
    (void)engine::retry_stuck_cancels(*h.env.ctx, {{"R27", st}});
    CHECK(h.rig.io->cancel_calls == 1);
    h.env.clock.advance_ms(40'000);
    h.rig.f.clock.advance_ms(40'000);
    (void)engine::retry_stuck_cancels_multi(*h.env.ctx, {{"R27", {st, st}}});
    CHECK(h.rig.io->cancel_calls == 1);
    (void)engine::retry_stuck_cancels(*h.env.ctx, {{"R27", st}});
    REQUIRE(h.rig.io->cancel_calls == 2);
    CHECK(h.rig.io->request.at("waive_preflight_price") == true);
    CHECK(h.rig.io->request.at("order_date") == "2026-12-15");
    CHECK(h.rig.io->request.at("quantity") == 10);
    h.check_receipt();
    h.env.clock.advance_ms(40'000);
    (void)engine::retry_stuck_cancels(*h.env.ctx, {{"R27", st}});
    CHECK(h.rig.io->cancel_calls == 2);
}

TEST_CASE("R24-P0-01 the price waiver requires a dated owned open remainder without other evidence errors") {
    CancelRig h;
    const auto st = h.rig.poll();
    REQUIRE(engine::is_affirmatively_working_trade(st, true));
    for (const std::string bad : {"identity", "deal", "anomaly", "cancel", "unverified", "full", "closed",
                                  "date", "no_day", "fractional", "action", "id", "symbol", "pending", "exact", "terminal"}) {
        CAPTURE(bad);
        auto u = st;
        if (bad == "identity") u.identity_conflict = true;
        if (bad == "deal") u.deal_conflict = true;
        if (bad == "anomaly") u.deal_data_anomaly = true;
        if (bad == "cancel") u.cancel_evidence_conflict = true;
        if (bad == "unverified") u.unverified_cancel = true;
        if (bad == "full") u.filled_qty = u.order_qty;
        if (bad == "closed") u.no_open_remainder = true;
        if (bad == "date") u.trade_date_ymd = "2026-02-31";
        if (bad == "no_day") u.trade_date_ymd.clear();
        if (bad == "fractional") u.has_fractional_fill = true;
        if (bad == "action") u.has_action = false;
        if (bad == "id") u.broker_order_id.clear();
        if (bad == "symbol") u.symbol.clear();
        if (bad == "pending") u.status_detail = broker::kPendingSubmit;
        if (bad == "exact") u.exact_filled_qty = m4a::ratio("2");
        if (bad == "terminal") u.status = TradeStatus::Cancelled;
        CHECK_FALSE(engine::is_affirmatively_working_trade(u, true));
    }
    auto o = h.current();
    o.user_cancel_requested = true;
    h.env.ledger->save_order(o);
    (void)engine::retry_stuck_cancels(*h.env.ctx, {{"R27", st}});
    CHECK(h.rig.io->cancel_calls == 0);
}

TEST_CASE("R25-P2-01 the kill receipt confirms the cancelled remainder and keeps the accounting lock") {
    CancelRig h;
    const auto sweep = engine::emergency_cancel_all_open_orders(*h.env.ctx, "R27");
    CHECK(sweep.at("failed") == 0);
    CHECK(sweep.at("cancelled") == 1);
    CHECK(sweep.at("cancel_pending") == 0);
    REQUIRE(h.rig.io->cancel_calls == 1);
    h.check_receipt();
    CHECK(h.env.ledger->list_order_fills("local").empty());
    (void)engine::sync_broker_orders(*h.env.ctx);
    CHECK(h.current().status == OrderStatus::Cancelled);
    CHECK(h.current().filled_quantity == Shares::of(3));
    CHECK(h.current().fill_price == px("100"));
    CHECK_FALSE(h.env.ledger->get_kv("price_conflict:local"));
    (void)engine::sync_broker_orders(*h.env.ctx);
    CHECK(h.env.ledger->list_order_fills("local").size() == 1);
}

TEST_CASE("R25-P2-01 a dispatch alone cannot prove cancellation and actual contradictions still fail") {
    for (bool conflict : {false, true}) {
        CancelRig h;
        auto o = h.current();
        broker::BrokerCancelOutcome co;
        co.ok = co.price_conflict = true;
        co.dispatch = broker::CancelDispatchState::Dispatched;
        co.evidence_conflict = conflict;
        co.observed_trade = h.rig.poll();
        std::vector<engine::EngineEvent> events;
        CHECK(engine::record_cancel_evidence(*h.env.ctx, o, co, events) == conflict);
        CHECK(h.current().status != OrderStatus::Cancelled);
        CHECK(h.env.ledger->get_kv("unverified_cancel:local").has_value() == conflict);
        CHECK(h.env.ledger->get_kv("price_conflict:local"));
    }
}

TEST_CASE("R26-S1-P0-02 an unattributed terminal cannot remove a live NeedsReview from the kill sweep") {
    CancelRig h(OrderStatus::NeedsReview);
    auto terminal = order(false, "Cancelled", 0);
    terminal["trade"]["order"].erase("account");
    h.rig.io->trades = FeedJson::array({terminal});
    const auto candidates = engine::list_cancellable_orders(*h.env.ctx, std::nullopt, nullptr);
    REQUIRE(candidates.size() == 1);
    CHECK(candidates.front().id == "local");
    REQUIRE(h.rig.poll().identity_conflict);
    h.rig.io->trades = FeedJson::array({order(false, "Cancelled", 0)});
    CHECK(engine::list_cancellable_orders(*h.env.ctx, std::nullopt, nullptr).empty());
}

TEST_CASE("R26-S1-P0-02 every synced state must match each configured account field") {
    for (const bool tw : {false, true}) {
        Rig h(tw);
        for (const char* name : {"Submitted", "Cancelled", "PartFilled"}) {
            for (const char* key : {"account_type", "account_id", "broker_id"}) {
                CAPTURE(name);
                CAPTURE(key);
                auto wire = order(tw, name, std::string_view(name) == "PartFilled" ? 3 : 0);
                wire["trade"]["order"]["account"].erase(key);
                h.io->trades = FeedJson::array({wire});
                const auto row = h.poll();
                CHECK(row.identity_conflict);
                CHECK_FALSE(broker::is_terminal(row.status));
            }
        }
        Rig sim(tw, true);
        auto row = order(tw, "Submitted", 0);
        auto& account = row["trade"]["order"]["account"];
        account.erase("broker_id");
        sim.io->trades = FeedJson::array({row});
        CHECK(sim.poll().status == TradeStatus::Submitted);
        account.erase("account_id");
        sim.io->trades = FeedJson::array({row});
        CHECK(sim.poll().identity_conflict);
        CHECK_FALSE(broker::owns_order(account, tw, "", "branch"));
        account["broker_id"] = "branch";
        CHECK(broker::owns_order(account, tw, "", "branch"));
    }
}

TEST_CASE("R26-S1-P2-02 native and sidecar deal sequences compare UTC milliseconds, including an offset date roll") {
    for (bool tw : {false, true}) for (bool native : {false, true}) {
        CAPTURE(tw);
        CAPTURE(native);
        Rig h(tw);
        for (const char* alias : {"2026-12-15T10:00:00.123-05:00", "2026-12-16T00:00:00.123000+09:00",
                                  "1797346800123", "2026-12-15T10:00:00.124-05:00"}) {
            CAPTURE(alias);
            auto raw = raw_order(tw, "PartFilled", 3);
            auto& deals = raw["status"]["deals"];
            auto duplicate = deals.at(0);
            duplicate["ts"] = alias;
            deals.push_back(duplicate);
            const auto wire = native ? broker::native::normalize_trade_wire(raw, {}, !tw)
                                     : FeedJson{{"order_id", "R27"}, {"trade", raw}};
            h.io->trades = FeedJson::array({wire});
            const auto row = h.poll();
            if (std::string_view(alias).find(".124") != std::string_view::npos) {
                CHECK(row.deal_conflict);
            } else {
                CHECK_FALSE(row.deal_conflict);
                CHECK_FALSE(row.price_conflict);
                CHECK(row.filled_qty == Shares::of(3));
                REQUIRE(row.deals.size() == 1);
                CHECK(row.deals.front().ts_utc_ms == 1'797'346'800'123LL);
            }
        }
    }
}

TEST_CASE("R24-P1-07 symbol, market and authoritative halt resumptions all require a fresh validated print") {
    for (const std::string scope : {"symbol", "market", "snapshot"}) {
        CAPTURE(scope);
        Rig h;
        FeedJson event{{"region", "US"}, {"scope", scope == "snapshot" ? "symbol" : scope},
                       {"seq", 1}, {"is_halted", true}};
        if (scope != "market") event["code"] = h.sym;
        h.io->push("evt.halt", event);
        const auto before = h.now();
        h.snap("90", before);
        h.io->snapshot.erase("reference");
        const auto halted = h.api->get_quote(h.sym);
        REQUIRE(halted.is_halted);
        CHECK_FALSE(halted.rth_session_ready);
        CHECK_FALSE(halted.halt_status_verified);
        h.f.clock.advance_ms(1'000);
        if (scope == "snapshot") {
            event = {{"region", "US"}, {"scope", "snapshot"}, {"snapshot_gen", 2}, {"publish_seq", 2},
                     {"watermark_seq", 2}, {"halts", FeedJson::array()}, {"halt_coverage_ok", true}};
        } else {
            event["seq"] = 2;
            event["is_halted"] = false;
        }
        h.io->push("evt.halt", event);
        const auto resumed = h.api->get_cached_quote_with_age(h.sym).first;
        REQUIRE(resumed);
        CHECK_FALSE(resumed->is_halted);
        CHECK(resumed->is_stale);
        CHECK_FALSE(resumed->rth_session_ready);
        CHECK_FALSE(h.api->get_quote(h.sym).rth_session_ready);
        h.io->push("evt.tick", h.tick("100", before));
        CHECK_FALSE(h.api->get_quote(h.sym).rth_session_ready);
        h.io->push("evt.bidask", {{"code", h.sym}, {"region", "US"}, {"simtrade", false},
            {"bidask", {{"session", "Regular"}, {"datetime", core::format_iso_utc(before)},
                        {"bid_price", FeedJson::array({"89"})}, {"ask_price", FeedJson::array({"91"})}}}});
        CHECK_FALSE(h.api->get_best_bid_ask(h.sym));
        h.io->push("evt.tick", h.tick("90", h.now()));
        CHECK_FALSE(h.api->get_quote(h.sym).rth_session_ready);
        h.f.clock.advance_ms(1);
        h.io->push("evt.tick", h.tick("91", h.now()));
        const auto good = h.api->get_quote(h.sym);
        CHECK(good.rth_session_ready);
        CHECK_FALSE(good.is_stale);
        CHECK(good.price == px("91"));
    }
}

TEST_CASE("R24-P1-07 a halted wire snapshot does not need a separate halt event to lose RTH eligibility") {
    Rig h;
    h.io->snapshot["tradable_status"] = 2;
    const auto halted = h.api->get_quote(h.sym);
    REQUIRE(halted.is_halted);
    CHECK_FALSE(halted.rth_session_ready);
    const auto verify = h.api->verify_live_snapshot_quote(h.sym);
    REQUIRE(verify);
    CHECK_FALSE(verify->rth_session_ready);
    h.io->push("evt.halt", {{"region", "US"}, {"scope", "symbol"}, {"code", h.sym}, {"is_halted", false}});
    const auto resumed = h.api->get_quote(h.sym);
    CHECK_FALSE(resumed.is_halted);
    CHECK(resumed.is_stale);
    CHECK_FALSE(resumed.rth_session_ready);
}

void check_sell(m4a::Env& env, storage::OrderKind kind = storage::OrderKind::Mkt) {
    engine::GuardRequest req;
    req.symbol = "AAPL";
    req.action = core::Action::Sell;
    req.quantity = Shares::of(1);
    req.order_type = kind;
    if (kind == storage::OrderKind::Lmt) req.limit_price = px("99");
    engine::check_order_guards(*env.ctx, req, env.settings, env.ctx->session());
}

void require_quote_block(m4a::Env& env) {
    try {
        check_sell(env);
        FAIL("An unverified quote authorized a market sell");
    } catch (const engine::GateBlocked& ex) {
        CHECK(ex.code() == engine::BlockCode::BrokerUnhealthy);
    }
}

TEST_CASE("R26-S1-P1-03 a 09:29:59 premarket snapshot cannot support a 09:30:01 market sell") {
    for (const std::string name : {"PreMarket", "PostMarket", "AfterHours", "Overnight"}) {
        CAPTURE(name);
        Rig h;
        const auto open = m4a::ny("2026-12-15", 9, 30);
        h.f.clock.set_utc_ms(open - 1'000);
        h.snap("100", h.now());
        h.io->snapshot["session"] = name;
        auto q = h.api->get_quote(h.sym);
        CHECK_FALSE(q.rth_session_ready);
        CHECK(q.extended_session == (name == "PreMarket" ? feeds::ExtendedSession::Pre : feeds::ExtendedSession::Post));
        m4a::Env env(BrokerType::ShioajiSim, open + 1'000, false);
        REQUIRE(env.ctx->session().is_rth);
        env.mock->full_quotes[h.sym] = q;
        require_quote_block(env);
        q.extended_session = feeds::ExtendedSession::None;
        env.mock->full_quotes[h.sym] = q;
        require_quote_block(env);
        // Move beyond the separate opening delay for the positive control.
        m4a::Env regular(BrokerType::ShioajiSim, m4a::ny("2026-12-15", 10), false);
        q.rth_session_ready = true;
        q.ts_utc_ms = regular.ctx->now_ms();
        regular.mock->full_quotes[h.sym] = q;
        CHECK_NOTHROW(check_sell(regular));
    }
}

TEST_CASE("R26-S1-P1-07 a live tick that arrives inside the RPC wins over the delayed snapshot across both caches") {
    for (bool tw : {false, true}) for (bool batch : {false, true}) {
        CAPTURE(tw);
        CAPTURE(batch);
        Rig h(tw);
        h.snap("94", h.now() - 5'000);
        h.io->snapshot["buy_price"] = "93";
        h.io->snapshot["sell_price"] = "95";
        h.io->during_rpc = h.tick("100", h.now());
        if (batch) h.api->prefetch_quotes({h.sym});
        const auto q = h.api->get_quote(h.sym);
        REQUIRE(q.rth_session_ready);
        CHECK(q.price == px("100"));
        CHECK(q.ts_utc_ms == h.now());
        CHECK(q.origin == feeds::QuoteOrigin::StreamTick);
        const auto cached = h.api->get_cached_quote_with_age(h.sym).first;
        REQUIRE(cached);
        CHECK(cached->price == px("100"));
        CHECK_FALSE(h.api->snapshot_book_hint(h.sym));
        const auto raw = h.f.md.cached_raw_quote_with_age(h.sym);
        if (raw) CHECK(raw->first.price != px("94"));
        h.f.clock.advance_ms(16'000);
        h.snap("101", h.now());
        h.api->prefetch_quotes({h.sym});
        CHECK(h.api->get_quote(h.sym).price == px("101"));
    }
}

TEST_CASE("R26-S1-P1-07 expiry of the polling interval cannot roll back a newer live print") {
    for (bool tw : {false, true}) for (bool stream : {false, true}) for (bool thin : {false, true}) {
        CAPTURE(tw);
        CAPTURE(stream);
        CAPTURE(thin);
        Rig h(tw);
        const auto ts = h.now();
        if (stream) h.io->push("evt.tick", h.tick("100", ts));
        REQUIRE(h.api->get_quote(h.sym).rth_session_ready);
        h.f.clock.advance_ms(16'000);
        h.snap("94", thin ? h.now() - 61'000 : ts - 5'000);
        const auto q = h.api->get_quote(h.sym);
        CHECK(q.price == px("100"));
        CHECK(q.ts_utc_ms == ts);
        const auto cached = h.api->get_cached_quote_with_age(h.sym).first;
        REQUIRE(cached);
        CHECK(cached->ts_utc_ms == ts);
        CHECK(h.f.md.cached_raw_quote_no_override(h.sym).price != px("94"));
    }
}

TEST_CASE("R26-S1-P1-08 trading books exclude crossed and wide quotes from streams and verified snapshots") {
    for (bool tw : {false, true}) for (const char* bid : {"1", "101", "94.99", "95"}) {
        CAPTURE(tw);
        CAPTURE(bid);
        const std::string_view side(bid);
        const char* ask = side == "1" ? "499" : (side == "101" ? "99" : "105");
        const bool sane = side == "95";
        Rig h(tw);
        h.book(bid, ask);
        CHECK(h.api->get_best_bid_ask(h.sym).has_value() == sane);
        h.io->snapshot["buy_price"] = bid;
        h.io->snapshot["sell_price"] = ask;
        REQUIRE(h.api->verify_live_snapshot_quote(h.sym));
        CHECK(h.api->get_best_bid_ask(h.sym).has_value() == sane);
    }
}

TEST_CASE("R26-S1-P1-08 abnormal BBO cannot veto protective sells even after a snapshot cross-check") {
    m4a::Env env(BrokerType::ShioajiSim, m4a::ny("2026-12-15", 10), false);
    env.mock->quotes["AAPL"] = px("100");
    for (const auto& book : {broker::BestBidAsk{px("1"), px("499"), 1},
                             broker::BestBidAsk{px("251"), px("249"), 1}}) {
        auto q = env.mock->get_quote("AAPL");
        q.prev_close = px("100");
        env.mock->full_quotes["AAPL"] = q;
        env.mock->best_bid_asks["AAPL"] = book;
        CHECK_NOTHROW(check_sell(env));
        CHECK_NOTHROW(check_sell(env, storage::OrderKind::Lmt));
        q.prev_close = px("150");
        env.mock->full_quotes["AAPL"] = q;
        env.mock->snapshot_quotes["AAPL"] = q;
        const auto calls = env.mock->verify_snapshot_calls;
        CHECK_NOTHROW(check_sell(env));
        CHECK_NOTHROW(check_sell(env, storage::OrderKind::Lmt));
        CHECK(env.mock->verify_snapshot_calls == calls + 2);
    }
    env.mock->best_bid_asks["AAPL"] = {px("249"), px("251"), 1};
    CHECK_THROWS_AS(check_sell(env), engine::GateBlocked);
    CHECK_THROWS_AS(check_sell(env, storage::OrderKind::Lmt), engine::GateBlocked);
}

TEST_CASE("R26-S1-P1-09 malformed, absent and unrelated snapshot codes cannot authorize an order") {
    for (bool tw : {false, true}) for (const std::string mode : {"missing", "empty", "foreign", "number"}) {
        CAPTURE(tw);
        CAPTURE(mode);
        Rig h(tw);
        h.snap("103.25", h.now());
        if (mode == "missing") h.io->snapshot.erase("code");
        if (mode == "empty") h.io->snapshot["code"] = " ";
        if (mode == "foreign") h.io->snapshot["code"] = "OTHER";
        if (mode == "number") h.io->snapshot["code"] = 2330;
        h.api->prefetch_quotes({h.sym});
        CHECK_FALSE(h.api->verify_live_snapshot_quote(h.sym));
        const auto q = h.api->get_quote(h.sym);
        CHECK(q.price != px("103.25"));
        CHECK(q.source != (tw ? feeds::QuoteSource::ShioajiTw : feeds::QuoteSource::ShioajiUs));
        if (!tw) {
            m4a::Env env(BrokerType::ShioajiSim, h.now(), false);
            env.mock->full_quotes[h.sym] = q;
            require_quote_block(env);
        }
        h.io->snapshot["code"] = h.sym;
        const auto good = h.api->get_quote(h.sym);
        REQUIRE(good.rth_session_ready);
        CHECK(good.price == px("103.25"));
    }
}

TEST_CASE("R26-S1-P2-01 price change never replaces an independent snapshot reference") {
    for (const std::string change : {"39", "7", "7.01", "-9", "-9.01", "1"}) {
        CAPTURE(change);
        Rig h;
        h.io->snapshot["reference"] = "102";
        REQUIRE(h.api->get_quote(h.sym).prev_close == px("102"));
        h.f.clock.advance_ms(1);
        auto print = h.tick("99", h.now());
        print["tick"].erase("reference");
        print["tick"]["_snap_reference"] = "100";
        print["tick"]["price_chg"] = change;
        h.io->push("evt.tick", print);
        const auto q = h.api->get_cached_quote_with_age(h.sym).first;
        REQUIRE(q);
        CHECK(q->rth_session_ready);
        CHECK(q->prev_close == px("100"));
    }
}

TEST_CASE("US Shioaji 1.8.1 leaked seq=1 ts=0 synthetic deal strips cleanly while preserving negative guards") {
    Rig h(false);
    Rig tw(true);
    const broker::native::AccountSelector us_acct{"H", "9A95", "0123456", "", true};
    const broker::native::AccountSelector tw_acct{"S", "9A95", "0123456", "", true};
    auto make_us_raw = [](FeedJson deals, const char* id = "R27", const char* avg = "147.85", const char* dq = "40") {
        auto row = native_broker_fixture::trade(false, id, "Filled", 40, 0);
        row["order"]["quantity"] = row["status"]["order_quantity"] = 40;
        row["order"]["price"] = "147.95";
        row["status"]["avg_price"] = avg;
        row["status"]["deal_quantity"] = dq;
        row["status"]["deals"] = std::move(deals);
        return row;
    };
    auto wrap_wire = [](FeedJson raw) {
        const std::string oid = raw.at("order").at("id").get<std::string>();
        return FeedJson{
            {"order_id", oid},
            {"seqno", raw.at("order").at("seqno")},
            {"status", raw.at("status").at("status")},
            {"deal_quantity", raw.at("status").at("deal_quantity")},
            {"trade", std::move(raw)},
        };
    };
    auto norm_and_verify = [&](const FeedJson& raw, bool is_us) {
        FeedJson nw = broker::native::normalize_trade_wire(raw, {}, is_us);
        broker::native::enforce_cancel_evidence_on_wire(nw, raw, is_us, is_us ? us_acct : tw_acct, nullptr, true);
        return nw;
    };

    // Positive A: leaked seq="1" ts=0.0 placeholder alongside dated fractional-epoch fill -> clean Filled.
    auto clean_raw = make_us_raw(FeedJson::array({
        {{"seq", "1"}, {"price", "147.85"}, {"quantity", "40"}, {"ts", 0.0}},
        {{"seq", "r1"}, {"price", "147.85"}, {"quantity", "40"}, {"ts", "1797517927.433"}}}));
    h.io->trades = FeedJson::array({wrap_wire(clean_raw)});
    const auto st = h.poll();
    CHECK(st.status == TradeStatus::Filled);
    CHECK_FALSE(st.deal_data_anomaly);
    CHECK_FALSE(st.deal_conflict);
    CHECK_FALSE(st.price_conflict);
    CHECK(st.filled_qty == Shares::of(40));
    CHECK(st.exact_avg_fill_price == m4a::ratio("147.85"));
    REQUIRE(st.deals.size() == 1U);
    CHECK(st.deals[0].seq == "r1");
    CHECK(st.deals[0].ts_utc_ms == std::optional<std::int64_t>{1797517927433LL});

    const auto nw = norm_and_verify(clean_raw, true);
    CHECK(nw.at("status") == "Filled");
    CHECK_FALSE(nw.value("deal_data_anomaly", false));
    CHECK_FALSE(nw.value("deal_conflict", false));
    REQUIRE(nw.at("trade").at("status").at("deals").size() == 1U);
    CHECK(nw.at("trade").at("status").at("deals")[0].at("seq") == "r1");

    // Positive B: stale partial synthetic + multi-fill real deals summing to explicit deal_quantity.
    auto multi_raw = make_us_raw(FeedJson::array({
        {{"seq", "1"}, {"price", "147.875"}, {"quantity", "10"}, {"ts", "0"}},
        {{"seq", "r1"}, {"price", "147.8"}, {"quantity", "10"}, {"ts", "1797517927.100"}},
        {{"seq", "r2"}, {"price", "147.9"}, {"quantity", "30"}, {"ts", "2026-12-17T14:32:07.433Z"}}}),
        "R27M", "147.875", "40");
    h.io->trades = FeedJson::array({wrap_wire(multi_raw)});
    const auto st_multi = h.api->sync_open_orders({"R27M"}, true).at("R27M");
    CHECK(st_multi.status == TradeStatus::Filled);
    CHECK_FALSE(st_multi.deal_data_anomaly);
    CHECK_FALSE(st_multi.deal_conflict);
    CHECK(st_multi.filled_qty == Shares::of(40));
    CHECK(st_multi.exact_avg_fill_price == m4a::ratio("147.875"));
    CHECK(norm_and_verify(multi_raw, true).at("status") == "Filled");

    // Negative 1: TW must NEVER strip seq="1" ts=0.0 duplicates.
    auto tw_raw = native_broker_fixture::trade(true, "R27", "Filled", 3, 0);
    tw_raw["order"]["quantity"] = tw_raw["status"]["order_quantity"] = 3;
    tw_raw["order"]["price"] = tw_raw["status"]["avg_price"] = "100";
    tw_raw["status"]["deals"] = FeedJson::array({
        {{"seq", "1"}, {"price", "100"}, {"quantity", 3}, {"ts", 0.0}},
        {{"seq", "r1"}, {"price", "100"}, {"quantity", 3}, {"ts", "1797517927.433"}}});
    tw.io->trades = FeedJson::array({wrap_wire(tw_raw)});
    const auto tw_st = tw.poll();
    CHECK(tw_st.status == TradeStatus::Unknown);
    CHECK(tw_st.deal_data_anomaly);
    CHECK(tw_st.deal_conflict);
    const auto tw_nw = norm_and_verify(tw_raw, false);
    CHECK(tw_nw.at("status") == "Unknown");
    CHECK(tw_nw.value("deal_data_anomaly", false));
    CHECK(tw_nw.value("deal_conflict", false));
    REQUIRE(tw_nw.at("trade").at("status").at("deals").size() == 2U);

    // Negative 2-4: non-zero ts, mismatched synthetic price, or incomplete real sum stays Unknown + anomaly.
    auto short_raw = make_us_raw(FeedJson::array({
        {{"seq", "1"}, {"price", "147.85"}, {"quantity", "20"}, {"ts", 0.0}},
        {{"seq", "r1"}, {"price", "147.85"}, {"quantity", "15"}, {"ts", "1797517927.433"}}}),
        "R27B4", "147.85", "20");
    short_raw["order"]["quantity"] = short_raw["status"]["order_quantity"] = 20;
    for (const auto& bad : {
             make_us_raw(FeedJson::array({
                 {{"seq", "1"}, {"price", "147.85"}, {"quantity", "40"}, {"ts", "1797517927.100"}},
                 {{"seq", "r1"}, {"price", "147.85"}, {"quantity", "40"}, {"ts", "1797517927.433"}}}), "R27B1"),
             make_us_raw(FeedJson::array({
                 {{"seq", "1"}, {"price", "147.85"}, {"quantity", "40"}, {"ts", 17}},
                 {{"seq", "r1"}, {"price", "147.85"}, {"quantity", "40"}, {"ts", "1797517927.433"}}}), "R27B2"),
             make_us_raw(FeedJson::array({
                 {{"seq", "1"}, {"price", "140.00"}, {"quantity", "40"}, {"ts", 0.0}},
                 {{"seq", "r1"}, {"price", "147.85"}, {"quantity", "40"}, {"ts", "1797517927.433"}}}), "R27B3"),
             short_raw}) {
        const std::string bid = bad.at("order").at("id").get<std::string>();
        h.io->trades = FeedJson::array({wrap_wire(bad)});
        const auto bad_st = h.api->sync_open_orders({bid}, true).at(bid);
        CHECK(bad_st.status == TradeStatus::Unknown);
        CHECK(bad_st.deal_data_anomaly);
        const auto bad_nw = norm_and_verify(bad, true);
        CHECK(bad_nw.at("status") == "Unknown");
        CHECK(bad_nw.value("deal_data_anomaly", false));
        REQUIRE(bad_nw.at("trade").at("status").at("deals").size() == 2U);
    }

    // Codex P1-01 + P2-01 + Timestamp parity: missing deal_quantity, unpriced/multi synthetic, Cancelled mismatch
    auto missing_dq = make_us_raw(FeedJson::array({
        {{"seq", "1"}, {"price", "147.85"}, {"quantity", "40"}, {"ts", "-0.0"}},
        {{"seq", "r1"}, {"price", "147.85"}, {"quantity", "40"}, {"ts", "1.797517927433e9"}}}), "R27M2");
    missing_dq["status"]["deal_quantity"] = nullptr;
    auto two_syn = make_us_raw(FeedJson::array({
        {{"seq", "1"}, {"price", "147.85"}, {"quantity", "40"}, {"ts", -0.0}},
        {{"seq", "1"}, {"price", "147.85"}, {"quantity", "40"}, {"ts", "-0.0"}},
        {{"seq", "r1"}, {"price", "147.85"}, {"quantity", "40"}, {"ts", "1797517927433.5"}}}), "R27M3");
    auto zero_syn = make_us_raw(FeedJson::array({
        {{"seq", "1"}, {"price", "0"}, {"quantity", "40"}, {"ts", 0}},
        {{"seq", "r1"}, {"price", "147.85"}, {"quantity", "40"}, {"ts", "1797517927433.5"}}}), "R27Z");
    auto cancelled_mismatch = make_us_raw(FeedJson::array({
        {{"seq", "1"}, {"price", "147.85"}, {"quantity", "20"}, {"ts", 0}},
        {{"seq", "r1"}, {"price", "147.85"}, {"quantity", "15"}, {"ts", 1797517927.433}}}), "R27C", "147.85", "20");
    cancelled_mismatch["order"]["quantity"] = cancelled_mismatch["status"]["order_quantity"] = 20;
    cancelled_mismatch["status"]["status"] = "Cancelled";
    cancelled_mismatch["status"]["cancel_quantity"] = 0;
    for (const auto& bad : {missing_dq, two_syn, zero_syn, cancelled_mismatch}) {
        const std::string bid = bad.at("order").at("id").get<std::string>();
        h.io->trades = FeedJson::array({wrap_wire(bad)});
        const auto st2 = h.api->sync_open_orders({bid}, true).at(bid);
        CHECK(st2.status == TradeStatus::Unknown);
        CHECK(st2.deal_data_anomaly);
        const auto nw2 = norm_and_verify(bad, true);
        CHECK(nw2.at("status") == "Unknown");
        CHECK(nw2.value("deal_data_anomaly", false));
        if (bid == "R27C") CHECK(nw2.value("unverified_cancel", false));
    }

    // Valid sci / fractional-ms timestamps alongside "-0.0" synthetic strip cleanly!
    for (const FeedJson& ts_val : {FeedJson("1.797517927433e9"), FeedJson("1797517927433.5")}) {
        auto ok_sci = make_us_raw(FeedJson::array({
            {{"seq", "1"}, {"price", "147.85"}, {"quantity", "40"}, {"ts", "-0.0"}},
            {{"seq", "r1"}, {"price", "147.85"}, {"quantity", "40"}, {"ts", ts_val}}}), "R27S");
        h.io->trades = FeedJson::array({wrap_wire(ok_sci)});
        const auto st_sci = h.api->sync_open_orders({"R27S"}, true).at("R27S");
        CHECK(st_sci.status == TradeStatus::Filled);
        CHECK_FALSE(st_sci.deal_data_anomaly);
        REQUIRE(st_sci.deals.size() == 1U);
        CHECK(st_sci.deals[0].ts_utc_ms == std::optional<std::int64_t>{1797517927433LL});
    }
}

TEST_CASE("D05-P3-1 & D12-P1-2 & P2-A: same-seqno backfill, contract.fetch OES + exchange conflict isolation") {
    // D05-P3-1: retain_poll_deals merges differing seqno AND backfills null price/ts on the SAME seqno!
    FeedJson prev = native_broker_fixture::trade(false, "OID-P3", "PartFilled", 2, 0);
    prev["status"]["deals"] = FeedJson::array({{{"seqno", "d-seqno-1"}, {"price", "100"}, {"quantity", "2"}, {"ts", "2026-12-17T15:00:00Z"}}});
    FeedJson poll = native_broker_fixture::trade(false, "OID-P3", "Filled", 5, 0);
    poll["status"]["deals"] = FeedJson::array({{{"seqno", "d-seqno-2"}, {"price", "101"}, {"quantity", "3"}, {"ts", "2026-12-17T15:00:01Z"}}});
    CHECK(broker::native::retain_poll_deals(poll, prev, false, core::Ratio::from_units(5)));
    CHECK(poll.at("status").at("deals").size() == 2U);

    FeedJson p_null = native_broker_fixture::trade(false, "OID-P3B", "PartFilled", 2, 0);
    p_null["status"]["deals"] = FeedJson::array({{{"seqno", "s-same"}, {"price", nullptr}, {"quantity", "2"}, {"ts", nullptr}}});
    FeedJson p_back = native_broker_fixture::trade(false, "OID-P3B", "Filled", 2, 0);
    p_back["status"]["deals"] = FeedJson::array({{{"seqno", "s-same"}, {"price", "100"}, {"quantity", "2"}, {"ts", "2026-12-17T15:00:00Z"}}});
    CHECK(broker::native::retain_poll_deals(p_back, p_null, false, core::Ratio::from_units(2)));
    REQUIRE(p_back.at("status").at("deals").size() == 1U);
    CHECK(p_back.at("status").at("deals")[0].at("price") == "100");
    CHECK(p_back.at("status").at("deals")[0].at("ts") == "2026-12-17T15:00:00Z");

    gt::native_test::MockShioajiV181Server srv;
    FeedJson payload;
    srv.set_handler([&](const gt::native_test::RecordedRequest&) { return gt::native_test::MockResponse(200, payload.dump()); });
    auto snap = std::make_shared<broker::native::SessionSnapshot>();
    snap->endpoint = broker::native::NativeEndpoint{{}, srv.base_url(), "Bearer k:s", false};
    snap->instance_id = srv.instance_id();
    broker::native::NativeSessionState st;
    st.active_snap = snap;
    core::ManualClock clk(m4a::tpe("2026-12-18", 9, 0), 1000);
    broker::native::RequestFence fence{snap, clk.now_mono_ms() + 10'000, nullptr, nullptr, nullptr};

    // P2-A + D12-P1-2: matching duplicate passes, conflicting exchanges (TSE vs OES on 2330) are excluded cleanly.
    payload = {{"contracts", FeedJson::array({
        nullptr, {{"code", "TXF"}, {"exchange", "TAIFEX"}, {"security_type", "FUT"}, {"region", "TW"}},
        {{"code", "2330"}, {"exchange", "TSE"}, {"security_type", "STK"}, {"region", "TW"}},
        {{"code", "6589"}, {"exchange", "OES"}, {"security_type", "STK"}, {"region", "TW"}},
        {{"code", "6589"}, {"exchange", "OES"}, {"security_type", "STK"}, {"region", "TW"}},
        {{"code", "2330"}, {"exchange", "OES"}, {"security_type", "STK"}, {"region", "TW"}}})}};
    const auto ok = broker::native::handle_contract_fetch(st, fence, clk, FeedJson{{"region", "TW"}}, {});
    REQUIRE(ok.has_value());
    CHECK(ok->at("total") == 1);
    CHECK(ok->at("skipped_invalid") == 4);
    CHECK(ok->at("skipped_duplicate") == 1);
    CHECK(st.contracts.count({"TW", "6589"}) == 1U);
    CHECK(st.contracts.count({"TW", "2330"}) == 0U);
    payload = {{"contracts", FeedJson::array({{{"code", "2330"}, {"exchange", "TSE"}, {"security_type", "STK"}, {"region", "TW"}},
                                             {{"code", "2330"}, {"exchange", "OES"}, {"security_type", "STK"}, {"region", "TW"}}})}};
    CHECK_FALSE(broker::native::handle_contract_fetch(st, fence, clk, FeedJson{{"region", "TW"}}, {}).has_value());
}
}  // TEST_SUITE
}  // namespace wave27
