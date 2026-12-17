// Wave R28, Track 3A — Broker, Sidecar, Cancel & Quote Safety regression tests.
#include <doctest/doctest.h>

#include "native_broker_fixture.hpp"
#include "broker/quote_safety.hpp"
#include "engine/bot_rules.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/reservations.hpp"
#include "engine/working_evidence.hpp"

namespace wave28 {
using namespace gt;
using broker::FeedJson;
using broker::TradeStatus;
using core::Action;
using core::BrokerType;
using core::OrderStatus;
using core::Shares;
using m4a::money;
using m4a::px;
using m4a::ratio;

struct CancelRig {
    m4a::Env e;
    std::string sym;
    broker::BrokerTradeStatus terminal;

    explicit CancelRig(Action side, bool tw = false)
        : e(tw ? BrokerType::ShioajiTwSim : BrokerType::ShioajiSim,
            tw ? m4a::tpe("2026-12-15", 10) : m4a::ny("2026-12-15", 10), false),
          sym(tw ? "2330" : "AAPL") {
        e.set_cash(money("50000"));
        if (side == Action::Sell) {
            storage::ManualPosition pos;
            pos.symbol = sym;
            pos.shares = Shares::of(10);
            pos.avg_cost = px("90");
            pos.total_cost_basis = money("900");
            e.ledger->save_manual_position(pos, e.ctx->now_iso());
        }
        auto o = m4a::draft(sym, side, 10, side == Action::Buy ? "110" : "95");
        o.id = "local";
        o.broker_order_id = "R28";
        o.status = OrderStatus::Submitted;
        o.broker_type = e.ctx->account();
        o.submitted_et_date = o.effective_et_date = "2026-12-15";
        o.created_at = e.ctx->now_iso();
        o.updated_at = o.created_at;
        e.ledger->save_order(o);

        terminal.broker_order_id = o.broker_order_id;
        terminal.action = side;
        terminal.has_action = true;
        terminal.symbol = sym;
        terminal.order_qty = o.quantity;
        terminal.trade_date_ymd = "2026-12-15";
        terminal.order_datetime_ms = e.ctx->now_ms();
        terminal.status = TradeStatus::Cancelled;
        terminal.filled_qty = terminal.deals_qty = Shares::of(3);
        terminal.exact_filled_qty = terminal.priced_filled_qty = ratio("3");
        terminal.avg_fill_price = px("100");
        terminal.exact_avg_fill_price = terminal.raw_avg_fill_price = ratio("100");
        terminal.exact_cum_value = terminal.exact_cum_gross = money("300");
        terminal.deals.push_back({Shares::of(3), px("100"), ratio("100"), "one", e.ctx->now_ms(), 0, ratio("3")});
        terminal.price_corroborated = true;
        broker::BrokerCancelOutcome co;
        co.ok = true;
        co.dispatch = broker::CancelDispatchState::Dispatched;
        co.observed_trade = terminal;
        co.observed_deal_qty = terminal.filled_qty;
        co.observed_exact_qty = terminal.exact_filled_qty;
        co.observed_avg_price = terminal.avg_fill_price;
        co.observed_exact_avg_price = terminal.exact_avg_fill_price;
        e.mock->cancel_observation = co;
    }

    storage::OrderRecord current() const { return e.ledger->get_order_by_id("local").value(); }

    void book_at_101() {
        auto first = terminal;
        first.status = TradeStatus::PartiallyFilled;
        first.avg_fill_price = first.deals.front().price = px("101");
        first.exact_avg_fill_price = first.raw_avg_fill_price = first.deals.front().exact_price = ratio("101");
        first.exact_cum_gross = first.exact_cum_value = money("303");
        (void)engine::process_single_order_update(*e.ctx, first);
        auto o = current();
        REQUIRE(o.filled_quantity == Shares::of(3));
        REQUIRE(o.fill_price == px("101"));
        engine::mark_price_lock(*e.ctx, o, true);
    }

    void cancel_remainder() {
        const auto sweep = engine::emergency_cancel_all_open_orders(*e.ctx, "R28");
        REQUIRE(e.mock->cancel_calls == 1);
        CHECK(sweep.at("cancelled") == 1);
        CHECK(sweep.at("cancel_pending") == 0);
        CHECK(sweep.at("failed") == 0);
        REQUIRE(current().status == OrderStatus::Cancelled);
        CHECK(current().tentative_fill_price);
        CHECK(e.ledger->get_kv("price_conflict:local") == "corroboration");
        CHECK_FALSE(e.ledger->get_kv("unverified_cancel:local"));
        CHECK_FALSE(e.ledger->get_kv("cancel_rpc_attempted:local"));
        CHECK(engine::cancel_fill_floor(*e.ctx, current()) == ratio("3"));
        CHECK(e.saw("order_cancelled"));
    }

    void reconcile() {
        e.mock->statuses["R28"] = terminal;
        (void)engine::sync_broker_orders(*e.ctx);
        REQUIRE(current().status == OrderStatus::Cancelled);
        REQUIRE(current().filled_quantity == Shares::of(3));
        CHECK(current().fill_price == px("100"));
        CHECK_FALSE(current().tentative_fill_price);
        CHECK_FALSE(e.ledger->get_kv("price_conflict:local"));
        CHECK(e.ledger->list_order_fills("local").size() == 1);
    }
};

TEST_SUITE("wave28.broker_cancel_quote") {
TEST_CASE("R25-P2-01 a local price dispute does not turn an owned cancellation into a failed kill") {
    CancelRig h(Action::Buy);
    h.book_at_101();
    REQUIRE_FALSE(h.e.mock->cancel_observation->price_conflict);
    h.cancel_remainder();
    CHECK(h.current().fill_price == px("101"));
    CHECK(engine::buy_reservations(*h.e.ctx, h.e.settings).all.is_zero());
    h.reconcile();
}

TEST_CASE("R25-P2-01 an inconsistent identity, quantity or cancellation remains unverified") {
    for (const std::string bad : {"identity", "quantity", "lower", "exact", "unverified", "evidence", "refused"}) {
        CAPTURE(bad);
        CancelRig h(Action::Buy);
        h.book_at_101();
        auto co = *h.e.mock->cancel_observation;
        if (bad == "identity") co.observed_trade->symbol = "MSFT";
        if (bad == "quantity") co.observed_deal_qty = Shares::of(4);
        if (bad == "lower") co.observed_deal_qty = Shares::of(2);
        if (bad == "exact") co.observed_trade->exact_filled_qty = ratio("2");
        if (bad == "unverified") co.observed_trade->unverified_cancel = true;
        if (bad == "evidence") co.evidence_conflict = true;
        if (bad == "refused") co.ok = false;
        std::vector<engine::EngineEvent> events;
        auto o = h.current();
        CHECK(engine::record_cancel_evidence(*h.e.ctx, o, co, events));
        CHECK(h.current().status == OrderStatus::NeedsReview);
        CHECK(h.e.ledger->get_kv("unverified_cancel:local") == "cancel_evidence_conflict");
        CHECK_FALSE(h.e.saw("order_cancelled"));
    }
}

TEST_CASE("R27-S1-P1-02 cancelling seven leaves only three unbooked sales reserved until the next poll") {
    CancelRig h(Action::Sell);
    h.e.mock->cancel_observation->price_conflict = true;
    REQUIRE(engine::free_manual_sell_shares(*h.e.ctx, h.sym) == Shares{});
    h.cancel_remainder();
    REQUIRE(h.current().filled_quantity == Shares{});
    CHECK(h.current().quantity == Shares::of(10));
    CHECK(h.e.ledger->list_open_orders().empty());
    CHECK(h.e.ledger->get_manual_position(h.sym)->shares == Shares::of(10));
    CHECK(engine::reserved_manual_sell_shares(*h.e.ctx, h.sym) == Shares::of(3));
    CHECK(engine::free_manual_sell_shares(*h.e.ctx, h.sym) == Shares::of(7));
    h.e.rebuild();
    CHECK(engine::free_manual_sell_shares(*h.e.ctx, h.sym) == Shares::of(7));
    h.reconcile();
    CHECK(h.e.ledger->get_manual_position(h.sym)->shares == Shares::of(7));
    CHECK(engine::reserved_manual_sell_shares(*h.e.ctx, h.sym) == Shares{});
    CHECK(engine::free_manual_sell_shares(*h.e.ctx, h.sym) == Shares::of(7));
}

TEST_CASE("R27-S1-P1-02 terminal buy reserves the unbooked gross and fee only, in either market") {
    for (const bool tw : {false, true}) {
        CAPTURE(tw);
        CancelRig h(Action::Buy, tw);
        h.e.mock->cancel_observation->price_conflict = true;
        h.cancel_remainder();
        REQUIRE(h.current().filled_quantity == Shares{});
        const auto r = engine::buy_reservations(*h.e.ctx, h.e.settings);
        CHECK(r.open_buy_gross == money("330"));
        CHECK(r.all >= money("330"));
        CHECK(r.all < money("350"));
        CHECK(r.unconfirmed == r.all);
        CHECK(r.broker_open.is_zero());
        CHECK(engine::free_local_cash(*h.e.ctx, h.e.settings) == money("50000") - r.all);
        h.reconcile();
        CHECK(engine::buy_reservations(*h.e.ctx, h.e.settings).all.is_zero());
    }
}

TEST_CASE("R27-S1-P1-02 an observed five with three booked locks two even on historical terminal rows") {
    CancelRig h(Action::Sell);
    auto o = h.current();
    o.created_at = "2025-01-01T00:00:00Z";
    o.filled_quantity = Shares::of(3);
    engine::remember_observed_qty(*h.e.ctx, o, ratio("5"));
    for (const auto status : {OrderStatus::Cancelled, OrderStatus::Expired, OrderStatus::Rejected, OrderStatus::Filled}) {
        o.status = status;
        h.e.ledger->save_order(o);
        CHECK(engine::reserved_manual_sell_shares(*h.e.ctx, h.sym) == Shares::of(2));
    }
    h.e.ledger->delete_kv("cancel_observed_qty:local");
    CHECK(engine::reserved_manual_sell_shares(*h.e.ctx, h.sym) == Shares::of(2));
    o.filled_quantity = Shares::of(5);
    h.e.ledger->save_order(o);
    CHECK(engine::reserved_manual_sell_shares(*h.e.ctx, h.sym) == Shares{});
}

// Keep streaming events and poll replies on the same simulated transport.
struct Quotes final : broker::IShioajiTransport {
    broker::SidecarRpc::EventHandler push;
    FeedJson snapshot;
    int polls{0};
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
    broker::RpcResult call(const std::string& method, FeedJson, int) override {
        if (method == "session.open") return native_broker_fixture::opened();
        if (method == "contract.get") return FeedJson{{"contract", {
            {"code", "2330"}, {"exchange", "TSE"}, {"update_date", "2026-12-15"}, {"reference", "100"},
            {"limit_down", "90"}, {"limit_up", "110"}}}};
        if (method == "quote.snapshots") {
            ++polls;
            return FeedJson{{"snapshots", FeedJson::array({snapshot})}};
        }
        return FeedJson{{"trades", FeedJson::array()}};
    }
};

struct QuoteRig {
    native_broker_fixture::Fixture f;
    std::shared_ptr<Quotes> io = std::make_shared<Quotes>();
    std::string sym;
    std::unique_ptr<broker::ShioajiBrokerBase> api;

    explicit QuoteRig(bool tw = false) : sym(tw ? "2330" : "AAPL") {
        auto deps = f.deps();
        deps.sidecar = io;
        if (tw) {
            f.clock.set_utc_ms(m4a::tpe("2026-12-15", 10));
            api = std::make_unique<broker::ShioajiTWBroker>(deps, f.simulated);
        } else {
            api = std::make_unique<broker::ShioajiUSBroker>(deps, f.simulated);
        }
        REQUIRE(api->connect().connected);
        snapshot("100", now());
    }
    std::int64_t now() const { return f.clock.now_utc_ms(); }
    void snapshot(const char* price, std::int64_t ts) {
        io->snapshot = {{"code", sym}, {"open", "100"}, {"close", price}, {"reference", "100"},
                        {"tradable_status", 1}, {"ts", sym == "2330" ? ts * 1'000'000 : ts}};
    }
    void tick(const char* price, std::int64_t ts, FeedJson extra = FeedJson::object()) {
        FeedJson row{{"open", "100"}, {"close", price}, {"volume", 1}, {"session", "Regular"},
                     {"datetime", core::format_iso_utc(ts)}};
        if (!extra.contains("_snap_reference")) row["reference"] = "100";
        row.update(extra);
        io->push("evt.tick", {{"region", "US"}, {"code", sym}, {"simtrade", false}, {"tick", row}});
    }
    void halt(const std::string& scope, bool halted, bool snapshot_event) {
        FeedJson row{{"region", "US"}, {"scope", scope}, {"is_halted", halted}, {"seq", halted ? 1 : 2}};
        if (scope == "symbol") row["code"] = sym;
        if (snapshot_event) {
            const int seq = halted ? 2 : 3;
            io->push("evt.halt", {{"region", "US"}, {"scope", "snapshot"}, {"publish_seq", seq},
                                  {"snapshot_gen", seq}, {"watermark_seq", seq},
                                  {"halts", halted ? FeedJson::array({row}) : FeedJson::array()}});
        } else {
            io->push("evt.halt", row);
        }
    }
    std::optional<feeds::Quote> cached() const { return api->get_cached_quote_with_age(sym).first; }
};

TEST_CASE("R26-S1-P1-03 missing session uses the source instant in New York, not the poll instant") {
    const auto open = m4a::ny("2026-12-15", 9, 30);
    const auto now = m4a::ny("2026-12-15", 9, 40);
    for (const auto ts : {open - 1'000, open}) {
        CAPTURE(ts);
        QuoteRig h;
        h.f.clock.set_utc_ms(now);
        h.snapshot("100", ts);
        const auto q = h.api->get_quote(h.sym);
        CHECK(q.is_stale);
        CHECK(q.rth_session_ready == (ts == open));
        CHECK(q.extended_session == (ts == open ? feeds::ExtendedSession::None : feeds::ExtendedSession::Pre));
        m4a::Env e(BrokerType::ShioajiSim, now, false);
        e.mock->liveness_override = broker::QuoteLiveness{true, 0, true, {}};
        e.mock->full_quotes[h.sym] = q;
        const auto session = e.ctx->session();
        CHECK(engine::us_thin_rth_tradable(*e.ctx, q, session) == (ts == open));
        engine::GuardRequest req;
        req.symbol = h.sym;
        req.action = Action::Sell;
        req.quantity = Shares::of(1);
        req.order_type = storage::OrderKind::Mkt;
        if (ts == open) CHECK_NOTHROW(engine::check_order_guards(*e.ctx, req, e.settings, session));
        else CHECK_THROWS_AS(engine::check_order_guards(*e.ctx, req, e.settings, session), engine::GateBlocked);
    }
    for (const char* date : {"2026-07-15", "2026-12-15"}) {
        const auto close = m4a::ny(date, 16);
        FeedJson snap{{"open", "100"}, {"ts", close - 1}};
        CHECK(broker::us_snapshot_flags(snap, close).rth_session_ready);
        snap["ts"] = close;
        CHECK_FALSE(broker::us_snapshot_flags(snap, close).rth_session_ready);
        snap.erase("ts");
        CHECK_FALSE(broker::us_snapshot_flags(snap, now).rth_session_ready);
    }
}

TEST_CASE("R26-S1-P1-07 a slower poll cannot roll a thin print through a stop on either market") {
    for (const bool tw : {false, true}) for (const bool batch : {false, true}) {
        CAPTURE(tw);
        CAPTURE(batch);
        QuoteRig h(tw);
        const auto ts = h.now() - 70'000;
        h.snapshot("100", ts);
        auto first = h.api->get_quote(h.sym);
        REQUIRE(first.rth_session_ready);
        if (!tw) REQUIRE(first.is_stale);
        h.f.clock.advance_ms(16'000);
        h.snapshot("94", ts - 5'000);
        h.io->snapshot["buy_price"] = "93";
        if (batch) h.api->prefetch_quotes({h.sym});
        const auto q = h.api->get_quote(h.sym);
        CHECK(h.io->polls >= 2);
        CHECK(q.price == px("100"));
        CHECK(q.ts_utc_ms == ts);
        CHECK(q.rth_session_ready);
        CHECK_FALSE(q.display_only);
        if (!tw) CHECK(q.is_stale);
        const auto [cached, age] = h.api->get_cached_quote_with_age(h.sym);
        REQUIRE(cached);
        CHECK(cached->price == px("100"));
        CHECK(cached->ts_utc_ms == ts);
        CHECK(age == 16'000);
        CHECK_FALSE(h.api->snapshot_book_hint(h.sym));
        CHECK(h.f.md.cached_raw_quote_no_override(h.sym).price != px("94"));
        first.is_stale = true;
        CHECK(broker::newer_rth_quote(&first, ts - 1, h.now(), tw));
        CHECK_FALSE(broker::newer_rth_quote(&first, ts, h.now(), tw));
        CHECK_FALSE(broker::healthy_rth_today(&first, h.now(), tw));
        h.snapshot("101", h.now());
        CHECK(h.api->get_quote(h.sym).price == px("101"));
    }
}

TEST_CASE("R27-S1-P1-03 a cold halt fences delayed sources and clears candidates without a cached quote") {
    for (const std::string scope : {"symbol", "market"}) for (const bool full : {false, true}) {
        CAPTURE(scope);
        CAPTURE(full);
        QuoteRig h;
        h.halt(scope, true, full);
        h.f.clock.advance_ms(100);
        const auto during = h.now();
        h.tick("90", during);
        h.snapshot("90", during);
        const auto verify = h.api->verify_live_snapshot_quote(h.sym);
        REQUIRE(verify);
        CHECK(verify->is_halted);
        CHECK_FALSE(verify->rth_session_ready);
        CHECK_FALSE(h.cached());
        h.f.clock.advance_ms(1'000);
        h.halt(scope, false, full);
        h.tick("100", during);
        CHECK_FALSE(h.cached());
        CHECK_FALSE(h.api->verify_live_snapshot_quote(h.sym));
        h.tick("89", h.now());
        CHECK_FALSE(h.cached());
        h.f.clock.advance_ms(1);
        h.tick("88", h.now());
        const auto good = h.cached();
        REQUIRE(good);
        CHECK(good->rth_session_ready);
        CHECK(good->price == px("88"));
    }
}

TEST_CASE("R27-S1-P1-03 candidates from before a halt cannot corroborate the first resumed snapshot") {
    for (const std::string scope : {"symbol", "market"}) {
        QuoteRig h;
        h.tick("90", h.now());
        REQUIRE_FALSE(h.cached());
        h.halt(scope, true, false);
        h.f.clock.advance_ms(100);
        h.halt(scope, false, false);
        h.snapshot("89", h.now());
        CHECK_FALSE(h.api->get_quote(h.sym).rth_session_ready);
        CHECK_FALSE(h.cached());
        h.f.clock.advance_ms(1);
        h.snapshot("88", h.now());
        CHECK(h.api->get_quote(h.sym).rth_session_ready);
    }
}

TEST_CASE("R26-S1-P2-01 an independent reference wins even when the derived price is within eight percent") {
    QuoteRig h;
    h.tick("99", h.now(), {{"_snap_reference", "100"}, {"price_chg", "7"}});
    const auto q = h.cached();
    REQUIRE(q);
    REQUIRE(q->rth_session_ready);
    CHECK(q->price == px("99"));
    CHECK(q->prev_close == px("100"));
}
}  // TEST_SUITE
}  // namespace wave28
