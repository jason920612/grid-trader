// M4-A recovery / close-out / review scenarios: a crash between the durable PendingSubmit pre-write and the broker's
// answer (startup recovery binds or locks it, the gateway stays closed until then), 120 s post-close auto-expiry vs
// an order that vanished from a healthy broker list (needs_review, never cancelled / deleted), cross-day rollover,
// cancel timeouts (CancelPending + retry, reservation kept), operator review resolution (mark_cancelled,
// mark_filled, retry_cancel = NeedsReview -> CancelPending, adopt_broker_order) and the REAL ShioajiTWBroker against
// fake_sidecar.py (place timeout -> Unknown, exactly one request, Inactive kept reserved).
#include "m4a_support.hpp"

#include "broker/shioaji_tw.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/recovery.hpp"
#include "engine/reservations.hpp"
#include "engine/review_resolution.hpp"
#include "m3_env.hpp"

#include <thread>

using namespace m4a;
using engine::BlockCode;
using engine::SubmitKind;
using core::Action;
using core::OrderStatus;

namespace {

struct Crash : std::runtime_error {
    Crash() : std::runtime_error("process killed") {}
};

std::string crash_after_prewrite(Env& e, storage::OrderRecord o) {
    e.ctx->before_place_hook = [](const storage::OrderRecord&) { throw Crash(); };
    o.id = "ord-crash1";
    CHECK_THROWS_AS(submit(e, o), Crash);
    e.ctx->before_place_hook = nullptr;
    return o.id;
}

broker::BrokerTradeStatus trade(const std::string& id, const char* sym, Action a, std::int64_t qty, std::int64_t filled,
                                broker::TradeStatus st, const char* limit, const char* avg) {
    broker::BrokerTradeStatus t;
    t.broker_order_id = id;
    t.symbol = sym;
    t.action = a;
    t.has_action = true;
    t.status = st;
    t.order_qty = Shares::of(qty);
    t.filled_qty = Shares::of(filled);
    t.limit_price = px(limit);
    if (avg != nullptr) t.avg_fill_price = px(avg);
    return t;
}

}  // namespace

TEST_SUITE("m4a.recovery") {
    TEST_CASE("crash after the PendingSubmit pre-write: gateway closed until recovery; unresolved -> Unknown, locked") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        e.mock->quotes["SMH"] = px("100");
        e.set_cash(money("10000"));
        const std::string id = crash_after_prewrite(e, draft("SMH", Action::Buy, 10, "100"));
        CHECK(e.ledger->get_order_by_id(id)->status == OrderStatus::PendingSubmit);
        CHECK(e.mock->place_calls == 0);
        e.rebuild();  // restart
        e.ctx->set_recovery_complete(false);
        CHECK(submit(e, draft("SMH", Action::Buy, 1, "100")).block_code == BlockCode::RecoveryPending);
        const auto rep = engine::run_startup_recovery(*e.ctx);
        CHECK(rep.pending_found == 1);
        CHECK(rep.pending_to_unknown == 1);
        CHECK(e.ledger->get_order_by_id(id)->status == OrderStatus::Unknown);
        CHECK(e.notified_type("order_unknown"));
        CHECK(engine::buy_reservations(*e.ctx, e.settings).unconfirmed == money("1000.80"));  // still reserved
        CHECK(e.ctx->recovery_complete());
        CHECK(e.mock->place_calls == 0);  // never re-sent
        CHECK(submit(e, draft("SMH", Action::Buy, 1, "100")).kind == SubmitKind::Submitted);
        // the operator resolves it: confirmed never sent
        engine::ReviewRequest rr;
        rr.order_id = id;
        rr.action = engine::ReviewAction::MarkCancelled;
        rr.idempotency_key = "review-key-01";
        CHECK(engine::resolve_review_order(*e.ctx, rr)["ok"] == true);
        CHECK(e.ledger->get_order_by_id(id)->status == OrderStatus::Cancelled);
        CHECK(engine::resolve_review_order(*e.ctx, rr)["idempotent_replay"] == true);
    }

    TEST_CASE("startup recovery binds an orphaned PendingSubmit row to the broker's order and settles its fill") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        e.mock->quotes["SMH"] = px("100");
        e.set_cash(money("10000"));
        const std::string id = crash_after_prewrite(e, draft("SMH", Action::Buy, 10, "100"));
        auto t = trade("BRK-77", "SMH", Action::Buy, 10, 10, broker::TradeStatus::Filled, "100", "99.9");
        t.order_datetime_ms = e.ctx->now_ms();
        e.mock->all_trades = {t};
        e.mock->statuses["BRK-77"] = t;
        e.rebuild();
        e.ctx->set_recovery_complete(false);
        const auto rep = engine::run_startup_recovery(*e.ctx);
        CHECK(rep.pending_bound == 1);
        const auto o = e.ledger->get_order_by_id(id);
        CHECK(o->broker_order_id == "BRK-77");
        CHECK(o->status == OrderStatus::Filled);
        CHECK(e.ledger->get_manual_position("SMH")->shares == Shares::of(10));
        CHECK(e.ctx->pools().broker_cash_usd == money("9000.20"));  // 999 + 0.80
    }

    TEST_CASE("120 s post-close auto-expiry vs a vanished order -> needs_review; review resolution actions") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        e.mock->quotes["SMH"] = px("100");
        e.set_cash(money("100000"));
        const auto a = submit(e, draft("SMH", Action::Buy, 10, "95"));
        const auto b = submit(e, draft("SMH", Action::Buy, 5, "94"));
        REQUIRE(a.kind == SubmitKind::Submitted);
        REQUIRE(b.kind == SubmitKind::Submitted);
        e.mock->set_status(a.order.broker_order_id, broker::TradeStatus::Submitted, 10, 0, std::nullopt, "SMH");
        // b is absent from every healthy poll: 3 polls over >= 120 s -> needs_review (never cancelled)
        for (int i = 0; i < 3; ++i) {
            (void)engine::sync_broker_orders(*e.ctx);
            e.clock.advance_ms(61'000);
        }
        (void)engine::sync_broker_orders(*e.ctx);
        CHECK(e.ledger->get_order_by_id(b.order.id)->status == OrderStatus::NeedsReview);
        CHECK(e.ledger->get_order_by_id(a.order.id)->status == OrderStatus::Submitted);
        CHECK(e.mock->cancel_calls == 0);
        // close + 60 s: grace not over yet; close + 121 s: the still-working DAY order expires locally
        e.clock.set_utc_ms(ny("2026-12-07", 16, 1));
        (void)engine::sync_broker_orders(*e.ctx);
        CHECK(e.ledger->get_order_by_id(a.order.id)->status == OrderStatus::Submitted);
        e.clock.set_utc_ms(ny("2026-12-07", 16, 2) + 1'000);
        (void)engine::sync_broker_orders(*e.ctx);
        CHECK(e.ledger->get_order_by_id(a.order.id)->status == OrderStatus::Expired);
        CHECK(e.saw("order_expired"));
        CHECK(e.ledger->get_order_by_id(b.order.id)->status == OrderStatus::NeedsReview);  // vanished: never expired
        // review: retry_cancel moves NeedsReview -> CancelPending (the order may still be live)
        e.mock->set_status(b.order.broker_order_id, broker::TradeStatus::Submitted, 5, 0, std::nullopt, "SMH");
        e.clock.set_utc_ms(ny("2026-12-07", 15));
        engine::ReviewRequest rc;
        rc.order_id = b.order.id;
        rc.action = engine::ReviewAction::RetryCancel;
        const auto rcr = engine::resolve_review_order(*e.ctx, rc);
        CHECK(e.mock->cancel_calls == 1);
        CHECK(e.ledger->get_order_by_id(b.order.id)->status == OrderStatus::CancelPending);
        CHECK(rcr["cancel_pending"] == true);
        e.mock->set_status(b.order.broker_order_id, broker::TradeStatus::Cancelled, 5, 0, std::nullopt, "SMH");
        (void)engine::sync_broker_orders(*e.ctx);
        CHECK(e.ledger->get_order_by_id(b.order.id)->status == OrderStatus::Cancelled);
        // M4-B Wave 2 (A1): expired Spot buy order `a` (without user cancel) rolls its intent to the next real trading
        // day and keeps ONLY `a`'s buy reservation; cancelled order `b` releases 100% of its reservation.
        const auto rolled = e.ledger->list_compensation_orders("queued");
        REQUIRE(rolled.size() == 1);
        CHECK(rolled[0].symbol == "SMH");
        CHECK(rolled[0].quantity == Shares::of(10));
        engine::ReservationExclusions ex;
        ex.comp_ids.insert(rolled[0].id);
        CHECK(engine::buy_reservations(*e.ctx, e.settings, ex).all == Money{});
    }

    TEST_CASE("cancel timeout keeps CancelPending + reservation and schedules a retry; mark_filled books exactly") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        e.mock->quotes["SMH"] = px("100");
        e.set_cash(money("100000"));
        const auto a = submit(e, draft("SMH", Action::Buy, 10, "95"));
        e.mock->set_status(a.order.broker_order_id, broker::TradeStatus::Submitted, 10, 0, std::nullopt, "SMH");
        e.mock->cancel_throws = true;
        const auto c = engine::request_cancel_order(*e.ctx, a.order.id, "測試撤單");
        CHECK(c.failed);
        const auto o = e.ledger->get_order_by_id(a.order.id);
        CHECK(o->status == OrderStatus::CancelPending);
        CHECK(o->next_cancel_retry_at.has_value());
        CHECK(o->last_cancel_error.value_or("").find("結果不明") != std::string::npos);
        CHECK(engine::buy_reservations(*e.ctx, e.settings).all == money("950.76"));
        // the order then turns out to be filled: the operator books the exact fill
        e.mock->statuses.clear();
        auto nr = *e.ledger->get_order_by_id(a.order.id);
        engine::ReviewRequest mf;
        mf.order_id = nr.id;
        mf.action = engine::ReviewAction::MarkFilled;
        mf.fill_price = px("200");  // fat finger: refused
        CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, mf), engine::EngineError);
        mf.fill_price = px("94.5");
        mf.filled_quantity = Shares::of(10);
        mf.fee = money("1.00");
        const auto res = engine::resolve_review_order(*e.ctx, mf);
        CHECK(res["ok"] == true);
        const auto f = e.ledger->get_order_by_id(nr.id);
        CHECK(f->status == OrderStatus::Filled);
        CHECK(f->manually_filled);
        CHECK(f->booked_fee_usd == money("1"));
        CHECK(f->manual_fill_snapshot_json.has_value());
        CHECK(e.ctx->pools().broker_cash_usd == money("99054"));  // 945 + 1.00 fee
    }

    TEST_CASE("cross-day rollover: a working order the broker no longer lists -> needs_review (locked)") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        e.mock->quotes["SMH"] = px("100");
        e.set_cash(money("100000"));
        const auto s = submit(e, draft("SMH", Action::Buy, 3, "90"));
        REQUIRE(s.kind == SubmitKind::Submitted);
        e.clock.set_utc_ms(ny("2026-12-08", 10));
        e.mock->statuses.clear();
        (void)engine::sync_broker_orders(*e.ctx);
        CHECK(e.ledger->get_order_by_id(s.order.id)->status == OrderStatus::NeedsReview);
        CHECK(engine::buy_reservations(*e.ctx, e.settings).unconfirmed == money("270.22"));
        CHECK(e.mock->cancel_calls == 0);
    }

    TEST_CASE("REAL ShioajiTWBroker + fake sidecar: place timeout -> Unknown, one request; Inactive stays reserved") {
        m3test::MockHttp http;
        core::SystemClock sys;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        broker::SessionPool pool;
        feeds::MarketDataProvider md{feeds::MdpOptions{core::Market::TW, 60'000, true, false}, http, sys, cal};
        auto sup = std::make_shared<broker::SidecarSupervisor>(m3test::sim_supervisor(400), sys);
        const auto hello = sup->start();
        REQUIRE_MESSAGE(hello.has_value(), (hello ? std::string() : hello.error()));
        auto tw = std::make_shared<broker::ShioajiTWBroker>(broker::ShioajiDeps{sup, md, board, sys, cal, pool},
                                                            broker::ShioajiCredentials{"FAKE-KEY", "FAKE-SECRET", "", "", "", true});
        REQUIRE(tw->connect().connected);
        const auto configure = [&](const char* mode) {
            broker::FeedJson p = broker::FeedJson::object();
            p["order_mode"] = mode;
            REQUIRE(sup->call("fake.configure", p).has_value());
        };
        const auto place_calls = [&] { return sup->call("fake.state", broker::FeedJson::object())->at("place_calls").get<std::int64_t>(); };
        Env e(core::BrokerType::ShioajiTwSim, tpe("2026-12-07", 10), false);
        e.broker = tw;
        e.mock = nullptr;
        e.rebuild();
        e.set_cash(money("100000000"));
        configure("timeout");
        const auto before = place_calls();
        const auto u = submit(e, draft("2330", Action::Buy, 1000, "2255", storage::OrderKind::Lmt, storage::TifType::Rod));
        CHECK(u.kind == SubmitKind::Unknown);
        CHECK(e.ledger->get_order_by_id(u.order.id)->status == OrderStatus::Unknown);
        std::this_thread::sleep_for(std::chrono::milliseconds(1'000));
        (void)engine::sync_broker_orders(*e.ctx);
        CHECK(place_calls() == before + 1);  // exactly one request; sync never re-sends
        CHECK(engine::buy_reservations(*e.ctx, e.settings).unconfirmed.is_positive());
        configure("inactive");
        const auto ina = submit(e, draft("2330", Action::Buy, 1000, "2250", storage::OrderKind::Lmt, storage::TifType::Rod));
        REQUIRE(ina.kind == SubmitKind::Submitted);
        (void)engine::sync_broker_orders(*e.ctx);
        CHECK(e.ledger->get_order_by_id(ina.order.id)->status == OrderStatus::Submitted);  // never reviewed / released
        tw->disconnect();
        sup->stop();
    }
}
