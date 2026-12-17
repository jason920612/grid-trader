#include "native_order_book.hpp"
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"
#include "engine/bot_eval_buy.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/etf/etf_rebase.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_updates.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/sync_slices.hpp"
#include "engine/tentative_price.hpp"
#include "storage/idempotency.hpp"

namespace {
using engine::Json;
using m4a::ratio;
using storage::LegType;
using storage::OrderRecord;
using storage::TifType;
using storage::EtfTradeAction;
namespace etf = engine::etf;

struct MarketBook : Book {
    explicit MarketBook(BrokerType account = BrokerType::ShioajiLive) : Book(account) {
        settings.strict_live_balance_check = false;
        settings.buy_cash_buffer_pct = {};
        if (ctx->profile().tw()) {
            clock.set_utc_ms(m4a::tpe("2026-12-15", 10, 0));
            mock->limits = {px("90"), px("110")};
            for (const auto* sym : {"2317", "2330"}) {
                mock->refs[sym] = px("100");
                m4b::set_quote(*this, sym, "100");
            }
        } else {
            m4b::set_quote(*this, "NVDA", "100");
            m4b::set_quote(*this, "AVGO", "100");
        }
        set_cash(money("1000000"));
    }

    storage::CustomEtf basket(bool overweight = false) {
        storage::CustomEtf b;
        b.id = "wave25";
        b.name = "Wave 25";
        b.ticker = "WAVE25";
        b.broker_mode = ctx->account();
        for (const auto* sym : {ctx->profile().tw() ? "2317" : "NVDA", ctx->profile().tw() ? "2330" : "AVGO"}) {
            storage::EtfConstituent c;
            c.symbol = sym;
            c.target_weight_pct = ratio("50");
            if (overweight && b.constituents.empty()) {
                c.shares = Shares::of(100);
                c.avg_cost = px("90");
                c.pure_cost = c.total_cost_basis = money("9000");
            }
            b.constituents.push_back(c);
            b.base_prices[sym] = px("100");
        }
        return ledger->save_custom_etf(b, ctx->now_iso());
    }

    OrderRecord draft(const std::string& id, int qty, Action side, const std::string& owner = {}) {
        auto o = add(id, qty, side == Action::Buy ? "110" : "90", OrderStatus::Submitted, side, owner);
        if (ctx->profile().tw()) {
            o.symbol = "2317";
            o.tif = TifType::Rod;
        }
        if (owner == "wave25") o.leg_type = LegType::CustomEtf;
        ledger->save_order(o);
        return o;
    }

    void fill(const OrderRecord& o, int qty, const char* price, std::optional<Money> fee = {}) {
        const auto st = o.quantity == Shares::of(qty) ? TradeStatus::Filled : TradeStatus::PartiallyFilled;
        (void)engine::process_single_order_update(*ctx, echo(o, st, qty, price), fee);
        REQUIRE(current(o).filled_quantity == Shares::of(qty));
    }
};

BrokerDeal deal(int qty, const char* price, std::int64_t ms, const std::string& seq) {
    return {Shares::of(qty), px(price), ratio(price), seq, ms, 0, Ratio::from_units(qty)};
}

BrokerTradeStatus formal(Book& e, const OrderRecord& o, std::vector<BrokerDeal> deals) {
    auto u = e.echo(o, TradeStatus::Filled, static_cast<int>(o.quantity.count()));
    u.deals = std::move(deals);
    const auto cost = engine::prefix_deals_cost(u.deals, o.quantity).value();
    u.exact_cum_value = cost.exact_cum;
    u.exact_cum_gross = cost.exact_gross;
    u.exact_avg_fill_price = cost.exact_avg;
    u.avg_fill_price = cost.avg_price;
    u.deals_qty = o.quantity;
    u.priced_filled_qty = Ratio::from_units(o.quantity.count());
    return u;
}

struct CancelProbe final : IBroker {
    std::vector<bool> forced;
    BrokerType broker_type() const noexcept override { return BrokerType::ShioajiLive; }
    BrokerConnectionStatus connect() override { return get_status(); }
    void disconnect() override {}
    BrokerConnectionStatus get_status() override { BrokerConnectionStatus s; s.connected = true; return s; }
    feeds::Quote get_quote(const std::string&) override { return {}; }
    feeds::KbarsResult get_kbars_with_source(const std::string&, int, bool, bool, const std::string&) override { return {}; }
    BrokerOrderResult place_order(const BrokerOrderRequest&) override { return {}; }
    BrokerCancelOutcome cancel_order_checked(const std::string& id, const CancelTargetHint& hint, bool force) override {
        CHECK(id == "BRK-force");
        CHECK(hint.symbol == "NVDA");
        CHECK(hint.quantity == 10);
        forced.push_back(force);
        return {true, "ok", CancelDispatchState::Dispatched};
    }
};

TEST_SUITE("wave25.engine_accounting_etf") {
TEST_CASE("R23-P1-01 force reaches the broker only for kill or an explicit review retry") {
    for (int scenario : {0, 1, 2}) {
        CAPTURE(scenario);
        Book e;
        auto probe = std::make_shared<CancelProbe>();
        e.broker = probe;
        e.rebuild();
        const auto o = e.add("force", 10, "110", scenario == 0 ? OrderStatus::Submitted : OrderStatus::NeedsReview);
        if (scenario == 0) {
            (void)engine::request_cancel_order(*e.ctx, o.id, "ordinary");
        } else {
            e.ledger->set_kv("price_conflict:" + o.id, "corroboration", e.ctx->now_iso());
            (void)engine::request_cancel_order(*e.ctx, o.id, "ordinary");
            REQUIRE(probe->forced.empty());
            if (scenario == 1)
                (void)engine::resolve_review_order(*e.ctx, e.review(o, engine::ReviewAction::RetryCancel));
            else (void)engine::engage_kill_switch(*e.ctx, "kill");
            CHECK(e.current(o).status == OrderStatus::NeedsReview);
        }
        REQUIRE(probe->forced.size() == 1);
        CHECK(probe->forced.front() == (scenario != 0));
    }
}

TEST_CASE("R23-P1-03 a dispatched TW odd leg can never generate a cancelled-share shortfall") {
    for (const auto terminal : {OrderStatus::Cancelled, OrderStatus::Expired}) for (const int filled : {0, 40}) {
        MarketBook e(BrokerType::PaperTw);
        storage::QueuedCompensationOrder c;
        c.id = "tw-split";
        c.source = storage::CompSource::Spot;
        c.action = Action::Buy;
        c.symbol = "2317";
        c.leg_type = LegType::Spot;
        c.quantity = Shares::of(1100);
        c.original_trigger_price = px("100");
        c.status = CompStatus::Processing;
        e.ledger->save_compensation_order(c, e.ctx->now_iso());
        engine::LegRun run;
        for (const bool first : {true, false}) {
            engine::SubmitOutcome out;
            out.kind = first ? engine::SubmitKind::Submitted : engine::SubmitKind::Cancelled;
            out.order = e.draft(first ? "lot" : "odd", first ? 1000 : 100, c.action);
            out.order.comp_id = c.id;
            out.order.status = first ? OrderStatus::Submitted : terminal;
            if (!first) out.order.filled_quantity = Shares::of(filled);
            e.ledger->save_order(out.order);
            engine::absorb_leg(run, std::move(out), first);
        }
        CHECK(run.kind == engine::SubmitKind::Submitted);
        CHECK(run.sent == c.quantity);
        CHECK(run.filled == Shares::of(filled));
        (void)engine::finalize_executed_with_shortfall(*e.ctx, c, c.quantity, run.sent, "test", false);
        CHECK_FALSE(e.ledger->get_compensation_order(c.id + "-rem"));
        CHECK(e.ledger->get_order_by_id("lot")->status == OrderStatus::Submitted);
    }
}

TEST_CASE("R23-P2-05 gateway marks only previously pushed Telegram events") {
    for (const auto status : {OrderOutcome::Submitted, OrderOutcome::Unknown, OrderOutcome::Rejected}) {
        MarketBook e;
        const bool pushed = status != OrderOutcome::Submitted;
        if (status == OrderOutcome::Unknown)
            e.mock->results.push_back(m4a::result(status, "pending", "timeout", BrokerErrorCode::OutcomeUnknown));
        if (status == OrderOutcome::Rejected) e.mock->results.push_back(m4a::result(status, "rejected"));
        auto o = m4a::draft("NVDA", Action::Buy, 2, "100");
        const auto out = m4a::submit(e, o);
        REQUIRE_FALSE(out.events.empty());
        const auto& ev = out.events.front();
        CHECK(ev.type == (!pushed ? "order_submitted" : status == OrderOutcome::Unknown ? "order_unknown" : "order_rejected"));
        CHECK(ev.payload.contains("_notified") == pushed);
        CHECK(ev.payload.value("_notified", false) == pushed);
        CHECK(e.notified_type(ev.type) == pushed);
        if (pushed) CHECK_FALSE(e.notified.front().payload.contains("_notified"));
    }
}

etf::TradeRequest rebalance() {
    etf::TradeRequest req;
    req.action = EtfTradeAction::Rebalance;
    req.idempotency_key = "wave25-rebalance";
    return req;
}

TEST_CASE("R23-P1-04 realtime rejected or zero-cancelled SELL retires the rebalance plan") {
    for (const bool reject : {false, true}) {
        MarketBook e(BrokerType::Paper);
        const auto b = e.basket(true);
        auto ack = m4a::result(reject ? OrderOutcome::Rejected : OrderOutcome::Submitted, "sell-first");
        if (!reject) {
            e.mock->on_place = [&](const auto& r) {
                auto& t = ack.initial_trade.emplace();
                t.action = r.action;
                t.has_action = true;
                t.symbol = r.symbol.value();
                t.order_qty = r.quantity;
                t.order_datetime_ms = e.clock.now_utc_ms();
                t.status = TradeStatus::Cancelled;
                t.broker_order_id = ack.broker_order_id;
                e.mock->results.push_back(ack);
            };
        } else e.mock->results.push_back(ack);
        const auto req = rebalance();
        const auto receipt = etf::trade_custom_etf(*e.ctx, *e.gw, b.id, req);
        REQUIRE(e.mock->place_calls == 1);
        CHECK(e.mock->placed.front().action == Action::Sell);
        CHECK(receipt.at("cancelled") == true);
        CHECK(receipt.at("legs").back().at("status") == "cancelled");
        CHECK_FALSE(e.ledger->get_kv("etf_resume:" + b.id));
        e.reopen();
        CHECK(etf::trade_custom_etf(*e.ctx, *e.gw, b.id, req).at("cancelled") == true);
        CHECK(e.mock->place_calls == 1);
    }
}

TEST_CASE("R23-P1-04 resumed rebalance rechecks every previously dispatched SELL") {
    for (const auto terminal : {OrderStatus::Expired, OrderStatus::Rejected, OrderStatus::Cancelled}) {
        MarketBook e;
        const auto b = e.basket(true);
        auto req = rebalance();
        e.mock->results.push_back(m4a::result(OrderOutcome::Unknown, "delayed", "timeout", BrokerErrorCode::OutcomeUnknown));
        const auto pending = etf::trade_custom_etf(*e.ctx, *e.gw, b.id, req);
        REQUIRE(pending.at("unknown") == true);
        REQUIRE(e.ledger->get_kv("etf_resume:" + b.id) == req.idempotency_key);
        auto sale = e.ledger->get_order_by_broker_id("delayed").value();
        sale.status = terminal;
        e.ledger->save_order(sale);
        e.reopen();
        CHECK(etf::resume_pending_baskets(*e.ctx, *e.gw) == 0);
        CHECK_FALSE(e.ledger->get_kv("etf_resume:" + b.id));
        const auto snapshot = storage::get_idempotency_result(*e.ledger, req.idempotency_key).value();
        CHECK(snapshot.at("result").at("cancelled") == true);
        CHECK(snapshot.at("result").at("unknown") == false);
        CHECK(e.mock->place_calls == 1);
    }
}

TEST_CASE("R23-P2-02 and P2-03 pending flags round-trip, cancellation retires the saved receipt and replay") {
    MarketBook e;
    const auto b = e.basket();
    etf::TradeRequest req;
    req.budget = money("5000");
    req.idempotency_key = "wave25-resume";
    const auto flags = [&](bool pending, bool unclear) {
        for (const auto& j : {etf::preview_custom_etf_trade(*e.ctx, b.id, req), etf::enrich_custom_etf(*e.ctx, b)}) {
            CHECK(j.at("has_pending_resume") == pending);
            CHECK(j.at("has_unclear_orders") == unclear);
        }
    };
    flags(false, false);
    e.mock->on_place = [&](const auto&) { e.mock->healthy = false; };
    (void)etf::trade_custom_etf(*e.ctx, *e.gw, b.id, req);
    e.mock->healthy = true;
    REQUIRE(e.mock->place_calls == 1);
    flags(true, false);
    auto row = e.ledger->list_open_orders().front();
    row.status = OrderStatus::NeedsReview;
    e.ledger->save_order(row);
    flags(true, true);
    CHECK_THROWS_AS(etf::cancel_custom_etf_compensations(*e.ctx, b.id), engine::ConflictError);
    row.status = OrderStatus::Submitted;
    e.ledger->save_order(row);
    CHECK(etf::cancel_custom_etf_compensations(*e.ctx, b.id).at("cancelled") == 1);
    e.reopen();
    flags(false, false);
    const auto saved = storage::get_idempotency_result(*e.ledger, req.idempotency_key).value().at("result");
    const auto replay = etf::trade_custom_etf(*e.ctx, *e.gw, b.id, req);
    for (const auto& j : {saved, replay}) {
        CHECK(j.at("event") == "custom_etf_cancelled");
        CHECK(j.at("cancelled") == true);
        CHECK(j.at("resumable") == false);
        CHECK(j.at("queued_count") == 0);
        CHECK(j.at("skipped_count") == 0);
        CHECK(j.at("legs").front().at("status") == "submitted");
        CHECK(j.at("legs").back().at("status") == "cancelled");
    }
    CHECK(e.mock->place_calls == 1);
}

TEST_CASE("R23-P1-04 P2-04 only a verified live MarkCancelled can settle an unknown ETF comp") {
    for (const int mode : {0, 1, 2, 3, 4, 5}) {
        CAPTURE(mode);
        MarketBook e;
        const auto b = e.basket(true);
        auto req = rebalance();
        req.queue_for_open = true;
        const auto receipt = etf::trade_custom_etf(*e.ctx, *e.gw, b.id, req);
        const auto basket_id = receipt.at("etf_basket_id").get<std::string>();
        auto comps = e.ledger->list_compensation_orders_by_basket(basket_id);
        REQUIRE(comps.size() == 2);
        if (comps.front().action == Action::Buy) std::swap(comps.front(), comps.back());
        auto& sale = comps.front();
        auto& buy = comps.back();
        sale.status = CompStatus::Failed;
        sale.wait_code = "unknown_reconcile";
        buy.wait_code = "basket_reconcile";
        e.ledger->save_compensation_order(sale, e.ctx->now_iso());
        e.ledger->save_compensation_order(buy, e.ctx->now_iso());
        if (mode == 5) {
            auto live = e.draft("live-sale", 1, Action::Sell, b.id);
            live.comp_id = sale.id;
            e.ledger->save_order(live);
            e.ledger->set_kv("etf_working:" + live.id, Json::array({live.broker_order_id, 0}).dump(), e.ctx->now_iso());
        }
        auto o = e.draft("review-sale", static_cast<int>(sale.quantity.count()) - (mode == 5 ? 1 : 0), Action::Sell, b.id);
        o.comp_id = sale.id;
        o.status = OrderStatus::NeedsReview;
        e.ledger->save_order(o);
        const std::string proof = "broker_verified_unfilled_cancel:" + o.id;
        if (mode <= 1) {
            if (mode == 1) e.mock->statuses[o.broker_order_id] = e.echo(o, TradeStatus::Cancelled);
            const auto result = engine::resolve_review_order(*e.ctx, e.review(o, engine::ReviewAction::MarkCancelled));
            CHECK(result.at("broker_verified_unfilled") == (mode == 1));
            CHECK(e.ledger->get_kv(proof).has_value() == (mode == 1));
        } else {
            o.status = mode == 2 || mode == 5 ? OrderStatus::Cancelled : mode == 3 ? OrderStatus::Expired : OrderStatus::Rejected;
            e.ledger->save_order(o);
        }
        e.reopen();
        (void)engine::reconcile_unknown_comps(*e.ctx);
        const auto after = e.ledger->get_compensation_order(sale.id).value();
        const auto sibling = e.ledger->get_compensation_order(buy.id).value();
        if (!mode) {
            CHECK_FALSE(etf::confirmed_basket_leg(*e.ctx, e.current(o)));
            CHECK(after.wait_code == "unknown_reconcile");
            CHECK(sibling.wait_code == "basket_reconcile");
            CHECK(sibling.status == CompStatus::Queued);
        } else {
            if (mode == 1) {
                CHECK(etf::confirmed_basket_leg(*e.ctx, e.current(o)));
                CHECK(e.ledger->get_kv(proof) == o.broker_order_id);
            }
            if (mode == 5) {
                CHECK(after.status == CompStatus::Executed);
                CHECK(e.ledger->get_order_by_id("live-sale")->status == OrderStatus::Submitted);
                CHECK_FALSE(e.ledger->get_compensation_order(sale.id + "-rem"));
            } else CHECK(after.wait_code == "reconciled");
            CHECK(sibling.status == (mode == 1 ? CompStatus::CancelledUser : CompStatus::ExpiredUnfilled));
            const auto cached = storage::get_idempotency_result(*e.ledger, req.idempotency_key).value();
            CHECK(cached.at("result").at("queued_count") == 0);
            CHECK(cached.at("result").at("cancelled") == true);
            const auto replay = etf::trade_custom_etf(*e.ctx, *e.gw, b.id, req);
            for (const auto& r : {cached.at("result"), replay}) {
                CHECK(r.at("legs").size() == (mode == 5 ? 3U : 2U));
                CHECK(r.at("compensations").size() == 2);
                CHECK(r.at("legs").back().at("status") == "cancelled");
                CHECK(r.at("legs").back().at("compensation_status") == std::string(core::to_string(sibling.status)));
            }
        }
        (void)etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
        CHECK(e.mock->place_calls == 0);
        if (!mode) CHECK(e.ledger->get_compensation_order(buy.id)->wait_code == "basket_reconcile");
    }
}

TEST_CASE("R23-P1-14 replaying an unknown basket returns a structured HTTP error") {
    m4capi::Rig rig;
    auto& db = rig.srv->context().store.ledger(BrokerType::Paper);
    MarketBook e(BrokerType::Paper);
    const auto b = db.save_custom_etf(e.basket(), e.ctx->now_iso());
    auto o = e.draft("pending", 3, Action::Buy, b.id);
    o.status = OrderStatus::Unknown;
    o.idempotency_key = "wave25-api-unknown|etf|NVDA|BUY";
    db.save_order(o);
    const auto r = rig.post("/api/custom-etfs/" + b.id + "/trade", Json{{"action", "BUY"}, {"budget_usd", 5000}},
                            "paper", m4capi::idem("wave25-api-unknown"));
    REQUIRE(r.status == 400);
    CHECK(r.header("x-order-outcome") == "unknown");
    CHECK_FALSE(r.detail().empty());
    CHECK(r.json.at("unknown") == true);
    CHECK(r.json.at("unknown_count") == 1);
    CHECK(r.json.at("legs").front().at("order").at("id") == o.id);
}

TEST_CASE("R23-P2-06 preopen IOC and FOK ETFs wait for TW 09:00 even during a forced queue pass") {
    for (const auto tif : {TifType::Ioc, TifType::Fok}) {
        MarketBook e(BrokerType::PaperTw);
        e.clock.set_utc_ms(m4a::tpe("2026-12-15", 8, 45));
        for (const auto* s : {"2317", "2330"}) m4b::set_quote(e, s, "100", false);
        const auto b = e.basket();
        etf::TradeRequest req;
        req.budget = money("300000");
        req.tif = tif;
        req.idempotency_key = "wave25-preopen";
        REQUIRE(e.ctx->session().is_preopen_auction);
        const auto preview = etf::preview_custom_etf_trade(*e.ctx, b.id, req);
        CHECK(preview.at("will_queue_for_open") == true);
        CHECK(preview.at("scheduled_open_tw") == "今日 09:00");
        const auto queued = etf::trade_custom_etf(*e.ctx, *e.gw, b.id, req);
        REQUIRE(queued.at("queued_count") == 2);
        CHECK(queued.at("scheduled_open_tw") == "今日 09:00");
        (void)etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
        CHECK(e.mock->place_calls == 0);
        for (const auto& c : e.ledger->list_compensation_orders()) {
            CHECK(c.tif == tif);
            CHECK(c.status == CompStatus::Queued);
        }
    }
}

TEST_CASE("R23-P1-09 same-quantity formal executions straddle another US order and reprice the month") {
    for (int scenario : {0, 1, 2, 3, 4, 5, 6, 7}) {
        CAPTURE(scenario);
        MarketBook e;
        e.settings.monthly_fee_cap_usd = money("100");
        e.settings.fee_rate_pct = ratio("0.08");
        e.settings.overflow_fee_rate_pct = ratio("1");
        e.settings.overflow_min_fee_usd = money("10");
        const auto now = e.clock.now_utc_ms();
        const auto a = e.draft("a", 2, Action::Buy);
        auto b = e.draft("b", 1, Action::Buy);
        b.symbol = "AVGO";
        e.ledger->save_order(b);
        e.clock.advance_ms(2000);
        e.fill(b, 1, "20");
        e.clock.advance_ms(2000);
        (void)engine::process_single_order_update(*e.ctx, e.echo(a, TradeStatus::Filled, 2, "100", true));
        REQUIRE(e.current(a).tentative_fill_price);
        REQUIRE(e.current(b).booked_fee_usd == money("0.02"));
        const auto before = e.cash();
        const auto old = e.ledger->list_order_fills(a.id).at(0);
        e.reopen();
        auto u = formal(e, a, {deal(1, "110", now + 3000, "3"), deal(1, "90", now + 1000, "1")});
        if (scenario == 1) u.deals.front().ts_utc_ms.reset();
        if (scenario == 2) u = formal(e, a, {deal(2, "100", now + 1000, "1")});
        if (scenario == 3) e.ledger->delete_kv("fill_us_fee_settings:" + e.ledger->list_order_fills(b.id).at(0).id);
        if (scenario == 4) {
            u.exact_avg_fill_price.reset();
            u.exact_cum_value.reset();
            u.exact_cum_gross.reset();
            u.avg_fill_price.reset();
            u.deals_qty = {};
            u.priced_filled_qty = {};
        }
        if (scenario == 5) u.deals.pop_back();
        if (scenario == 6) u.exact_cum_gross = money("201");
        if (scenario == 7) e.ledger->delete_kv("fill_us_fee_settings:" + old.id);
        (void)engine::process_single_order_update(*e.ctx, u);
        if (scenario == 1) {
            // A partly dated report confirms the price but moves no fee. The missing time then reprices the month.
            CHECK(e.current(a).status == OrderStatus::Filled);
            CHECK_FALSE(e.current(a).tentative_fill_price);
            CHECK(e.current(b).booked_fee_usd == money("0.02"));
            CHECK(e.cash() == before);
            u.deals.front().ts_utc_ms = now + 3000;
            (void)engine::process_single_order_update(*e.ctx, u);
        }
        const auto rows = e.ledger->list_order_fills(a.id);
        if (scenario == 3 || scenario >= 5) {
            CHECK(e.current(a).status == OrderStatus::NeedsReview);
            REQUIRE(rows.size() == 1);
            CHECK(rows.front().created_at == old.created_at);
            CHECK(e.cash() == before);
            CHECK(e.current(b).booked_fee_usd == money("0.02"));
            continue;
        }
        REQUIRE(rows.size() == (scenario == 2 ? 1U : 2U));
        CHECK(rows.front().created_at == format_iso_utc(now + 1000));
        if (scenario != 2) {
            CHECK(rows.front().notional_usd == money("90"));
            CHECK(rows.back().notional_usd == money("110"));
            CHECK(rows.back().created_at == format_iso_utc(now + 3000));
            CHECK(rows.back().deal_seq == "3");
            CHECK(e.ledger->get_kv("fill_us_fee_settings:" + rows.back().id) == e.ledger->get_kv("order_us_fee_settings:a"));
        }
        CHECK_FALSE(e.current(a).tentative_fill_price);
        CHECK(e.current(a).booked_fee_usd == money("10"));
        CHECK(e.current(b).booked_fee_usd == money("10"));
        CHECK(e.ledger->get_manual_position("AVGO")->total_cost_basis == money("30"));
        CHECK(e.cash() == money("999760"));
        e.reopen();
        (void)engine::process_single_order_update(*e.ctx, u);
        CHECK(e.cash() == money("999760"));
        CHECK(e.ledger->list_order_fills(a.id).size() == rows.size());
    }
}

TEST_CASE("R23-P1-11 TW reports use deal timestamps and split whole-share executions") {
    for (int path : {0, 1, 2}) {
        MarketBook e(BrokerType::PaperTw);
        const auto o = e.draft("tw", 1000, Action::Buy);
        const auto now = e.clock.now_utc_ms();
        auto u = formal(e, o, {deal(600, "101", now + 2000, "20"), deal(400, "99", now + 1000, "10")});
        e.clock.advance_ms(9000);
        if (path == 1) {
            std::vector<engine::EngineEvent> events;
            CHECK(engine::apply_sync_batch(*e.ctx, {&u}, events));
        } else if (path == 2) {
            engine::CaptureDeltas target;
            target.target_order_id = o.id;
            (void)engine::process_single_order_update(*e.ctx, u, {}, &target);
        } else (void)engine::process_single_order_update(*e.ctx, u);
        const auto rows = e.ledger->list_order_fills(o.id);
        REQUIRE(rows.size() == 2);
        CHECK(rows[0].created_at == format_iso_utc(now + 1000));
        CHECK(rows[1].created_at == format_iso_utc(now + 2000));
        CHECK(rows[0].delta_qty == Shares::of(400));
        CHECK(rows[1].notional_usd == money("60600"));
        CHECK(rows[0].fee_usd + rows[1].fee_usd == e.current(o).booked_fee_usd);
    }
}

enum class Owner { Wide, Core, Classic, Custom, Basket };

std::string create_owner(MarketBook& e, Owner owner, bool reset = false) {
    if (owner == Owner::Custom) return e.basket().id;
    storage::BotConfig bot;
    bot.id = "owner";
    bot.name = "Wave 25";
    bot.symbol = e.ctx->profile().tw() ? "2317" : "NVDA";
    bot.broker_mode = e.ctx->account();
    bot.status = BotStatus::Monitoring;
    bot.budget_usd = money("100000");
    bot.auto_reset_cycle = reset;
    bot.skim_ratio_pct = ratio("40");
    bot.reference_high = px("120");
    if (owner == Owner::Core) bot.strategy_type = storage::StrategyType::CoreDca;
    if (owner == Owner::Basket) {
        auto b = e.basket();
        bot.custom_etf_id = b.id;
        bot.etf_constituents = b.constituents;
    }
    if (owner == Owner::Classic) {
        bot.strategy_type = storage::StrategyType::ClassicGrid;
        auto& cg = bot.classic_grid.emplace();
        cg.lower_price = px("100");
        cg.upper_price = px("110");
        cg.grid_count = 2;
        cg.grid_prices = {cg.lower_price, px("105"), cg.upper_price};
        cg.initial_buy_done = true;
        cg.per_grid_shares = Shares::of(20);
        storage::ClassicGridLevel lv;
        lv.index = 0;
        lv.buy_price = px("100");
        lv.sell_price = px("105");
        cg.levels.push_back(lv);
        lv.index = 1;
        lv.buy_price = px("105");
        lv.sell_price = px("110");
        cg.levels.push_back(lv);
    }
    e.ledger->save_bot(bot, e.ctx->now_iso());
    return bot.id;
}

TEST_CASE("R23-P1-10 historical SELL uses only inventory and basis held at the execution time") {
    for (auto account : {BrokerType::PaperTw, BrokerType::ShioajiLive}) {
        for (auto owner : {Owner::Wide, Owner::Core, Owner::Classic, Owner::Custom, Owner::Basket}) {
            CAPTURE(static_cast<int>(owner));
            CAPTURE(static_cast<int>(account));
            MarketBook e(account);
            const auto id = create_owner(e, owner);
            const auto now = e.clock.now_utc_ms();
            e.fill(e.draft("opening", 10, Action::Buy, id), 10, "100", Money{});
            const auto sale = e.draft("sale", 5, Action::Sell, id);
            e.clock.advance_ms(2000);
            e.fill(e.draft("later", 10, Action::Buy, id), 10, "101", Money{});
            e.reopen();
            const auto u = formal(e, sale, {deal(5, "105", now + 1000, "sale")});
            (void)engine::process_single_order_update(*e.ctx, u, Money{});
            REQUIRE(e.current(sale).status == OrderStatus::Filled);
            CHECK(e.current(sale).booked_realized_profit_usd == money("25"));
            const auto skim = owner == Owner::Custom || owner == Owner::Classic ? Money{} : money("10");
            CHECK(e.current(sale).booked_skimmed_profit_usd == skim);
            CHECK(e.ctx->pools().skimmed_cash_pool_usd == skim);
            CHECK(e.cash() == money("998515") - skim);
            CHECK(e.ledger->list_order_fills(sale.id).front().created_at == format_iso_utc(now + 1000));
            const auto entries = e.ledger->list_ledger();
            const auto it = std::find_if(entries.begin(), entries.end(), [](const auto& cf) { return cf.shares_sold.is_positive(); });
            REQUIRE(it != entries.end());
            CHECK(it->principal_returned_usd == money("500"));
            CHECK(it->realized_profit_usd == money("25"));
            CHECK(it->profit_skimmed_usd == skim);
            if (owner == Owner::Custom) {
                const auto b = e.ledger->get_custom_etf(id).value();
                CHECK(b.realized_pnl_usd == money("25"));
                CHECK(b.constituents.front().pure_cost == money("1510"));
                CHECK(b.constituents.front().total_cost_basis == money("1510"));
            } else {
                const auto bot = e.ledger->get_bot(id).value();
                CHECK(bot.total_shares == Shares::of(15));
                CHECK(bot.total_cost_basis == money("1510"));
                CHECK(bot.realized_profit_usd == money("25"));
                CHECK(bot.skimmed_profit_usd == skim);
                if (owner == Owner::Classic) CHECK(engine::load_cg_lv_basis(*e.ctx, id).at(0) == money("1510"));
                if (owner == Owner::Basket) CHECK(bot.etf_constituents.front().pure_cost == money("1510"));
                else CHECK(bot.pure_cost == money("1510"));
            }
            (void)engine::process_single_order_update(*e.ctx, u, Money{});
            CHECK(e.cash() == money("998515") - skim);
        }
    }
}

TEST_CASE("R23-P1-10 a later exit is repriced when an earlier SELL precedes a second acquisition") {
    MarketBook e;
    const auto id = create_owner(e, Owner::Wide);
    const auto now = e.clock.now_utc_ms();
    e.fill(e.draft("initial", 10, Action::Buy, id), 10, "100", Money{});
    auto first = e.draft("first", 5, Action::Sell, id);
    e.clock.advance_ms(2000);
    e.fill(e.draft("later", 10, Action::Buy, id), 10, "101", Money{});
    e.clock.advance_ms(1000);
    const auto exit = e.draft("exit", 3, Action::Sell, id);
    e.fill(exit, 3, "110", Money{});
    (void)engine::process_single_order_update(*e.ctx, formal(e, first, {deal(5, "105", now + 1000, "1")}), Money{});
    const auto bot = e.ledger->get_bot(id).value();
    CHECK(e.current(first).booked_realized_profit_usd == money("25"));
    CHECK(e.current(exit).booked_realized_profit_usd == money("28"));
    CHECK(bot.total_cost_basis == money("1208"));
    CHECK(bot.realized_profit_usd == money("53"));
    CHECK(bot.skimmed_profit_usd == money("21.20"));
}

TEST_CASE("R23-P1-10 impossible historical shares or a closed cycle leave all balances untouched") {
    for (bool reset : {false, true}) {
        MarketBook e;
        auto id = create_owner(e, Owner::Wide, reset);
        e.fill(e.draft("open", 3, Action::Buy, id), 3, "100", Money{});
        const auto late = e.draft("late", 5, Action::Sell, id);
        const auto when = e.clock.now_utc_ms() + 1000;
        e.clock.advance_ms(2000);
        if (reset) e.fill(e.draft("exit", 3, Action::Sell, id), 3, "105", Money{});
        auto next = e.draft("next", 10, Action::Buy, id);
        next.cycle_count = reset ? 2 : 1;
        e.ledger->save_order(next);
        e.fill(next, 10, "101", Money{});
        const auto cash = e.cash();
        const auto count = e.ledger->list_ledger().size();
        const auto current = e.ledger->get_bot(id).value();
        (void)engine::process_single_order_update(*e.ctx, formal(e, late, {deal(5, "105", when, "1")}), Money{});
        CHECK(e.current(late).status == OrderStatus::NeedsReview);
        CHECK(e.ledger->list_order_fills(late.id).empty());
        CHECK(e.cash() == cash);
        CHECK(e.ledger->list_ledger().size() == count);
        CHECK(e.ledger->get_bot(id)->total_cost_basis == current.total_cost_basis);
        CHECK(e.ledger->get_bot(id)->cycle_count == current.cycle_count);
    }
}

TEST_CASE("R23-P1-13 changing a rate between partials retains 9.81 plus zero and verifies every prefix before reversal") {
    for (int corruption : {0, 1, 2, 3, 4}) {
        CAPTURE(corruption);
        MarketBook e;
        e.settings.monthly_fee_cap_usd = money("1000");
        e.settings.fee_rate_pct = ratio("0.08");
        e.settings.overflow_fee_rate_pct = ratio("1");
        const auto a = e.draft("source", 10, Action::Buy);
        (void)engine::process_single_order_update(*e.ctx, e.echo(a, TradeStatus::Filled, 10, "100", true));
        e.clock.advance_ms(1000);
        auto req = e.review(a);
        req.fill_price = px("99");
        req.filled_quantity = a.quantity;
        req.idempotency_key = "mark-price-wave25";
        REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
        e.clock.advance_ms(1000);
        e.settings.overflow_fee_rate_pct = ratio("2");
        auto b = a;
        b.id = "downstream";
        b.broker_order_id = "BRK-" + b.id;
        b.created_at = e.ctx->now_iso();
        b.updated_at = b.created_at;
        b.quantity = Shares::of(6);
        b.symbol = "AVGO";
        e.ledger->save_order(b);
        e.fill(b, 5, "100");
        const auto initial = e.ledger->get_kv("order_us_fee_settings:" + b.id);
        REQUIRE(initial);
        REQUIRE(e.current(b).booked_fee_usd == money("9.81"));
        e.clock.advance_ms(1000);
        e.settings.overflow_fee_rate_pct = ratio("1");
        e.fill(b, 6, "100");
        const auto rows = e.ledger->list_order_fills(b.id);
        REQUIRE(rows.size() == 2);
        const auto first = "fill_us_fee_settings:" + rows[0].id;
        const auto second = "fill_us_fee_settings:" + rows[1].id;
        CHECK(e.ledger->get_kv("order_us_fee_settings:" + b.id) == initial);
        CHECK(e.ledger->get_kv(first) == initial);
        REQUIRE(e.ledger->get_kv(second));
        CHECK(e.ledger->get_kv(second) != initial);
        CHECK(rows[0].fee_usd == money("9.81"));
        CHECK(rows[1].fee_usd == Money{});
        if (corruption == 1) e.ledger->delete_kv(first);
        if (corruption == 2) e.ledger->set_kv(second, "{}", e.ctx->now_iso());
        if (corruption == 3) e.ledger->set_kv(second, *initial, e.ctx->now_iso());
        if (corruption == 4) {
            e.ledger->db().exec("UPDATE order_fills SET fee_usd=CASE WHEN cum_filled_qty=5 THEN 9.80 ELSE 0.01 END "
                                "WHERE order_id='downstream'");
        }
        e.settings.overflow_fee_rate_pct = ratio("3");
        e.reopen();
        const auto before = e.cash();
        const auto rev = engine::review_revision(e.current(a));
        if (corruption) {
            CHECK_THROWS_AS(engine::reverse_manual_fill(*e.ctx, a.id, "", rev), engine::EngineError);
            CHECK(e.current(b).booked_fee_usd == money("9.81"));
            CHECK(e.current(a).notional_usd == money("990"));
            CHECK(e.cash() == before);
            CHECK(e.ledger->get_manual_position("AVGO")->total_cost_basis == money("609.81"));
        } else {
            REQUIRE(engine::reverse_manual_fill(*e.ctx, a.id, "", rev).at("ok") == true);
            e.reopen();
            CHECK(e.current(b).booked_fee_usd == money("10"));
            const auto restored = e.ledger->list_order_fills(b.id);
            CHECK(restored.front().fee_usd == money("10"));
            CHECK(restored.back().fee_usd == Money{});
            CHECK(e.ledger->get_manual_position("AVGO")->total_cost_basis == money("610"));
        }
    }
}

TEST_CASE("R23-P1-09 a corrected timestamp restores quota in the old month and consumes it in the new one") {
    MarketBook e;
    e.settings.monthly_fee_cap_usd = money("100");
    e.settings.fee_rate_pct = ratio("0.08");
    e.settings.overflow_fee_rate_pct = ratio("1");
    e.settings.overflow_min_fee_usd = money("10");
    const auto before = ny("2026-11-30", 18, 59);
    e.clock.set_utc_ms(before);
    const auto a = e.draft("month-a", 2, Action::Buy);
    const auto b = e.draft("month-b", 1, Action::Buy);
    e.clock.advance_ms(2000);
    e.fill(b, 1, "20");
    e.clock.advance_ms(60000);
    (void)engine::process_single_order_update(*e.ctx, e.echo(a, TradeStatus::Filled, 2, "100", true));
    e.clock.advance_ms(1000);
    const auto c = e.draft("month-c", 1, Action::Buy);
    e.fill(c, 1, "20");
    REQUIRE(e.current(b).booked_fee_usd == money("0.02"));
    REQUIRE(e.current(c).booked_fee_usd == money("10"));
    const auto u = formal(e, a, {deal(1, "90", before + 1000, "1"), deal(1, "110", before + 3000, "3")});
    (void)engine::process_single_order_update(*e.ctx, u);
    CHECK(e.current(a).booked_fee_usd == money("10"));
    CHECK(e.current(b).booked_fee_usd == money("10"));
    CHECK(e.current(c).booked_fee_usd == money("0.02"));
    CHECK(e.ledger->get_manual_position("NVDA")->total_cost_basis == money("260.02"));
}

TEST_CASE("R23-P1-09 formal deals surrounding a sale restore its original cost and skim") {
    for (auto owner : {Owner::Wide, Owner::Classic}) {
        CAPTURE(static_cast<int>(owner));
        MarketBook e;
        const auto id = create_owner(e, owner);
        const auto now = e.clock.now_utc_ms();
        e.fill(e.draft("open", 10, Action::Buy, id), 10, "100", Money{});
        const auto a = e.draft("later-report", 2, Action::Buy, id);
        e.clock.advance_ms(2000);
        const auto sale = e.draft("sale", 5, Action::Sell, id);
        e.fill(sale, 5, "105", Money{});
        e.clock.advance_ms(2000);
        (void)engine::process_single_order_update(*e.ctx, e.echo(a, TradeStatus::Filled, 2, "100", true), Money{});
        REQUIRE(e.current(a).tentative_fill_price);
        const auto u = formal(e, a, {deal(1, "90", now + 1000, "1"), deal(1, "110", now + 3000, "3")});
        (void)engine::process_single_order_update(*e.ctx, u, Money{});
        REQUIRE(e.current(a).status == OrderStatus::Filled);
        CHECK(e.ledger->list_order_fills(a.id).size() == 2);
        CHECK(e.current(sale).booked_realized_profit_usd == money("29.55"));
        const auto bot = e.ledger->get_bot(id).value();
        CHECK(bot.total_cost_basis == money("704.55"));
        CHECK(bot.skimmed_profit_usd == (owner == Owner::Classic ? Money{} : money("11.82")));
    }
}

TEST_CASE("R23-P2-04 contradictory zero-fill evidence cannot leave a broker verification flag") {
    MarketBook e;
    const auto o = e.draft("contradiction", 1, Action::Sell, e.basket(true).id);
    auto t = e.echo(o, TradeStatus::Cancelled);
    t.exact_cum_gross = money("100");
    e.mock->statuses[o.broker_order_id] = t;
    const auto req = e.review(o, engine::ReviewAction::MarkCancelled);
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, req), engine::EngineError);
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    CHECK_FALSE(e.ledger->get_kv("broker_verified_unfilled_cancel:" + o.id));
}

}  // TEST_SUITE
}  // namespace
