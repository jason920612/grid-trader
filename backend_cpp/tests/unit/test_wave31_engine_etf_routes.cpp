// Wave R31 Track 3B. Real ledgers and order gateway, mock exchange only.
#include <doctest/doctest.h>

#include "native_order_book.hpp"
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"
#include "engine/bot_rules.hpp"
#include "engine/classic_grid.hpp"
#include "engine/classic_grid_exec.hpp"
#include "engine/close_out.hpp"
#include "engine/comp_exec.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/manual_orders.hpp"
#include "engine/etf/etf_bot_exit.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/etf/etf_bot_triggers.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/reservations.hpp"
#include "engine/spot_orders.hpp"
#include "engine/trailing_exit.hpp"
#include "engine/us_proximity.hpp"
#include "storage/idempotency.hpp"
#include "storage/ledger_db_engine.hpp"

namespace {
using engine::Json;
using m4a::ratio;
using storage::LegType;
using storage::OrderRecord;
using storage::QueuedCompensationOrder;
namespace etf = engine::etf;

struct Account : Book {
    explicit Account(BrokerType type = BrokerType::Paper) : Book(type) {
        settings.strict_live_balance_check = false;
        settings.buy_cash_buffer_pct = {};
        set_cash(money("1000000"));
        if (ctx->profile().tw()) {
            clock.set_utc_ms(m4a::tpe("2026-12-15", 10, 0));
            mock->limits = {px("90"), px("110")};
        }
        for (auto sym : {"2317", "2330", "NVDA", "AVGO"}) {
            mock->refs[sym] = px("100");
            m4b::set_quote(*this, sym, "100");
        }
    }

    storage::BotConfig stock(int held = 0) {
        storage::BotConfig b;
        b.id = "r31";
        b.name = "R31";
        b.symbol = ctx->profile().tw() ? "2317" : "NVDA";
        b.broker_mode = ctx->account();
        b.budget_usd = money("200000");
        b.status = held ? BotStatus::Holding : BotStatus::Monitoring;
        b.auto_reset_cycle = true;
        b.reference_high = px("120");
        b.total_shares = Shares::of(held);
        if (held) b.avg_cost = px("100");
        b.total_cost_basis = notional(b.avg_cost, b.total_shares);
        return ledger->save_bot(b, ctx->now_iso());
    }

    OrderRecord terminal(const storage::BotConfig& b, Action side, int index) {
        auto o = m4a::draft(b.symbol, side, 10, "100");
        o.id = "observed";
        o.broker_order_id = "observed-id";
        o.broker_type = ctx->account();
        o.status = OrderStatus::Cancelled;
        o.bot_id = b.id;
        o.cycle_count = b.cycle_count;
        o.leg_type = side == Action::Buy ? LegType::Tranche : LegType::TpTier;
        o.leg_index = index;
        o.updated_at = o.created_at = ctx->now_iso();
        ledger->save_order(o);
        ledger->set_kv("cancel_observed_qty_e8:" + o.id, "300000000", ctx->now_iso());
        REQUIRE(engine::reserved_quantity(*ctx, o) == Shares::of(3));
        return o;
    }

    storage::BotConfig fund(bool fired = false) {
        auto b = stock();
        storage::CustomEtf f;
        f.id = "fund";
        f.name = "Test";
        f.ticker = "R31ETF";
        f.base_prices_date = ctx->session().et_date_str;
        f.broker_mode = ctx->account();
        for (const auto& sym : {b.symbol, std::string(ctx->profile().tw() ? "2330" : "AVGO")}) {
            auto& c = f.constituents.emplace_back();
            c.symbol = sym;
            c.target_weight_pct = ratio("50");
            f.base_prices[sym] = px("100");
        }
        ledger->save_custom_etf(f, ctx->now_iso());
        b.custom_etf_id = f.id;
        b.etf_constituents = f.constituents;
        b.anchor_mode = storage::AnchorMode::DeepDip;
        for (int i : {1, 2}) {
            auto& t = b.tranches.emplace_back();
            t.index = i;
            t.trigger_price = px("150");
            t.allocated_usd = money("10000");
            t.planned_shares = Shares::of(10);
        }
        if (fired) {
            auto& t = b.tranches.front();
            t.etf_basket_id = "basket";
            t.etf_fired_date = ctx->session().et_date_str;
            auto& leg = t.etf_legs.emplace_back();
            leg.symbol = b.symbol;
            leg.planned_shares = t.planned_shares;
            leg.est_price = px("100");
            Json trigger{{"bot_id", b.id}, {"basket_id", "basket"}, {"tranche_index", 1}};
            ledger->set_kv("etf_manual_trigger:fire", trigger.dump(), ctx->now_iso());
            ledger->set_kv("etf_gap_key:basket", "fire", ctx->now_iso());
        }
        return ledger->save_bot(b, ctx->now_iso());
    }
};

TEST_CASE("R31 Tier 3 chases only seven shares and re-arms after the real working order cancels") {
    Account e(BrokerType::ShioajiLive);
    const auto b = m4b::holding_bot(e, "NVDA", 10, "90", "120");
    const auto dead = e.terminal(b, Action::Sell, 3);
    CHECK(engine::open_tier_sell_orders(*e.ctx, b, 3).empty());
    CHECK(engine::open_tier_sell_orders(*e.ctx, b, 3, true).size() == 1);
    const auto drive = [&](const char* price) {
        const auto q = m4b::live_quote(b.symbol, price, Market::US, true, e.ctx->now_ms());
        return engine::drive_trailing_exit(*e.ctx, *e.gw, b.id, q, e.ctx->session(), q.price, true);
    };
    CHECK(m4b::has_event(drive("100"), "trailing_exit_started"));
    REQUIRE(e.mock->placed.size() == 1);
    CHECK(e.mock->placed.front().quantity == Shares::of(7));
    CHECK(e.mock->cancel_calls == 0);
    e.mock->set_status("MOCK-1", TradeStatus::Cancelled, 7, 0, std::nullopt, b.symbol, Action::Sell);
    CHECK(m4b::has_event(drive("119"), "trailing_exit_reverted"));
    const auto t = e.ledger->get_bot(b.id)->tp_tiers.at(2);
    CHECK(t.status == TierStatus::Armed);
    CHECK_FALSE(t.exit_active);
    CHECK(e.ledger->get_order_by_broker_id("MOCK-1")->status == OrderStatus::Cancelled);
    CHECK(e.mock->last_cancel_id != dead.broker_order_id);
    CHECK(engine::reserved_quantity(*e.ctx, e.current(dead)) == Shares::of(3));
}

TEST_CASE("R31 TW pre-open carryover sizes the terminal observation without cancelling it") {
    Account e(BrokerType::ShioajiTwLive);
    e.clock.set_utc_ms(m4a::tpe("2026-12-15", 8, 35));
    BrokerPosition p;
    p.symbol = "2317";
    p.quantity = Shares::of(10);
    p.yd_quantity = p.quantity;
    e.mock->positions = std::vector<BrokerPosition>{p};
    REQUIRE(e.ctx->session().is_preopen_auction);
    auto b = m4b::holding_bot(e, "2317", 10, "90", "120");
    b.tp_tiers[2].exit_active = true;
    b.tp_tiers[2].status = TierStatus::Exiting;
    e.ledger->save_bot(b, e.ctx->now_iso());
    e.terminal(b, Action::Sell, 3);
    (void)engine::tw_preopen_exit_carryover(*e.ctx, *e.gw, b.id, e.ctx->session());
    REQUIRE(e.mock->placed.size() == 1);
    CHECK(e.mock->placed.front().quantity == Shares::of(7));
    CHECK(e.mock->cancel_calls == 0);
}

TEST_CASE("R31 US proximity and TP compensation reserve observed shares in the tier, independent of total holdings") {
    Account e(BrokerType::ShioajiLive);
    auto b = m4b::holding_bot(e, "NVDA", 30, "90", "120");
    b.status = BotStatus::Holding;
    b.trailing_armed = false;
    auto& t = b.tp_tiers.front();
    t.status = TierStatus::Waiting;
    t.planned_shares = Shares::of(10);
    t.filled_shares = {};
    t.target_price = px("100.50");
    e.ledger->save_bot(b, e.ctx->now_iso());
    e.terminal(b, Action::Sell, 1);
    REQUIRE(engine::free_bot_sell_shares(*e.ctx, b) == Shares::of(27));
    SUBCASE("pre-stage") {
        const auto q = e.mock->get_quote(b.symbol);
        const auto ev = engine::evaluate_us_take_profits(*e.ctx, *e.gw, b.id, q, e.ctx->session(), q.price);
        CHECK(m4b::has_event(ev, "order_staged"));
    }
    SUBCASE("opening queue") {
        QueuedCompensationOrder c;
        c.id = "tp";
        c.bot_id = b.id;
        c.symbol = b.symbol;
        c.cycle_count = b.cycle_count;
        c.source = storage::CompSource::Bot;
        c.action = Action::Sell;
        c.leg_type = LegType::TpTier;
        c.leg_index = 1;
        c.quantity = t.planned_shares;
        c.original_trigger_price = *t.target_price;
        e.ledger->save_compensation_order(c, e.ctx->now_iso());
        (void)engine::process_compensation_queue(*e.ctx, *e.gw, true);
        CHECK(e.ledger->get_compensation_order(c.id)->status == CompStatus::Executed);
    }
    REQUIRE(e.mock->placed.size() == 1);
    CHECK(e.mock->placed.front().quantity == Shares::of(7));
    CHECK(e.mock->placed.front().action == Action::Sell);
}

TEST_CASE("R31 ClassicGrid exits bypass a cancelled buy with unbooked executions") {
    for (const std::string mode : {"sl", "tp", "manual_exit"}) {
        CAPTURE(mode);
        Account e;
        auto b = e.stock(10);
        b.strategy_type = storage::StrategyType::ClassicGrid;
        b.auto_reset_cycle = false;
        auto& g = b.classic_grid.emplace();
        g.lower_price = px("95");
        g.upper_price = px("105");
        g.grid_count = 2;
        g.grid_prices = {g.lower_price, px("100"), g.upper_price};
        g.per_grid_shares = Shares::of(10);
        g.initial_buy_done = true;
        for (std::size_t i = 0; i < 2; ++i) {
            auto& lv = g.levels.emplace_back();
            lv.index = static_cast<std::int64_t>(i);
            lv.buy_price = g.grid_prices[i];
            lv.sell_price = g.grid_prices[i + 1];
        }
        g.levels.back().holding_shares = b.total_shares;
        g.levels.back().entry_price = b.avg_cost;
        if (mode == "sl") g.stop_loss_price = px("94");
        if (mode == "tp") g.take_profit_price = px("106");
        e.ledger->save_bot(b, e.ctx->now_iso());
        e.terminal(b, Action::Buy, 0);
        m4b::set_quote(e, b.symbol, mode == "sl" ? "93" : "107");
        if (mode == "manual_exit") (void)engine::arm_classic_grid_manual_exit(*e.ctx, *e.gw, b.id, "exit");
        else (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, b.id);
        REQUIRE(e.mock->placed.size() == 1);
        CHECK(e.mock->placed.front().quantity == b.total_shares);
        CHECK(e.mock->placed.front().action == Action::Sell);
        CHECK(e.mock->cancel_calls == 0);
        const char* fill_px = mode == "sl" ? "93" : "107";
        const auto exit1 = e.ledger->list_orders(10).front();
        (void)engine::process_single_order_update(*e.ctx, e.echo(exit1, TradeStatus::Filled, 10, fill_px));
        (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, b.id);
        const auto mid = e.ledger->get_bot(b.id).value();
        CHECK(mid.total_shares == Shares{}); CHECK(mid.classic_grid->exit_reason == "classic_grid_" + mode);
        CHECK(mid.classic_grid->exit_active); CHECK_FALSE(mid.is_paused);
        const auto late = e.ledger->get_order_by_id("observed").value();
        (void)engine::process_single_order_update(*e.ctx, e.echo(late, TradeStatus::Cancelled, 3, "100"));
        CHECK(e.ledger->get_bot(b.id)->total_shares == Shares::of(3));
        (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, b.id);
        REQUIRE(e.mock->placed.size() == 2); CHECK(e.mock->placed.back().quantity == Shares::of(3));
        const auto exit2 = e.ledger->list_orders(10).front();
        (void)engine::process_single_order_update(*e.ctx, e.echo(exit2, TradeStatus::Filled, 3, fill_px));
        (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, b.id);
        const auto done = e.ledger->get_bot(b.id).value();
        CHECK(done.total_shares == Shares{}); CHECK_FALSE(done.classic_grid->exit_active); CHECK(done.is_paused);
    }
}

struct TwSale {
    m4capi::Rig rig;
    std::shared_ptr<m4a::MockBroker> mock = std::make_shared<m4a::MockBroker>(BrokerType::PaperTw);
    int shares;

    template<class F>
    void account(F fn) {
        (void)rig.srv->manager().actor(BrokerType::PaperTw).post_sync([&](engine::EngineContext& e, engine::OrderGateway&) {
            fn(e);
            return 0;
        });
    }

    explicit TwSale(int quantity = 2100) : shares(quantity) {
        mock->clock = &rig.srv->context().clock;
        mock->limits = {px("90"), px("110")};
        mock->quotes["2317"] = mock->refs["2317"] = px("100");
        Account seed(BrokerType::PaperTw);
        const auto b = seed.stock(shares);
        account([&](engine::EngineContext& e) {
            e.replace_broker(mock);
            e.save_pools(seed.ctx->pools());
            e.db().save_bot(b, e.now_iso());
            auto o = m4a::draft(b.symbol, Action::Buy, 1000, "100");
            o.id = "today";
            o.broker_order_id = "today-ack";
            o.broker_type = e.account();
            o.status = OrderStatus::Filled;
            o.bot_id = b.id;
            o.leg_type = LegType::ManualBot;
            o.cycle_count = b.cycle_count;
            o.filled_quantity = o.quantity;
            o.fill_price = b.avg_cost;
            o.notional_usd = o.cum_filled_value_usd = notional(b.avg_cost, o.quantity);
            o.updated_at = o.created_at = e.now_iso();
            e.db().save_order(o);
            storage::OrderFill f{"today-fill", o.id, o.broker_order_id, b.symbol, "BUY", o.quantity, o.quantity,
                                 b.avg_cost, o.notional_usd, Money{}, o.created_at, {}, {}, {}, {}};
            REQUIRE(e.db().record_order_fill(f));
        });
    }

    auto sell() {
        return rig.post("/api/bots/r31/manual-order", {{"action", "SELL"}, {"quantity", shares}},
                        "paper_tw", m4capi::idem("r31-sale"));
    }

    void confirm(const std::string& broker_id, TradeStatus status) {
        account([&](engine::EngineContext& e) {
            const auto o = e.db().get_order_by_broker_id(broker_id).value();
            BrokerTradeStatus u;
            u.broker_order_id = broker_id;
            u.symbol = o.symbol;
            u.order_qty = o.quantity;
            u.action = Action::Sell;
            u.has_action = true;
            u.order_datetime_ms = e.now_ms();
            u.status = status;
            (void)engine::process_single_order_update(e, u);
        });
    }
};

TEST_CASE("R31 second-leg terminal confirmation wakes the accepted leg before the marker is retired") {
    for (const auto terminal : {TradeStatus::Rejected, TradeStatus::Cancelled}) {
        TwSale r;
        r.mock->results.push_back(m4a::result(OrderOutcome::Submitted, "common"));
        r.mock->results.push_back(m4a::result(OrderOutcome::Unknown, "odd", "timeout", BrokerErrorCode::OutcomeUnknown));
        CHECK(r.sell().status == 400);
        r.account([](engine::EngineContext& e) {
            REQUIRE(e.db().list_compensation_orders().empty());
            const auto o = e.db().get_order_by_broker_id("odd").value();
            const auto wake = Json::parse(e.db().get_kv("deferred_t1_plan:" + o.id).value());
            CHECK(wake.at("last_accepted_order_id") == e.db().get_order_by_broker_id("common")->id);
            CHECK(wake.at("t1_rem_qty") == 0);
        });
        r.confirm("odd", terminal);
        r.account([&](engine::EngineContext& e) {
            CHECK(e.db().get_order_by_broker_id("odd")->status ==
                  (terminal == TradeStatus::Rejected ? OrderStatus::Rejected : OrderStatus::Cancelled));
            const auto rows = e.db().list_compensation_orders("queued");
            REQUIRE(rows.size() == 1);
            CHECK(rows.front().quantity == Shares::of(1000));
            CHECK(rows.front().intent_id == "r31-sale|t1");
            CHECK(rows.front().rolled_order_ids.empty());
            CHECK(e.db().list_kv_prefix("deferred_t1_plan:").empty());
        });
        r.confirm("odd", terminal);
        const auto replay = r.sell();
        REQUIRE_MESSAGE(replay.status == 200, replay.raw.body);
        CHECK(replay.json.at("t1_queued_quantity") == 1000);
        CHECK(replay.json.at("failed_quantity") == 100);
        CHECK(r.mock->place_calls == 2);
    }
}

TEST_CASE("R31 500100 same-day shares persist the 100-share third leg through an interrupted second leg") {
    for (bool interrupted : {false, true}) {
        TwSale r(501100);
        std::vector<Json> snapshots;
        std::string anchor;
        r.account([&](engine::EngineContext& e) {
            e.before_place_hook = [&](const OrderRecord& o) {
                if (anchor.empty()) anchor = o.id;
                snapshots.push_back(Json::parse(e.db().get_kv("deferred_t1_plan:" + anchor).value()));
            };
        });
        r.mock->results.push_back(m4a::result(OrderOutcome::Submitted, "first"));
        if (interrupted)
            r.mock->results.push_back(m4a::result(OrderOutcome::Unknown, "second", "timeout", BrokerErrorCode::OutcomeUnknown));
        const auto reply = r.sell();
        REQUIRE_MESSAGE(reply.status == (interrupted ? 400 : 200), reply.raw.body);
        REQUIRE(snapshots.size() == (interrupted ? 2U : 3U));
        REQUIRE(r.mock->placed.size() == snapshots.size());
        CHECK(r.mock->placed[0].quantity == Shares::of(499000));
        CHECK(r.mock->placed[1].quantity == Shares::of(1000));
        CHECK(snapshots.at(0).at("today_rem_qty") == 1100);
        CHECK(snapshots.at(1).at("today_rem_qty") == 100);
        CHECK(snapshots.at(1).at("today_receipt").at("compensation").at("quantity") == 100);
        CHECK(snapshots.at(1).at("t1_rem_qty") == 1000);
        if (interrupted) {
            r.confirm("second", TradeStatus::Submitted);
        } else {
            CHECK(r.mock->placed[2].quantity == Shares::of(100));
            CHECK(snapshots.at(2).at("today_rem_qty") == 0);
            CHECK(snapshots.at(2).at("today_receipt").is_null());
        }
        const auto replay = r.sell();
        REQUIRE_MESSAGE(replay.status == 200, replay.raw.body);
        CHECK(replay.json.at("sent_quantity") == (interrupted ? 500000 : 500100));
        CHECK(replay.json.at("t1_queued_quantity") == 1000);
        if (interrupted) CHECK(replay.json.at("today_queued_quantity") == 100);
        CHECK(replay.json.at("failed_quantity") == 0);
        CHECK(replay.json.at("partial_failure") == false);
        CHECK(r.mock->placed.size() == snapshots.size());
    }
}

TEST_CASE("R31 HTTP replay never reports today's queued odd lot as failed and updates after cancellation") {
    TwSale r;
    r.mock->results.push_back(m4a::result(OrderOutcome::Unknown, "first", "timeout", BrokerErrorCode::OutcomeUnknown));
    REQUIRE(r.sell().status == 400);
    r.confirm("first", TradeStatus::Submitted);
    for (bool cancelled : {false, true}) {
        const auto replay = r.sell();
        REQUIRE_MESSAGE(replay.status == 200, replay.raw.body);
        const auto& j = replay.json;
        CHECK(j.at("requested_quantity") == 1100);
        CHECK(j.at("sent_quantity") == 1000);
        CHECK(j.at("uncertain_quantity") == 0);
        CHECK(j.at("today_queued_quantity") == (cancelled ? 0 : 100));
        CHECK(j.at("failed_quantity") == (cancelled ? 100 : 0));
        CHECK(j.at("partial_failure") == cancelled);
        CHECK(j.at("t1_queued_quantity") == 1000);
        if (!cancelled) {
            CHECK(j.value("message", "").find("未送出") == std::string::npos);
            r.account([&](engine::EngineContext& e) {
                (void)engine::cancel_compensation_order(e, j.at("today_compensation").at("id").get<std::string>());
            });
        }
    }
    CHECK(r.mock->place_calls == 1);
}

TEST_CASE("R31 healthy periodic sync restores flat and nested sales once and both independent children dispatch") {
    for (bool nested : {false, true}) {
        CAPTURE(nested);
        Account e(BrokerType::PaperTw);
        const auto b = e.stock(2100);
        auto o = m4a::draft(b.symbol, Action::Sell, 1000, "98");
        o.id = "first";
        o.broker_order_id = "first-ack";
        o.broker_type = e.ctx->account();
        o.bot_id = b.id;
        o.status = OrderStatus::Submitted;
        o.leg_type = LegType::ManualBot;
        o.cycle_count = b.cycle_count;
        o.tif = storage::TifType::Rod;
        o.idempotency_key = "split|twleg|0";
        o.submitted_et_date = e.ctx->session().et_date_str;
        o.updated_at = o.created_at = e.ctx->now_iso();
        e.ledger->save_order(o);
        Json plan{{"key", "split"}, {"bot_id", b.id}, {"symbol", b.symbol}, {"cycle_count", b.cycle_count},
                  {"target_et_date", "2026-12-16"}, {"order_type", "LMT"}, {"tif", "ROD"}, {"limit_price", 98},
                  {"min_sell_floor_price", 97}, {"today_rem_qty", 100}, {"t1_rem_qty", 1000}};
        if (nested) {
            for (bool today : {true, false}) {
                QueuedCompensationOrder c;
                c.id = today ? "split-today" : "split-t1";
                c.bot_id = b.id;
                c.symbol = b.symbol;
                c.cycle_count = b.cycle_count;
                c.source = storage::CompSource::Bot;
                c.action = o.action;
                c.leg_type = LegType::ManualBot;
                c.tif = o.tif;
                c.quantity = Shares::of(today ? 100 : 1000);
                c.target_et_date = today ? "2026-12-15" : "2026-12-16";
                c.original_trigger_price = o.limit_price;
                c.wait_code = today ? "" : "t1_locked";
                c.created_at = o.created_at;
                c.rolled_order_ids = {o.id};  // Older nested receipt, also needs normalization.
                plan[today ? "today_receipt" : "receipt"] = Json{{"compensation", storage::codec::encode_comp(c)}};
            }
        }
        const auto marker = "deferred_t1_plan:" + o.id;
        e.ledger->set_kv(marker, plan.dump(), e.ctx->now_iso());
        (void)engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Filled, 1000, "100"), Money{});
        REQUIRE(e.current(o).status == OrderStatus::Filled);
        REQUIRE(e.current(o).filled_quantity == o.quantity);
        REQUIRE(e.ledger->get_kv(marker));
        e.reopen();
        e.mock->healthy = false;
        (void)engine::sync_broker_orders(*e.ctx, true);
        CHECK(e.ledger->list_compensation_orders().empty());
        e.mock->healthy = true;
        for (int i = 0; i < 2; ++i) (void)engine::sync_broker_orders(*e.ctx, true);
        CHECK_FALSE(e.ledger->get_kv(marker));
        const auto restored = e.ledger->list_compensation_orders("queued");
        REQUIRE(restored.size() == 2);
        for (const auto& c : restored) {
            CHECK(c.rolled_order_ids.empty());
            CHECK(c.quantity == Shares::of(c.intent_id == "split|today_rem" ? 100 : 1000));
        }
        for (int day : {0, 1}) {
            if (day) e.clock.advance_ms(kMsPerDay);
            for (int i = 0; i < 2; ++i) (void)engine::process_compensation_queue(*e.ctx, *e.gw, true);
            REQUIRE(e.mock->place_calls == day + 1);
            CHECK(e.mock->placed.back().action == Action::Sell);
            CHECK(e.mock->placed.back().quantity == Shares::of(day ? 1000 : 100));
        }
        CHECK(e.ledger->list_compensation_orders("executed").size() == 2);
        CHECK(e.ledger->list_compensation_orders("queued").empty());
    }
}

etf::LegArgs leg_args(const storage::BotConfig& b) {
    etf::LegArgs a;
    a.index = 1;
    a.basket_id = "basket";
    a.symbol = b.symbol;
    a.quantity = Shares::of(10);
    a.ref_price = px("100");
    a.idempotency_key = "fire|" + a.symbol;
    return a;
}

TEST_CASE("R31 ETF compensation cancellation at claim, during processing and just before exchange dispatch") {
    for (int stage : {0, 1, 2, 3}) {
        CAPTURE(stage);
        Account e;
        const auto b = e.fund(true);
        (void)etf::queue_etf_gaps(*e.ctx, b.id);
        const auto queued = e.ledger->list_compensation_orders("queued");
        REQUIRE(queued.size() == 1);
        const auto c = queued.front();
        REQUIRE(c.intent_id);
        const auto retire = [&] { e.ledger->set_kv("comp_rem_cancelled:" + *c.intent_id, "1", e.ctx->now_iso()); };
        if (stage == 0) retire();
        if (stage == 1 || stage == 2) {
            REQUIRE(e.ledger->claim_compensation_order(c.id, CompStatus::Queued));
            auto live = e.ledger->get_compensation_order(c.id).value();
            REQUIRE(live.status == CompStatus::Processing);
            if (stage == 1) {
                live.status = CompStatus::CancelledUser;
                e.ledger->save_compensation_order(live, e.ctx->now_iso());
            } else retire();
            auto a = leg_args(b);
            a.comp_id = c.id;
            std::vector<engine::EngineEvent> events;
            CHECK_THROWS_AS(etf::execute_etf_bot_leg(*e.ctx, *e.gw, b, a, events), engine::EngineError);
        } else {
            bool reached = false;
            e.ctx->before_place_hook = [&](const OrderRecord& o) {
                reached = o.comp_id == c.id && e.ledger->get_compensation_order(c.id)->status == CompStatus::Processing;
                retire();
            };
            (void)etf::process_etf_bot_compensations(*e.ctx, *e.gw, true);
            CHECK(reached == (stage == 3));
            CHECK(e.ledger->get_compensation_order(c.id)->status == CompStatus::CancelledUser);
        }
        CHECK(e.ledger->find_orders_by_comp_id(c.id).empty());
        CHECK(e.ledger->list_compensation_orders("queued").empty());
        CHECK(e.mock->place_calls == 0);
    }
}

TEST_CASE("R31 stock and explicit spot dispatch retire descendants before claiming") {
    for (bool spot : {false, true}) {
        Account e;
        const auto b = e.stock(10);
        QueuedCompensationOrder c;
        c.id = "parent-rem-retry";
        c.symbol = b.symbol;
        c.action = spot ? Action::Buy : Action::Sell;
        c.source = spot ? storage::CompSource::Spot : storage::CompSource::Bot;
        if (!spot) {
            c.bot_id = b.id;
            c.leg_type = LegType::ManualBot;
            c.cycle_count = b.cycle_count;
        }
        c.quantity = Shares::of(5);
        c.original_trigger_price = px("100");
        e.ledger->save_compensation_order(c, e.ctx->now_iso());
        e.ledger->set_kv("comp_rem_cancelled:parent", "1", e.ctx->now_iso());
        if (spot) {
            CHECK_THROWS_AS(engine::execute_queued_spot(*e.ctx, *e.gw, c.id), engine::EngineError);
        } else (void)engine::process_compensation_queue(*e.ctx, *e.gw, true);
        CHECK(e.ledger->get_compensation_order(c.id)->status == CompStatus::CancelledUser);
        CHECK(e.mock->place_calls == 0);
    }
}

TEST_CASE("R31 a late buy cannot reverse a cycle closed by a sell without verified execution time") {
    Account e(BrokerType::ShioajiLive);
    const auto b = e.stock();
    const auto initial = e.add("initial", 10, "100", OrderStatus::Submitted, Action::Buy, b.id);
    (void)engine::process_single_order_update(*e.ctx, e.echo(initial, TradeStatus::Filled, 10, "100"), Money{});
    const auto late = e.add("late", 10, "120", OrderStatus::NeedsReview, Action::Buy, b.id);
    const auto when = e.ctx->now_ms() + 1000;
    e.clock.advance_ms(2000);
    const auto sale = e.add("close", 10, "130", OrderStatus::Submitted, Action::Sell, b.id);
    (void)engine::process_single_order_update(*e.ctx, e.echo(sale, TradeStatus::Filled, 10, "130"), Money{});
    REQUIRE(e.ledger->get_bot(b.id)->cycle_count == 2);
    REQUIRE(e.ledger->get_kv("unverified_fill_time:" + sale.id));
    const auto snapshot = e.ledger->get_kv("cycle_close:" + b.id);
    REQUIRE(snapshot);
    e.reopen();
    const auto cash = e.cash();
    engine::CaptureDeltas cap;
    cap.fill_created_at_override = format_iso_utc(when);
    cap.sync_report_qty = late.quantity;
    (void)engine::process_single_order_update(*e.ctx, e.echo(late, TradeStatus::Filled, 10, "120"), Money{}, &cap);
    CHECK(e.current(late).status == OrderStatus::NeedsReview);
    CHECK(e.ledger->list_order_fills(late.id).empty());
    CHECK(e.ledger->get_bot(b.id)->cycle_count == 2);
    CHECK(e.ledger->get_kv("cycle_close:" + b.id) == snapshot);
    CHECK(e.current(sale).booked_realized_profit_usd == money("300"));
    CHECK(e.cash() == cash);
}

TEST_CASE("R31 permanent ETF refusal persists before basket bookkeeping and a legacy gap scan repairs missing halts") {
    Account e;
    auto b = e.fund(true);
    e.mock->results.push_back(m4a::result(OrderOutcome::Rejected, "permanent", "券商拒單"));
    std::vector<engine::EngineEvent> events;
    const auto leg = etf::execute_etf_bot_leg(*e.ctx, *e.gw, b, leg_args(b), events);
    REQUIRE(leg.status == "rejected");
    e.reopen();  // The route never reached record_etf_send.
    auto rejected = e.ledger->get_order_by_broker_id("permanent").value();
    REQUIRE(rejected.status == OrderStatus::Rejected);
    b = e.ledger->get_bot(b.id).value();
    CHECK(b.tranches[0].etf_legs[0].halt_reason == etf::kHaltRejectPermanent);
    rejected.leg_index = 0;  // Simulate an old row without the tranche index.
    e.ledger->save_order(rejected);
    b.tranches[0].etf_legs[0].halt_reason.clear();
    e.ledger->save_bot(b, e.ctx->now_iso());
    (void)etf::queue_etf_gaps(*e.ctx, b.id);
    CHECK(e.ledger->get_bot(b.id)->tranches[0].etf_legs[0].halt_reason == etf::kHaltRejectPermanent);
    CHECK(e.ledger->list_compensation_orders().empty());
    CHECK(e.mock->place_calls == 1);
}

TEST_CASE("R31 interrupted transient rejection replays as a pending gap, including after the close") {
    for (bool closed : {false, true}) {
        Account e;
        e.settings.enforce_rth_in_paper = true;
        const auto b = e.fund(true);
        e.mock->results.push_back(m4a::result(OrderOutcome::Rejected, "transient", "系統維護中"));
        std::vector<engine::EngineEvent> events;
        const auto leg = etf::execute_etf_bot_leg(*e.ctx, *e.gw, b, leg_args(b), events);
        REQUIRE(leg.reject_category == RejectCategory::SystemMaintenance);
        REQUIRE(e.ledger->list_compensation_orders().empty());
        e.reopen();
        if (closed) e.clock.set_utc_ms(ny("2026-12-15", 18, 0));
        const auto replay = etf::replay_manual_etf_trigger(*e.ctx, b.id, Action::Buy, "fire");
        REQUIRE(replay);
        CHECK(replay->at("etf_basket") == true);
        CHECK(replay->at("has_pending_gap_intent") == true);
        CHECK(replay->at("queued") == !closed);
        CHECK(replay->at("queued_shares") == (closed ? 0 : 10));
        e.clock.set_utc_ms(ny("2026-12-16", 10, 0));
        for (int i = 0; i < 2; ++i)
            CHECK(etf::replay_manual_etf_trigger(*e.ctx, b.id, Action::Buy, "fire")->at("queued_comp_ids").size() == 1);
        CHECK(e.ledger->list_compensation_orders().size() == 1);
        CHECK(e.mock->place_calls == 1);
    }
}

TEST_CASE("R31 mixed basket receipts track the last retry even when the old receipt omitted IDs") {
    Account e;
    const auto b = e.fund();
    e.mock->results.push_back(m4a::result(OrderOutcome::Submitted, "sent"));
    e.mock->results.push_back(m4a::result(OrderOutcome::Rejected, "retry", "系統維護中"));
    auto r = etf::place_manual_etf_bot_order(*e.ctx, *e.gw, b, Action::Buy, {}, {}, {}, "mixed");
    REQUIRE(r.at("sent_quantity").get<int>() > 0);
    REQUIRE(r.at("rejected_count") == 1);
    REQUIRE(r.at("queued_comp_ids").size() == 1);
    REQUIRE(r.at("legs").at(1).at("retry_queued") == true);
    const auto id = r.at("queued_comp_ids").at(0).get<std::string>();
    r.erase("queued_comp_ids");
    storage::save_idempotency_result(*e.ledger, "mixed", {{"kind", "manual_bot"}, {"result", r}}, e.ctx->now_iso());
    (void)engine::cancel_compensation_order(*e.ctx, id);
    e.reopen();
    const auto replay = etf::place_manual_etf_bot_order(*e.ctx, *e.gw, b, Action::Buy, {}, {}, {}, "mixed");
    CHECK(replay.at("queued") == false);
    CHECK(replay.at("queued_comp_ids").empty());
    CHECK(replay.at("queued_shares") == 0);
    CHECK(replay.at("legs").at(1).at("retry_queued") == false);
    CHECK(replay.at("sent_quantity") == r.at("sent_quantity"));
    CHECK(e.mock->place_calls == 2);
}

TEST_CASE("R31 working evidence preserves quarantine for all pending cancellation intents") {
    for (int field : {0, 1, 2, 3}) {
        CAPTURE(field);
        Account e(BrokerType::ShioajiLive);
        auto o = e.add("uncertain", 10, "100", OrderStatus::NeedsReview);
        if (field == 0) o.cancel_attempts = 1;
        if (field == 1) o.closure_cancel_date = e.ctx->session().et_date_str;
        if (field == 2) o.mkt_reprice_requested = true;
        if (field == 3) o.user_cancel_requested = true;
        e.ledger->save_order(o);
        const auto key = "unverified_cancel:" + o.id;
        e.ledger->set_kv(key, e.ctx->now_iso(), e.ctx->now_iso());
        (void)engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Submitted));
        CHECK(e.ledger->get_kv(key));
        CHECK(e.current(o).status == OrderStatus::NeedsReview);
    }
}

TEST_CASE("R31 executed compensation retains the planned quantity across reload, remainder starts unplanned") {
    Account e(BrokerType::PaperTw);
    QueuedCompensationOrder c;
    c.id = "trimmed";
    c.symbol = "2317";
    c.action = Action::Sell;
    c.quantity = Shares::of(2100);
    c.planned_exec_qty = Shares::of(1100);
    c.status = CompStatus::Processing;
    e.ledger->save_compensation_order(c, e.ctx->now_iso());
    REQUIRE(engine::finalize_executed_with_shortfall(*e.ctx, c, Shares::of(1100), Shares::of(1000), "split", false));
    e.reopen();
    const auto done = e.ledger->get_compensation_order(c.id).value();
    CHECK(done.status == CompStatus::Executed);
    CHECK(done.planned_exec_qty == Shares::of(1100));
    const auto rem = e.ledger->get_compensation_order(c.id + "-rem").value();
    CHECK(rem.quantity == Shares::of(100));
    CHECK_FALSE(rem.planned_exec_qty);
}

TEST_CASE("R31 deep dip continuation requires a strictly positive first execution anchor") {
    Account e;
    auto b = e.fund();
    b.tranches[0].status = TrancheStatus::Filled;
    b.tranches[0].filled_shares = b.tranches[0].planned_shares;
    b.t1_anchor_price = Px{};
    e.ledger->save_bot(b, e.ctx->now_iso());
    (void)etf::evaluate_etf_bot(*e.ctx, *e.gw, b.id);
    CHECK_FALSE(e.ledger->get_bot(b.id)->tranches[1].etf_fired_date);
    CHECK(e.mock->place_calls == 0);
}

TEST_CASE("R31 manual bot limit sell comp preserves min_sell_floor_price and respects TW band wait") {
    auto mk_comp = [](const storage::BotConfig& b, const std::string& id, int qty, const std::string& dt) {
        QueuedCompensationOrder c;
        c.id = id; c.source = storage::CompSource::Bot; c.bot_id = b.id; c.bot_name = b.name; c.symbol = b.symbol;
        c.action = Action::Sell; c.order_type = storage::OrderKind::Lmt; c.leg_type = LegType::ManualBot;
        c.cycle_count = b.cycle_count; c.quantity = Shares::of(qty); c.original_trigger_price = px("100");
        c.min_sell_floor_price = px("100"); c.tif = storage::TifType::Rod; c.target_et_date = dt;
        return c;
    };
    for (int qty : {1000, 200}) {
        Account e(BrokerType::PaperTw); auto b = e.stock(qty);
        e.mock->refs[b.symbol] = px("98"); m4b::set_quote(e, b.symbol, "98");
        e.ledger->save_compensation_order(mk_comp(b, "comp-mb-floor", qty, e.ctx->session().et_date_str), e.ctx->now_iso());
        (void)engine::process_compensation_queue(*e.ctx, *e.gw, true);
        REQUIRE(e.mock->placed.size() == 1); CHECK(e.ledger->list_orders(10).front().limit_price >= px("100"));
    }
    Account bw(BrokerType::PaperTw); auto b = bw.stock(1000);
    bw.mock->limits = {px("81"), px("99")}; bw.mock->refs[b.symbol] = px("90"); m4b::set_quote(bw, b.symbol, "90");
    auto c = mk_comp(b, "comp-mb-band", 1000, bw.ctx->session().et_date_str);
    bw.ledger->save_compensation_order(c, bw.ctx->now_iso());
    (void)engine::process_compensation_queue(*bw.ctx, *bw.gw, true);
    CHECK(bw.mock->placed.empty()); CHECK(bw.ledger->get_compensation_order(c.id)->wait_code == "band_wait");
}

TEST_CASE("R31 natural EOD expiry preserves first leg roll and independent split children atomically") {
    for (int mode : {0, 1, 2}) {  // 0=broker EOD cancel, 1=local expire_order_after_close, 2=user cancel
        CAPTURE(mode); Account e(BrokerType::PaperTw); auto b = e.stock(2100);
        auto leg0 = m4a::draft(b.symbol, Action::Sell, 1000, "100");
        leg0.id = "eod-leg0"; leg0.broker_order_id = "leg0"; leg0.broker_type = e.ctx->account(); leg0.bot_id = b.id;
        leg0.leg_type = LegType::ManualBot; leg0.cycle_count = b.cycle_count; leg0.idempotency_key = "eod-k|twleg|0";
        leg0.status = OrderStatus::Submitted; leg0.submitted_et_date = leg0.effective_et_date = "2026-12-15";
        leg0.tif = storage::TifType::Rod; leg0.updated_at = leg0.created_at = e.ctx->now_iso();
        if (mode == 2) leg0.user_cancel_requested = true;
        e.ledger->save_order(leg0, true);
        Json plan = {{"order_id", leg0.id}, {"bot_id", b.id}, {"symbol", b.symbol}, {"cycle_count", b.cycle_count},
                     {"key", "eod-k"}, {"today_rem_qty", 100}, {"t1_rem_qty", 1000}, {"target_et_date", "2026-12-16"}};
        e.ledger->set_kv("deferred_t1_plan:" + leg0.id, plan.dump(), e.ctx->now_iso());
        e.clock.set_utc_ms(m4a::tpe("2026-12-15", 14, 0));
        if (mode == 1) (void)engine::expire_order_after_close(*e.ctx, leg0, "eod");
        else {
            BrokerTradeStatus u; u.broker_order_id = "leg0"; u.symbol = b.symbol; u.order_qty = leg0.quantity;
            u.action = Action::Sell; u.has_action = true; u.order_datetime_ms = e.ctx->now_ms(); u.status = TradeStatus::Cancelled;
            (void)engine::process_single_order_update(*e.ctx, u);
        }
        CHECK_FALSE(e.ledger->get_kv("deferred_t1_plan:" + leg0.id));
        std::int64_t total_q = 0;
        for (const auto& c : e.ledger->list_compensation_orders(std::string("queued"), 20)) total_q += c.quantity.count();
        CHECK(total_q == (mode == 2 ? 0 : 2100));
    }
}

TEST_CASE("R31 legacy queued independent split comp survives leg0 full fill while true rolled comp cancels") {
    Account e(BrokerType::PaperTw); auto b = e.stock(2000);
    auto leg0 = m4a::draft(b.symbol, Action::Sell, 1000, "100");
    leg0.id = "ord-leg0"; leg0.broker_order_id = "b-leg0"; leg0.bot_id = b.id; leg0.leg_type = LegType::ManualBot;
    leg0.cycle_count = b.cycle_count; leg0.idempotency_key = "req-s|twleg|0"; leg0.status = OrderStatus::Filled;
    leg0.filled_quantity = Shares::of(1000); leg0.updated_at = leg0.created_at = e.ctx->now_iso();
    e.ledger->save_order(leg0);
    QueuedCompensationOrder legacy;
    legacy.id = "comp-leg-t1"; legacy.source = storage::CompSource::Bot; legacy.bot_id = b.id; legacy.symbol = b.symbol;
    legacy.action = Action::Sell; legacy.leg_type = LegType::ManualBot; legacy.cycle_count = b.cycle_count;
    legacy.quantity = Shares::of(1000); legacy.original_trigger_price = px("100"); legacy.min_sell_floor_price = px("100");
    legacy.intent_id = "req-s|t1"; legacy.rolled_order_ids = {leg0.id}; legacy.target_et_date = e.ctx->session().et_date_str;
    QueuedCompensationOrder rolled = legacy;
    rolled.id = "intent-ord-leg0-d1"; rolled.intent_id = "intent-ord-leg0"; rolled.intent_days_used = 1;
    e.ledger->save_compensation_order(legacy, e.ctx->now_iso()); e.ledger->save_compensation_order(rolled, e.ctx->now_iso());
    (void)engine::process_compensation_queue(*e.ctx, *e.gw, true);
    CHECK(e.ledger->get_compensation_order(rolled.id)->status == CompStatus::CancelledUser);
    CHECK(e.ledger->get_compensation_order(legacy.id)->status == CompStatus::Executed);
}
}  // namespace
