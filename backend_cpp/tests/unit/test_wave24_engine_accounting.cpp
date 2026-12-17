#include "native_order_book.hpp"
#include "m4b_support.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/comp_queue.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/etf/etf_nav.hpp"
#include "engine/etf/etf_plan.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/etf/etf_trade.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_updates.hpp"
#include "engine/reservations.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/tw_schedule.hpp"
#include "engine/us_fee_timeline.hpp"
#include "engine/working_evidence.hpp"
#include "notify/telegram_notifier.hpp"
#include "storage/idempotency.hpp"

#include <algorithm>
#include <chrono>
#include <thread>

namespace {
using m4a::ratio;
using m4a::tpe;
using storage::LegType;
using storage::OrderRecord;
using storage::TifType;
using engine::Json;
namespace etf = engine::etf;

engine::EngineDeps dependencies(m4a::Env& e) {
    engine::EngineDeps d;
    d.account = e.ctx->account();
    d.ledger = e.ledger.get();
    d.clock = &e.clock;
    d.broker = e.broker;
    d.calendar = &e.cal;
    d.calendar_rw = &e.cal;
    d.settings = [&] { return e.settings; };
    d.marker_dir = e.dir.path();
    return d;
}

struct Us : Book {
    Us() {
        settings.monthly_fee_cap_usd = money("1000");
        settings.fee_rate_pct = ratio("0.08");
        settings.overflow_fee_rate_pct = ratio("1");
        settings.buy_cash_buffer_pct = {};
        settings.strict_live_balance_check = false;
    }
};

struct Tw : Book {
    Tw() : Book(BrokerType::PaperTw) {
        clock.set_utc_ms(tpe("2026-12-15", 8, 45));
        set_cash(money("1000000"));
        settings.buy_cash_buffer_pct = {};
        settings.strict_live_balance_check = false;
        mock->limits = {px("90"), px("110")};
        mock->refs["2317"] = px("100");
        m4b::set_quote(*this, "2317", "100");
    }
};

void fill(Book& e, const OrderRecord& order, int qty, const char* price, std::optional<Money> fee = {}) {
    const auto st = order.quantity == Shares::of(qty) ? TradeStatus::Filled : TradeStatus::PartiallyFilled;
    (void)engine::process_single_order_update(*e.ctx, e.echo(order, st, qty, price), fee);
    REQUIRE(e.current(order).filled_quantity == Shares::of(qty));
}

OrderRecord downstream_buy(Book& e, OrderRecord draft, const std::string& id, const std::string& symbol) {
    draft.id = id;
    draft.broker_order_id = "BRK-" + id;
    draft.quantity = Shares::of(5);
    draft.symbol = symbol;
    draft.created_at = e.ctx->now_iso();
    draft.updated_at = draft.created_at;
    e.ledger->save_order(draft);
    return draft;
}

void mark_price(Book& e, const OrderRecord& a) {
    auto req = e.review(a);
    req.fill_price = px("99");
    req.filled_quantity = a.quantity;
    req.idempotency_key = "wave24-manual-price";
    REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
}

storage::CustomEtf basket(m4a::Env& e, const std::string& first = "NVDA", const std::string& second = "AVGO") {
    storage::CustomEtf b;
    b.id = "wave24-basket";
    b.broker_mode = e.ctx->account();
    b.ticker = "WAVE24";
    b.name = "Wave 24";
    for (const auto& sym : {first, second}) {
        storage::EtfConstituent c;
        c.symbol = sym;
        c.target_weight_pct = ratio("50");
        b.constituents.push_back(c);
        b.base_prices[sym] = px("100");
    }
    return e.ledger->save_custom_etf(b, e.ctx->now_iso());
}

TEST_SUITE("wave24_engine_accounting") {

TEST_CASE("P1-02 Kill and manual RetryCancel reach the broker with a partial fill under price review") {
    for (const bool kill : {false, true}) {
        CAPTURE(kill);
        Book e;
        const auto o = e.add("review");
        fill(e, o, 3, "100");
        auto report = e.echo(o, TradeStatus::PartiallyFilled, 3, "101");
        report.price_conflict = true;
        (void)engine::process_single_order_update(*e.ctx, report);
        REQUIRE(e.current(o).status == OrderStatus::NeedsReview);
        e.mock->statuses[o.broker_order_id] = report;
        if (kill) {
            const auto result = engine::engage_kill_switch(*e.ctx, "test").at("sweep");
            CHECK(result.at("cancel_pending") == 1);
            CHECK(result.at("failed") == 0);
        } else {
            const auto result = engine::resolve_review_order(*e.ctx, e.review(o, engine::ReviewAction::RetryCancel));
            CHECK(result.at("cancel_dispatched") == true);
        }
        CHECK(e.mock->cancel_calls == 1);
        CHECK(e.mock->last_cancel_id == o.broker_order_id);
        CHECK(e.current(o).status == OrderStatus::NeedsReview);
        CHECK(e.current(o).tentative_fill_price);
        CHECK(e.ledger->get_kv("deals_gross_pending:" + o.id));
        CHECK(e.current(o).filled_quantity == Shares::of(3));
        CHECK(e.ledger->list_order_fills(o.id).size() == 1);
    }
}

TEST_CASE("P1-02 an unsent cancellation cannot be reported as pending") {
    Book e;
    const auto o = e.add("live");
    e.mock->cancel_dispatch_override = CancelDispatchState::Unsent;
    const auto result = engine::emergency_cancel_all_open_orders(*e.ctx, "stop");
    CHECK(e.mock->cancel_calls == 1);
    CHECK(result.at("failed") == 1);
    CHECK(result.at("cancel_pending") == 0);
    const auto& detail = result.at("failed_details").at(0);
    CHECK(detail.at("order_id") == o.broker_order_id);
    CHECK(detail.at("cancel_dispatch_state") == "unsent");
    CHECK_FALSE(detail.at("error").get<std::string>().empty());
}

TEST_CASE("D02-P2-1 an identified live order can be cancelled and retried without hiding quarantine") {
    for (const int kind : {0, 1, 2}) {
        CAPTURE(kind);
        Book e;
        auto o = e.add("review", 10, "100", OrderStatus::NeedsReview);
        o.user_cancel_requested = true;
        if (kind == 0) e.ledger->set_kv("evidence_pending:" + o.id, "pending", e.ctx->now_iso());
        if (kind == 1) o.last_fractional_qty = ratio("0.5");
        if (kind == 2) o.manual_fill_reversed = true;
        e.ledger->save_order(o);
        (void)engine::request_cancel_order(*e.ctx, o.id, "cancel");
        REQUIRE(e.mock->cancel_calls == 1);
        REQUIRE(e.current(o).status == OrderStatus::NeedsReview);
        e.clock.advance_ms(40000);
        (void)engine::retry_stuck_cancels(*e.ctx, {{o.broker_order_id, e.echo(o, TradeStatus::Submitted)}});
        CHECK(e.mock->cancel_calls == 2);
        CHECK(e.current(o).status == OrderStatus::NeedsReview);
        if (kind == 0) CHECK(e.ledger->get_kv("evidence_pending:" + o.id));
        if (kind == 1) CHECK(e.current(o).last_fractional_qty == ratio("0.5"));
        if (kind == 2) CHECK(e.current(o).manual_fill_reversed);
    }
}

TEST_CASE("P1-03 zero execution cancellation conflict heals on affirmative working evidence alone") {
    for (const int source : {0, 1, 2}) {
        CAPTURE(source);
        Book e;
        auto o = e.add("zero");
        if (source == 1) {
            BrokerCancelOutcome co;
            co.evidence_conflict = true;
            o.user_cancel_requested = true;
            std::vector<engine::EngineEvent> events;
            CHECK(engine::record_cancel_evidence(*e.ctx, o, co, events));
        } else {
            auto u = e.echo(o, TradeStatus::Submitted);
            u.cancel_evidence_conflict = true;
            (void)engine::process_single_order_update(*e.ctx, u);
        }
        REQUIRE(e.current(o).status == OrderStatus::NeedsReview);
        CHECK_FALSE(e.current(o).tentative_fill_price);
        CHECK_FALSE(e.ledger->get_kv("price_conflict:" + o.id));
        CHECK_FALSE(e.ledger->get_kv("deals_gross_pending:" + o.id));
        if (source == 2) {
            auto stale = e.current(o);
            stale.tentative_fill_price = true;
            e.ledger->save_order(stale);
            e.ledger->set_kv("price_conflict:" + o.id, "cancel_evidence", e.ctx->now_iso());
            e.ledger->set_kv("deals_gross_pending:" + o.id, "1", e.ctx->now_iso());
            e.ledger->set_kv("unverified_cancel:" + o.id, "old", e.ctx->now_iso());
            e.reopen();
        }
        auto clean = e.echo(o, TradeStatus::Submitted);
        clean.unproven_working = true;
        (void)engine::process_single_order_update(*e.ctx, clean);
        CHECK(e.current(o).status == OrderStatus::NeedsReview);
        clean.unproven_working = false;
        (void)engine::process_single_order_update(*e.ctx, clean);
        CHECK(e.current(o).status == (source == 1 ? OrderStatus::CancelPending : OrderStatus::Submitted));
        CHECK_FALSE(e.current(o).tentative_fill_price);
        for (const auto* key : {"price_conflict:", "deals_gross_pending:", "evidence_pending:", "unverified_cancel:"})
            CHECK_FALSE(e.ledger->get_kv(key + o.id));
    }
}

TEST_CASE("P1-10 real TelegramNotifier accepts async partial, complete and late recovery once each") {
    Book e;
    auto http = std::make_shared<m3test::MockHttp>();
    http->on("sendMessage", 200, R"({"ok":true,"result":{"message_id":1}})");
    notify::NotifierOptions opts;
    opts.min_send_interval = std::chrono::milliseconds(0);
    notify::TelegramNotifier notifier(http, [] { return notify::TelegramCredentials{"offline", "test"}; }, opts);
    auto d = dependencies(e);
    d.on_notify = [&](const auto& evs) { notifier.enqueue_events(evs, e.settings.broker_type, "test"); };
    engine::EngineContext wired(std::move(d));
    wired.set_recovery_complete(true);
    const auto o = e.add("notify");
    const auto late = e.add("late", 1, "110", OrderStatus::Submitted, Action::Buy, "deleted-bot");
    const auto check = [&](const auto& u, const char* kind) {
        const auto n = notifier.stats().enqueued;
        const auto ev = engine::process_single_order_update(wired, u);
        REQUIRE(ev);
        CHECK(ev->type == kind);
        CHECK(ev->payload.at("_notified") == true);
        CHECK(notifier.stats().enqueued == n + 1);
        CHECK(notifier.enqueue_events({*ev}, wired.account(), "test") == 0);
    };
    check(e.echo(o, TradeStatus::PartiallyFilled, 5, "100"), "order_partial_filled");
    check(e.echo(o, TradeStatus::Filled, 10, "100"), "order_filled");
    check(e.echo(late, TradeStatus::Filled, 1, "100"), "late_fill_recovered");
    for (int i = 0; i < 200 && notifier.stats().sent < 3; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(notifier.stats().sent == 3);
    CHECK(http->count("sendMessage") == 3);
}

TEST_CASE("P1-06 an emergency sale retires only a safe resume, and a repeated buy stays blocked") {
    for (const bool cancel : {false, true}) {
        Book e(BrokerType::Paper);
        auto b = basket(e);
        e.mock->quotes["AVGO"] = px("100");
        auto& c = b.constituents.front();
        c.shares = Shares::of(10);
        c.avg_cost = px("90");
        c.total_cost_basis = money("900");
        c.pure_cost = c.total_cost_basis;
        e.ledger->save_custom_etf(b, e.ctx->now_iso());
        const auto marker = "etf_resume:" + b.id;
        e.ledger->set_kv(marker, "old-basket", e.ctx->now_iso());
        etf::TradeRequest buy;
        buy.budget = money("1000");
        CHECK_THROWS_AS(etf::trade_custom_etf(*e.ctx, *e.gw, b.id, buy), engine::ConflictError);
        etf::TradeRequest sell;
        sell.action = storage::EtfTradeAction::Sell;
        sell.sell_ratio_pct = ratio("100");
        sell.idempotency_key = "emergency-wave24";
        auto child = e.add("child", 5, "100", OrderStatus::Unknown, Action::Buy, b.id);
        child.leg_type = LegType::CustomEtf;
        for (const auto st : {OrderStatus::Unknown, OrderStatus::NeedsReview, OrderStatus::CancelPending, OrderStatus::PendingSubmit}) {
            child.status = st;
            e.ledger->save_order(child);
            CHECK_THROWS_AS(etf::trade_custom_etf(*e.ctx, *e.gw, b.id, sell), engine::ConflictError);
            CHECK_THROWS_AS(etf::cancel_custom_etf_compensations(*e.ctx, b.id), engine::ConflictError);
            CHECK(e.ledger->get_kv(marker) == "old-basket");
            CHECK(e.mock->place_calls == 0);
        }
        child.status = cancel ? OrderStatus::Cancelled : OrderStatus::Submitted;
        e.ledger->save_order(child);
        if (cancel) {
            CHECK(etf::cancel_custom_etf_compensations(*e.ctx, b.id).at("cancelled") == 1);
            CHECK(etf::cancel_custom_etf_compensations(*e.ctx, b.id).at("cancelled") == 0);
        } else {
            const auto receipt = etf::trade_custom_etf(*e.ctx, *e.gw, b.id, sell);
            CHECK(receipt.at("unknown_count") == 0);
            REQUIRE(e.mock->placed.size() == 1);
            CHECK(e.mock->placed.front().action == Action::Sell);
            CHECK(e.mock->placed.front().quantity == Shares::of(10));
        }
        CHECK_FALSE(e.ledger->get_kv(marker));
        CHECK(etf::resume_pending_baskets(*e.ctx, *e.gw) == 0);
    }
}

TEST_CASE("P1-06 blocked background resumes retain the failure cache and do not rewrite the cursor") {
    Us e;
    const auto b = basket(e);
    m4b::set_quote(e, "NVDA", "100");
    m4b::set_quote(e, "AVGO", "100");
    etf::TradeRequest req;
    req.budget = money("10000");
    req.idempotency_key = "wave24-cursor";
    e.mock->on_place = [&](const auto&) { if (e.mock->place_calls == 1) e.mock->healthy = false; };
    (void)etf::trade_custom_etf(*e.ctx, *e.gw, b.id, req);
    REQUIRE(e.mock->place_calls == 1);
    const auto marker = "etf_resume:" + b.id;
    REQUIRE(e.ledger->get_kv(marker) == req.idempotency_key);
    e.mock->healthy = true;
    e.mock->on_place = {};
    const auto key = storage::idempotency_kv_key(req.idempotency_key);
    const auto before = e.ledger->get_kv_with_updated_at(key);
    REQUIRE(before);
    e.set_cash(money("1"));
    const auto until = e.ctx->mono_ms() + 10000;
    e.ctx->balance().fail_until_mono_ms = until;
    const auto calls = e.mock->balance_calls;
    for (int i = 0; i < 2; ++i) {
        e.clock.advance_ms(500);
        CHECK(etf::resume_pending_baskets(*e.ctx, *e.gw) == 0);
        CHECK(e.ledger->get_kv_with_updated_at(key) == before);
        CHECK(e.ledger->get_kv(marker) == req.idempotency_key);
        CHECK(e.ctx->balance().fail_until_mono_ms == until);
        CHECK(e.mock->balance_calls == calls);
    }
    e.set_cash(money("50000"));
    e.clock.advance_ms(11000);
    m4b::set_quote(e, "NVDA", "100");
    m4b::set_quote(e, "AVGO", "100");
    CHECK(etf::resume_pending_baskets(*e.ctx, *e.gw) == 1);
    CHECK_FALSE(e.ledger->get_kv(marker));
    CHECK(e.mock->place_calls == 2);
}

TEST_CASE("Offline paper NAV accepts only the catalog fallback, without relaxing live valuation") {
    m4a::Env e(BrokerType::Paper, ny("2026-12-15", 10, 0), true);
    feeds::MarketDataProvider offline(feeds::MdpOptions{core::Market::US, 60'000, false, true}, e.http, e.clock, e.cal);
    auto d = dependencies(e);
    d.market_data = &offline;
    d.broker = std::make_shared<broker::PaperBroker>(broker::PaperOptions{}, offline, e.clock, e.cal);
    engine::EngineContext paper(std::move(d));
    auto q = paper.broker().get_quote("NVDA");
    REQUIRE(q.source == feeds::QuoteSource::Snapshot);
    CHECK(etf::usable_nav_quote(paper, q));
    Book live;
    CHECK_FALSE(etf::usable_nav_quote(*live.ctx, q));
    q.source = feeds::QuoteSource::Yahoo;
    q.is_stale = true;
    CHECK_FALSE(etf::usable_nav_quote(paper, q));
    q.source = feeds::QuoteSource::Snapshot;
    q.is_halted = true;
    CHECK_FALSE(etf::usable_nav_quote(paper, q));
}

TEST_CASE("D04-P2-1 real PaperBroker resting ATC limits confirm both children and replay") {
    m4a::Env e(BrokerType::Paper, ny("2026-12-15", 10, 0), true);
    e.md->set_override("NVDA", px("100"));
    e.md->set_override("AVGO", px("100"));
    e.set_cash(money("100000"));
    const auto b = basket(e);
    etf::TradeRequest req;
    req.tif = TifType::Atc;
    req.budget = money("20000");
    req.idempotency_key = "wave24-paper";
    const auto result = etf::trade_custom_etf(*e.ctx, *e.gw, b.id, req);
    CHECK(result.at("unknown_count") == 0);
    CHECK(result.at("submitted_count") == 2);
    const auto rows = e.ledger->list_open_orders();
    REQUIRE(rows.size() == 2);
    for (const auto& row : rows) {
        CHECK(etf::confirmed_basket_leg(*e.ctx, row));
        CHECK(e.ledger->get_kv("etf_working:" + row.id));
    }
    CHECK(etf::trade_custom_etf(*e.ctx, *e.gw, b.id, req).at("idempotent_replay") == true);
    CHECK(e.ledger->list_open_orders().size() == 2);
}

TEST_CASE("P1-07 zero-fill broker or manual cancellation cannot finance a rebalance buy") {
    for (int scenario = 0; scenario < 5; ++scenario) {
        CAPTURE(scenario);
        Book e(BrokerType::Paper);
        const auto b = basket(e);
        storage::QueuedCompensationOrder c;
        c.id = "comp-sell";
        c.bot_id = b.id;
        c.source = storage::CompSource::CustomEtf;
        c.leg_type = LegType::CustomEtf;
        c.action = Action::Sell;
        c.symbol = "NVDA";
        c.quantity = Shares::of(10);
        c.original_trigger_price = px("100");
        c.etf_trade_action = storage::EtfTradeAction::Rebalance;
        c.etf_basket_id = "rebalance";
        c.status = scenario == 3 ? CompStatus::Processing : CompStatus::Failed;
        c.wait_code = "unknown_reconcile";
        e.ledger->save_compensation_order(c, e.ctx->now_iso());
        auto sibling = c;
        sibling.id = "comp-buy";
        sibling.action = Action::Buy;
        sibling.symbol = "AVGO";
        sibling.status = CompStatus::Queued;
        sibling.wait_code = "basket_reconcile";
        e.ledger->save_compensation_order(sibling, e.ctx->now_iso());
        auto o = e.add("sell", 10, "100", OrderStatus::Cancelled, Action::Sell, b.id);
        o.leg_type = LegType::CustomEtf;
        o.comp_id = c.id;
        if (scenario == 1) o.status = OrderStatus::Expired;
        if (scenario == 2) o.status = OrderStatus::NeedsReview;
        if (scenario == 4) {
            o.status = OrderStatus::CancelPending;
            o.user_cancel_requested = true;
        }
        e.ledger->save_order(o);
        if (scenario == 2) {
            const auto req = e.review(o, engine::ReviewAction::MarkCancelled);
            CHECK(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
            CHECK(e.current(o).user_cancel_requested);
        } else if (scenario == 3) {
            CHECK_FALSE(engine::finalize_with_existing_order(*e.ctx, c, o));
        } else {
            const auto events = engine::reconcile_unknown_comps(*e.ctx);
            REQUIRE(events.size() == 1);
            CHECK(events.front().payload.at("action") == "confirmed_cancelled");
        }
        const auto done = e.ledger->get_compensation_order(c.id).value();
        if (scenario == 4) CHECK(e.current(o).status == OrderStatus::CancelPending);
        CHECK(done.status == (scenario == 2 || scenario == 4 ? CompStatus::CancelledUser : CompStatus::ExpiredUnfilled));
        CHECK(done.wait_code == "reconciled");
        CHECK_FALSE(e.ledger->get_compensation_order(c.id + "-rem"));
        CHECK(e.ledger->get_compensation_order(sibling.id)->status == done.status);
        CHECK(engine::reconcile_unknown_comps(*e.ctx).empty());
        (void)etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
        CHECK(e.mock->place_calls == 0);
    }
}

TEST_CASE("P1-07 confirmed live or partially executed orders still reconcile") {
    for (const bool partial : {false, true}) {
        Book e;
        storage::QueuedCompensationOrder c;
        c.id = "comp-accepted";
        c.symbol = "NVDA";
        c.quantity = Shares::of(10);
        c.original_trigger_price = px("100");
        c.status = CompStatus::Failed;
        c.wait_code = "unknown_reconcile";
        e.ledger->save_compensation_order(c, e.ctx->now_iso());
        auto o = e.add("accepted");
        o.comp_id = c.id;
        e.ledger->save_order(o);
        if (partial) {
            fill(e, o, 3, "100");
            o = e.current(o);
            o.status = OrderStatus::Cancelled;
            e.ledger->save_order(o);
        }
        (void)engine::reconcile_unknown_comps(*e.ctx);
        CHECK(e.ledger->get_compensation_order(c.id)->status == CompStatus::Executed);
    }
}

TEST_CASE("R22-P1-04 a late historical buy reopens the actual cycle, never a settled successor") {
    for (const int mode : {0, 1, 2, 3}) {
        CAPTURE(mode);
        Book e;
        storage::BotConfig b;
        b.id = "wave24-bot";
        b.symbol = "NVDA";
        b.name = "Cycle";
        b.broker_mode = e.ctx->account();
        b.budget_usd = money("50000");
        b.status = BotStatus::Monitoring;
        b.auto_reset_cycle = true;
        b.skim_ratio_pct = ratio("70");
        b.reference_high = px("150");
        if (mode == 2) {
            const auto owner = basket(e);
            b.custom_etf_id = owner.id;
            b.etf_constituents = owner.constituents;
        }
        e.ledger->save_bot(b, e.ctx->now_iso());
        const auto initial = e.add("init", 10, "100", OrderStatus::Submitted, Action::Buy, b.id);
        fill(e, initial, 10, "100", Money{});
        auto late = e.add("late", 10, "120", OrderStatus::NeedsReview, Action::Buy, b.id);
        if (mode == 3) {
            late.cycle_count.reset();
            e.ledger->save_order(late);
        }
        const auto when = e.clock.now_utc_ms() + 1000;
        e.clock.advance_ms(2000);
        const auto sale = e.add("exit", 10, "130", OrderStatus::Submitted, Action::Sell, b.id);
        auto close = e.echo(sale, TradeStatus::Filled, 10, "130");
        close.deals.push_back({sale.quantity, px("130"), ratio("130"), "1", e.clock.now_utc_ms(), 0, Ratio::from_units(10)});
        close.deals_qty = sale.quantity;
        close.priced_filled_qty = Ratio::from_units(10);
        (void)engine::process_single_order_update(*e.ctx, close, Money{});
        REQUIRE(e.current(sale).filled_quantity == sale.quantity);
        REQUIRE_FALSE(e.ledger->get_kv("unverified_fill_time:" + sale.id));
        REQUIRE(e.ledger->get_bot(b.id)->cycle_count == 2);
        REQUIRE(e.current(sale).booked_realized_profit_usd == money("300"));
        if (mode == 1) {
            auto next = e.add("next", 1, "101", OrderStatus::Submitted, Action::Buy, b.id);
            next.cycle_count = 2;
            e.ledger->save_order(next);
            fill(e, next, 1, "101", Money{});
        }
        e.reopen();
        const auto cash = e.cash();
        engine::CaptureDeltas cap;
        cap.fill_created_at_override = format_iso_utc(when);
        cap.sync_report_qty = Shares::of(10);
        (void)engine::process_single_order_update(*e.ctx, e.echo(late, TradeStatus::Filled, 10, "120"), Money{}, &cap);
        e.reopen();
        const auto after = e.ledger->get_bot(b.id).value();
        CHECK(e.current(late).cycle_count == late.cycle_count);
        CHECK(e.current(sale).cycle_count == 1);
        if (mode == 1 || mode == 3) {
            CHECK(after.cycle_count == 2);
            CHECK(after.total_shares == Shares::of(mode == 1 ? 1 : 0));
            CHECK(after.total_cost_basis == (mode == 1 ? money("101") : Money{}));
            CHECK(e.current(late).status == OrderStatus::NeedsReview);
            CHECK(e.ledger->list_order_fills(late.id).empty());
            CHECK(e.current(sale).booked_realized_profit_usd == money("300"));
            CHECK(e.cash() == cash);
            continue;
        }
        REQUIRE(e.current(late).status == OrderStatus::Filled);
        CHECK(after.cycle_count == 1);
        CHECK(after.reference_high == px("150"));
        CHECK(after.total_shares == Shares::of(10));
        CHECK(after.total_cost_basis == money("1100"));
        CHECK(after.realized_profit_usd == money("200"));
        CHECK(after.skimmed_profit_usd == money("140"));
        CHECK(e.current(sale).booked_realized_profit_usd == money("200"));
        CHECK(e.current(sale).booked_skimmed_profit_usd == money("140"));
        CHECK(e.ctx->pools().skimmed_cash_pool_usd == money("140"));
        CHECK(e.cash() == money("48960"));
        if (mode == 2) {
            CHECK(after.etf_constituents.front().pure_cost == money("1100"));
            CHECK(after.etf_constituents.front().avg_cost == px("110"));
        } else {
            CHECK(after.pure_cost == money("1100"));
            CHECK(after.avg_cost == px("110"));
        }
    }
}

TEST_CASE("R22-P1-05 a new fill uses its booked two percent on reversal across restarts") {
    for (const int missing : {0, 1, 2}) {
        CAPTURE(missing);
        Us e;
        const auto a = e.add("source");
        (void)engine::process_single_order_update(*e.ctx, e.echo(a, TradeStatus::Filled, 10, "100", true));
        const auto before = e.cash();
        const auto source_rates = e.ledger->get_kv("order_us_fee_settings:" + a.id);
        REQUIRE(source_rates);
        e.clock.advance_ms(1000);
        mark_price(e, a);
        e.settings.overflow_fee_rate_pct = ratio("2");
        e.clock.advance_ms(1000);
        const auto b = downstream_buy(e, a, "downstream", "AAPL");
        fill(e, b, 5, "100");
        REQUIRE(e.current(b).booked_fee_usd == money("9.81"));
        const auto key = "order_us_fee_settings:" + b.id;
        REQUIRE(e.ledger->get_kv(key));
        CHECK(e.ledger->get_kv(key) != source_rates);
        if (missing == 1) e.ledger->delete_kv(key);
        if (missing == 2) e.ledger->set_kv(key, "{}", e.ctx->now_iso());
        e.settings.overflow_fee_rate_pct = ratio("3");
        e.reopen();
        const auto rev = engine::review_revision(e.current(a));
        if (missing) {
            const auto cash = e.cash();
            CHECK_THROWS_AS(engine::reverse_manual_fill(*e.ctx, a.id, "", rev), engine::EngineError);
            CHECK(e.current(a).notional_usd == money("990"));
            CHECK(e.current(b).booked_fee_usd == money("9.81"));
            CHECK(e.cash() == cash);
        } else {
            REQUIRE(engine::reverse_manual_fill(*e.ctx, a.id, "", rev).at("ok") == true);
            e.reopen();
            CHECK(e.current(b).booked_fee_usd == money("10"));
            CHECK(e.ledger->list_order_fills(b.id).at(0).fee_usd == money("10"));
            CHECK(e.ledger->get_manual_position("AAPL")->total_cost_basis == money("510"));
            CHECK(e.cash() == before - money("510"));
            CHECK(e.ledger->get_kv("order_us_fee_settings:" + a.id) == source_rates);
        }
    }
}

TEST_CASE("R22-P1-05 restore old downstream and reprice new downstream at its own cap in one reversal") {
    Us e;
    e.settings.overflow_min_fee_usd = {};
    const auto a = e.add("source");
    (void)engine::process_single_order_update(*e.ctx, e.echo(a, TradeStatus::Filled, 10, "100", true));
    e.clock.advance_ms(1000);
    const auto old = downstream_buy(e, a, "old", "MSFT");
    fill(e, old, 5, "100");
    REQUIRE(e.current(old).booked_fee_usd == money("5"));
    const auto before = e.cash();
    e.clock.advance_ms(1000);
    mark_price(e, a);
    REQUIRE(e.current(old).booked_fee_usd == money("4.91"));
    e.settings.monthly_fee_cap_usd = money("1500");
    e.settings.overflow_fee_rate_pct = ratio("2");
    e.clock.advance_ms(1000);
    const auto next = downstream_buy(e, a, "new", "AAPL");
    fill(e, next, 5, "100");
    REQUIRE(e.current(next).booked_fee_usd == money("9.81"));
    e.settings.monthly_fee_cap_usd = money("3000");
    e.reopen();
    REQUIRE(engine::reverse_manual_fill(*e.ctx, a.id, "", engine::review_revision(e.current(a))).at("ok") == true);
    CHECK(e.current(old).booked_fee_usd == money("5"));
    CHECK(e.current(next).booked_fee_usd == money("10"));
    CHECK(e.cash() == before - money("510"));
}

TEST_CASE("R22-P2-03 a cost-only related sale requires unchanged order and execution records") {
    for (int mutation : {0, 1, 2}) {
        CAPTURE(mutation);
        Us e;
        e.settings.monthly_fee_cap_usd = money("100000");
        const auto a = e.add("source");
        (void)engine::process_single_order_update(*e.ctx, e.echo(a, TradeStatus::Filled, 10, "100", true));
        const auto sale = e.add("sale", 5, "130", OrderStatus::Submitted, Action::Sell);
        fill(e, sale, 5, "130");
        const auto original = e.current(sale).booked_realized_profit_usd;
        e.clock.advance_ms(1000);
        mark_price(e, a);
        const auto edited = e.current(sale).booked_realized_profit_usd;
        REQUIRE(edited != original);
        const auto cash = e.cash();
        const auto rev = engine::review_revision(e.current(a));
        if (mutation == 1) {
            auto row = e.current(sale);
            row.note += " changed";
            e.ledger->save_order(row);
        } else if (mutation == 2) {
            e.ledger->db().prepare("UPDATE order_fills SET deal_seq='different' WHERE order_id=?")
                .bind_text(1, sale.id).run();
        }
        if (mutation) {
            CHECK_THROWS_AS(engine::reverse_manual_fill(*e.ctx, a.id, "", rev), engine::EngineError);
            CHECK(e.cash() == cash);
            CHECK(e.current(sale).booked_realized_profit_usd == edited);
        } else {
            REQUIRE(engine::reverse_manual_fill(*e.ctx, a.id, "", rev).at("ok") == true);
            CHECK(e.current(sale).booked_realized_profit_usd == original);
        }
    }
}

TEST_CASE("R22-P2-06 two interleaved orders cross the same cap, sufficient promo does not inflate") {
    Us e;
    e.settings.monthly_fee_cap_usd = money("40");
    const auto a = e.add("a", 2, "20");
    const auto b = e.add("b", 2, "20");
    CHECK(engine::buy_reservations(*e.ctx, e.settings).all == money("80.44"));
    e.settings.monthly_fee_cap_usd = money("80");
    CHECK(engine::buy_reservations(*e.ctx, e.settings).all == money("80.06"));
    e.settings.monthly_fee_cap_usd = money("40");
    const auto cash = e.cash();
    for (int n : {1, 2}) {
        e.clock.advance_ms(1000);
        fill(e, a, n, "20");
        e.clock.advance_ms(1000);
        fill(e, b, n, "20");
    }
    CHECK(cash - e.cash() == money("80.44"));
}

TEST_CASE("D06-P2-1 corrupt transferred T0 locks block reads and writes without replacing evidence") {
    Tw e;
    const std::string key = "manual_t0_transferred_locks";
    const engine::T0Owner owner{{}, true, {}, "2317"};
    for (const std::string raw : {"", "{", "[]", R"({"date":"2026-12-15"})",
            R"({"date":"2026-12-15","by_symbol":{"2317":1,"2330":-1}})",
            R"({"date":"2026-12-15","by_symbol":{"2317":"10"}})"}) {
        e.ledger->set_kv(key, raw, e.ctx->now_iso());
        CHECK_THROWS_AS(engine::t0_locked(*e.ctx, owner), engine::EngineError);
        CHECK_THROWS_AS(engine::record_manual_t0_transfer_lock(*e.ctx, "2317", Shares::of(1)), engine::EngineError);
        CHECK(e.ledger->get_kv(key) == raw);
    }
    e.ledger->delete_kv(key);
    engine::record_manual_t0_transfer_lock(*e.ctx, "2317", Shares::of(4));
    engine::record_manual_t0_transfer_lock(*e.ctx, "2317", Shares::of(2));
    CHECK(engine::t0_locked(*e.ctx, owner) == Shares::of(6));
    e.clock.advance_ms(kMsPerDay);
    CHECK(engine::t0_locked(*e.ctx, owner) == Shares{});
}

TEST_CASE("R22-P2-09 TW rebalance uses settlement cost independent of US promotional rates") {
    Tw e;
    e.clock.set_utc_ms(tpe("2026-12-15", 10, 0));
    m4b::set_quote(e, "2317", "100");
    m4b::set_quote(e, "2330", "100");
    auto b = basket(e, "2317", "2330");
    b.constituents.back().shares = Shares::of(2004);
    etf::TradeRequest req;
    req.action = storage::EtfTradeAction::Rebalance;
    req.tif = TifType::Ioc;
    req.slippage_limit_pct = Ratio{};
    for (const auto* rate : {"0.08", "1"}) {
        e.settings.fee_rate_pct = ratio(rate);
        const auto plan = etf::plan_custom_etf_legs(*e.ctx, b, req, nullptr, false, true);
        const auto leg = std::find_if(plan.legs.begin(), plan.legs.end(), [](const auto& l) { return l.action == "BUY"; });
        REQUIRE(leg != plan.legs.end());
        CHECK(leg->planned_shares == Shares::of(1000));
        CHECK(plan.total_buy_reserve <= money("100200"));
        CHECK(plan.total_buy_reserve > money("100000"));
    }
    b.constituents.back().shares = Shares::of(2002);
    const auto plan = etf::plan_custom_etf_legs(*e.ctx, b, req, nullptr, false, true);
    CHECK(plan.total_buy_reserve == Money{});
}

TEST_CASE("R22-P2-11 TW manual bot sells wait for 09:00 without an explicit floor") {
    Tw e;
    storage::QueuedCompensationOrder item;
    item.source = storage::CompSource::Bot;
    item.leg_type = LegType::ManualBot;
    item.order_type = storage::OrderKind::Lmt;
    item.action = Action::Sell;
    item.tif = TifType::Rod;
    item.target_et_date = "2026-12-15";
    item.original_trigger_price = px("100");
    CHECK_FALSE(engine::tw_preopen_eligible(item));
    CHECK(engine::tw_comp_open_time(item) == "09:00");
    CHECK(engine::scheduled_open(item, true, e.ctx->now_ms(), "") == "今日 09:00");
    item.min_sell_floor_price = px("99");
    CHECK(engine::tw_preopen_eligible(item));
    CHECK(engine::scheduled_open(item, true, e.ctx->now_ms(), "") == "今日 08:30");
    item.tif = TifType::Ioc;
    CHECK_FALSE(engine::tw_preopen_eligible(item));
    CHECK(engine::tw_comp_open_time(item) == "09:00");
}

}  // TEST_SUITE
}  // namespace
