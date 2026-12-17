// Wave R18 engine, storage and HTTP regressions. All orders and broker observations are synthetic.
#include "m5fix_orders_support.hpp"
#include "engine/close_out.hpp"
#include "engine/comp_queue.hpp"
#include "engine/working_evidence.hpp"
#include "engine/tentative_price.hpp"
#include "storage/codec_order.hpp"
#include "storage/schema.hpp"
#include "m4c_api_support.hpp"
#include <future>
#include <chrono>
#include "engine/etf/etf_crud.hpp"
#include "engine/etf/etf_trade.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_updates.hpp"
#include "engine/pools.hpp"
#include "engine/reconcile.hpp"
#include "engine/review_resolution.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/spot_orders.hpp"
#include "storage/idempotency.hpp"

using namespace gt;
using namespace gt::broker;
using core::Action;
using core::BrokerType;
using core::Money;
using core::OrderStatus;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;

#include "native_order_book.hpp"

static BrokerTradeStatus official_price(BrokerTradeStatus t, const char* price, bool corroborated = false) {
    t.exact_avg_fill_price = m4a::ratio(price);
    t.price_corroborated = corroborated;
    return t;
}
#include "engine/comp_exec.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/intents.hpp"
#include "engine/monitor.hpp"
#include "engine/order_sync.hpp"
#include "engine/unknown_orders.hpp"

TEST_SUITE("native_shioaji_r16_wave18_engine") {

TEST_CASE("R18 exact aggregate prices enforce both limits and correct a sub-display gross only once") {
    for (auto type : {BrokerType::ShioajiTwSim, BrokerType::ShioajiSim}) {
        for (auto side : {Action::Buy, Action::Sell}) {
            Book e(type);
            e.set_cash(money("500000"));
            const bool tw = type == BrokerType::ShioajiTwSim;
            const bool buy = side == Action::Buy;
            if (tw) e.clock.set_utc_ms(m4a::tpe("2026-12-08", 10, 0));
            auto o = e.add("exact", 1000, "100", OrderStatus::Submitted, side);
            if (tw) o.symbol = "2317";
            e.ledger->save_order(o);
            if (!buy) {
                storage::ManualPosition p;
                p.symbol = o.symbol;
                p.shares = o.quantity;
                p.avg_cost = px("90");
                p.total_cost_basis = money("90000");
                e.ledger->save_manual_position(p, e.ctx->now_iso());
            }
            auto t = e.echo(o, TradeStatus::Filled, 1000, "100");
            t.exact_avg_fill_price = m4a::ratio(buy ? "100.00001" : "99.99999");
            const auto initial = e.cash();
            (void)engine::process_single_order_update(*e.ctx, t, Money{});
            REQUIRE(e.current(o).status == OrderStatus::NeedsReview);
            CHECK(e.ledger->list_order_fills(o.id).empty());
            CHECK(e.cash() == initial);
            t.exact_avg_fill_price = m4a::ratio("100");
            (void)engine::process_single_order_update(*e.ctx, t, Money{});
            REQUIRE(e.current(o).notional_usd == money("100000"));
            const auto cash = e.cash();
            t.exact_avg_fill_price = m4a::ratio(buy ? "99.99996" : "100.00004");
        t.price_corroborated = true;
            REQUIRE(engine::conflicting_booked_price(e.current(o), t));
            for (int i = 0; i < 2; ++i) (void)engine::process_single_order_update(*e.ctx, t, Money{});
            CHECK(e.cash() == cash + money("0.04"));
            CHECK(e.current(o).notional_usd == money(buy ? "99999.96" : "100000.04"));
        }
    }
}

TEST_CASE("R18 no zero-share partial evidence or stale reconciliation after a failed refresh") {
    Book e;
    const auto o = e.add("zero");
    const std::string key = "intent_seen_working:" + o.id;
    e.ledger->set_kv(key, e.ctx->now_iso(), e.ctx->now_iso());
    auto update = e.echo(o, TradeStatus::PartiallyFilled);
    CHECK_FALSE(engine::is_affirmatively_working_trade(update));
    e.mock->set_status(o.broker_order_id, TradeStatus::PartiallyFilled, 10, 0, std::nullopt, "NVDA", Action::Buy);
    (void)engine::sync_broker_orders(*e.ctx, true);
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    CHECK_FALSE(e.ledger->get_kv(key));
    CHECK(e.ledger->get_kv("evidence_pending:" + o.id));
    CHECK_FALSE(e.ledger->get_kv("unverified_cancel:" + o.id));
    (void)engine::process_single_order_update(*e.ctx, official_price(e.echo(o, TradeStatus::PartiallyFilled, 3, "100"), "100"));
    CHECK(e.current(o).status == OrderStatus::PartiallyFilled);
    CHECK_FALSE(engine::outstanding_evidence(*e.ctx, e.current(o)));
    e.ctx->runtime().last_reconciliation = engine::Json{{"status", "matched"}, {"positions_verified", true}, {"last_sync_at", "verified"}};
    e.mock->sync_throws = true;
    engine::MonitorOptions options;
    options.subscriptions = false;
    options.broker_health = false;
    (void)engine::run_account_cycle(*e.ctx, *e.gw, options);
    const auto& report = e.ctx->runtime().last_reconciliation;
    CHECK(report.at("status") == "unavailable");
    CHECK(report.at("positions_verified") == false);
    CHECK(report.at("last_verified_at") == "verified");
    CHECK_FALSE(report.at("message").get<std::string>().empty());
}

TEST_CASE("R18 clean partial evidence clears a price quarantine but never an unresolved cancel") {
    for (bool cancelled : {true, false}) {
        Book e;
        auto o = e.add("recover");
        o.cancel_attempts = cancelled ? 1 : 0;
        e.ledger->save_order(o);
        auto bad = e.echo(o, TradeStatus::PartiallyFilled, 3, "111");
        (void)engine::process_single_order_update(*e.ctx, bad);
        REQUIRE(e.current(o).status == OrderStatus::NeedsReview);
        CHECK(e.ledger->get_kv("unverified_cancel:" + o.id).has_value() == cancelled);
        e.reopen();
        (void)engine::process_single_order_update(*e.ctx, official_price(e.echo(o, TradeStatus::PartiallyFilled, 3, "100"), "100"));
        CHECK(e.current(o).filled_quantity == Shares::of(3));
        CHECK(e.current(o).status == (cancelled ? OrderStatus::NeedsReview : OrderStatus::PartiallyFilled));
    }
}

namespace {
struct TaipeiBook : Book {
    explicit TaipeiBook(int h, int m) : Book(BrokerType::ShioajiTwSim) {
        clock.set_utc_ms(m4a::tpe("2026-12-08", h, m));
        set_cash(money("1000000"));
        mock->limits = {px("90"), px("110")};
        for (const auto* sym : {"2317", "2330"}) {
            mock->refs[sym] = px("100");
            m4b::set_quote(*this, sym, "100", h >= 9);
        }
    }
    engine::ManualOrderRequest market_order(storage::TifType tif) {
        engine::ManualOrderRequest r;
        r.symbol = "2317";
        r.quantity = Shares::of(1000);
        r.action = Action::Buy;
        r.tif = tif;
        r.order_type = storage::OrderKind::Mkt;
        r.idempotency_key = "r18-best-open";
        return r;
    }
};
}

TEST_CASE("R18 a quote crossing 13:25 cannot turn an immediate instruction into a resting limit") {
    for (auto tif : {storage::TifType::Ioc, storage::TifType::Fok}) {
        TaipeiBook e(13, 24);
        bool crossed = false;
        e.mock->quote_hook = [&](const std::string&) -> std::optional<feeds::Quote> {
            e.clock.set_utc_ms(m4a::tpe("2026-12-08", 13, 25));
            crossed = true;
            return std::nullopt;
        };
        try { (void)engine::place_spot_order(*e.ctx, *e.gw, e.market_order(tif)); }
        catch (const engine::EngineError&) {}
        REQUIRE(crossed);
        for (const auto& r : e.mock->placed) CHECK(r.tif == tif);
        for (const auto& o : e.ledger->list_orders(10)) CHECK(o.tif == tif);
    }
}

TEST_CASE("R18 delayed immediate BestOpen acknowledgement and persisted cancellation cannot create a replacement") {
    for (auto tif : {storage::TifType::Ioc, storage::TifType::Fok}) {
        TaipeiBook e(8, 40);
        auto r = e.market_order(tif);
        const auto queued = engine::place_spot_order(*e.ctx, *e.gw, r);
        REQUIRE(queued.at("queued") == true);
        e.clock.set_utc_ms(m4a::tpe("2026-12-08", 9, 5));
        m4b::set_quote(e, "2317", "100", true);
        e.mock->results.push_back(m4a::result(OrderOutcome::Submitted, "delayed"));
        (void)engine::process_compensation_queue(*e.ctx, *e.gw);
        REQUIRE(e.mock->placed.size() == 1);
        CHECK(e.mock->placed.front().tif == tif);
        auto o = e.ledger->list_orders(10).front();
        e.clock.set_utc_ms(m4a::tpe("2026-12-08", 9, 6));
        m4b::set_quote(e, "2317", "104", true);
        e.mock->set_status(o.broker_order_id, TradeStatus::Submitted, 1000, 0, std::nullopt, "2317", Action::Buy);
        (void)engine::sync_broker_orders(*e.ctx, true);
        o = e.current(o);
        REQUIRE(o.status == OrderStatus::Submitted);
        o.mkt_reprice_anchor_price = px("100");  // Simulate a persisted order from an earlier version.
        e.ledger->save_order(o);
        (void)engine::drive_open_mkt_reprices(*e.ctx, *e.gw);
        CHECK_FALSE(e.current(o).mkt_reprice_requested);
        CHECK(e.current(o).cancel_attempts == 0);
        o.status = OrderStatus::CancelPending;
        o.mkt_reprice_requested = true;
        e.ledger->save_order(o);
        e.reopen();
        e.mock->set_status(o.broker_order_id, TradeStatus::Cancelled, 1000, 0, std::nullopt, "2317", Action::Buy);
        (void)engine::sync_broker_orders(*e.ctx, true);
        REQUIRE(e.current(o).status == OrderStatus::Cancelled);
        for (int i = 0; i < 2; ++i) (void)engine::drive_open_mkt_reprices(*e.ctx, *e.gw);
        CHECK(e.mock->placed.size() == 1);
        CHECK(e.current(o).mkt_reprice_done);
    }
}

namespace {
namespace basket = engine::etf;
std::string tw_basket(TaipeiBook& e) {
    basket::CreateEtfRequest c;
    c.ticker = "WAVE";
    c.name = "測試籃子";
    c.constituents = {{"2317", m4a::ratio("50"), "", ""}, {"2330", m4a::ratio("50"), "", ""}};
    return basket::create_custom_etf(*e.ctx, c).at("id").get<std::string>();
}

void queue_tw_basket(TaipeiBook& e, const std::string& id, int first_qty) {
    for (int i = 0; i < 2; ++i) {
        storage::QueuedCompensationOrder c;
        c.id = "comp-basket-" + std::to_string(i);
        c.source = storage::CompSource::CustomEtf;
        c.bot_id = id;
        c.leg_type = storage::LegType::CustomEtf;
        c.leg_index = i;
        c.symbol = i ? "2330" : "2317";
        c.etf_basket_id = "basket";
        c.action = Action::Buy;
        c.original_trigger_price = px("100");
        c.quantity = Shares::of(i ? 10 : first_qty);
        c.tif = storage::TifType::Rod;
        (void)e.ledger->save_compensation_order(c, e.ctx->now_iso());
    }
}
}

TEST_CASE("R18 queued ETF split waits for authenticated working evidence across binding and restart") {
    for (bool missing_id : {true, false}) {
        CAPTURE(missing_id);
        TaipeiBook e(10, 0);
        const auto id = tw_basket(e);
        queue_tw_basket(e, id, 1200);
        const auto flush = [&] {
            (void)engine::reconcile_unknown_comps(*e.ctx);
            (void)basket::process_custom_etf_compensations(*e.ctx, *e.gw, true);
        };
        e.mock->results.push_back(missing_id ? m4a::result(OrderOutcome::Unknown, "")
                                            : m4a::result(OrderOutcome::Submitted, "bound"));
        flush();
        REQUIRE(e.mock->placed.size() == 1);
        auto o = e.ledger->list_orders(10).front();
        CHECK(o.quantity == Shares::of(1000));
        auto t = e.echo(o, TradeStatus::Unknown);
        t.broker_order_id = "bound";
        t.status_detail = kInactivePending;
        t.custom_field = tw_order_custom_field(o.id);
        t.limit_price = o.limit_price;
        if (missing_id) {
            e.mock->all_trades = {t};
            (void)engine::reconcile_unknown_orders(*e.ctx);
            CHECK(e.current(o).status != OrderStatus::Submitted);
        } else {
            flush();
            REQUIRE(e.mock->placed.size() == 1);
            (void)engine::process_single_order_update(*e.ctx, t);
        }
        REQUIRE(e.current(o).broker_order_id == "bound");
        e.reopen();
        flush();
        CHECK_FALSE(basket::confirmed_working_leg(*e.ctx, e.current(o)));
        REQUIRE(e.mock->placed.size() == 1);
        t.status = TradeStatus::Submitted;
        t.status_detail.clear();
        (void)engine::process_single_order_update(*e.ctx, t);
        REQUIRE(basket::confirmed_working_leg(*e.ctx, e.current(o)));
        e.set_cash(money("1"));
        flush();
        CHECK(e.mock->placed.size() == 1);
        e.set_cash(money("1000000"));
        flush();
        e.reopen();
        flush();
        REQUIRE(e.mock->placed.size() == 3);
        Shares a, b;
        for (const auto& r : e.mock->placed) {
            if (r.symbol.value() == "2317") a = a + r.quantity;
            if (r.symbol.value() == "2330") b = b + r.quantity;
        }
        CHECK(a == Shares::of(1200));
        CHECK(b == Shares::of(10));
    }
}

TEST_CASE("R18 preopening immediate ETF continuation is durable only for the original trading date") {
    for (bool tomorrow : {false, true}) {
        TaipeiBook e(8, 40);
        const auto id = tw_basket(e);
        basket::TradeRequest buy;
        buy.tif = storage::TifType::Rod;
        buy.budget = money("300000");
        buy.idempotency_key = "r18-preopen";
        e.mock->results.push_back(m4a::result(OrderOutcome::Submitted, "awaiting"));
        (void)basket::trade_custom_etf(*e.ctx, *e.gw, id, buy);
        REQUIRE(e.mock->placed.size() == 1);
        REQUIRE(e.ledger->get_kv("etf_resume:" + id));
        e.reopen();
        REQUIRE(basket::resume_pending_baskets(*e.ctx, *e.gw) == 0);
        const auto first = e.ledger->list_orders(10).front();
        (void)engine::process_single_order_update(*e.ctx, e.echo(first, TradeStatus::Submitted));
        e.clock.set_utc_ms(m4a::tpe(tomorrow ? "2026-12-09" : "2026-12-08", 9, 5));
        for (const auto* sym : {"2317", "2330"}) m4b::set_quote(e, sym, "100", true);
        const auto n = basket::resume_pending_baskets(*e.ctx, *e.gw);
        CHECK((n > 0) == !tomorrow);
        CHECK(basket::resume_pending_baskets(*e.ctx, *e.gw) == 0);
        CHECK_FALSE(e.ledger->get_kv("etf_resume:" + id));
    }
}

TEST_CASE("R18 materialize a proven opening execution and reject a forged prior principal before restoring") {
    Book e(BrokerType::Paper);
    auto o = e.add("legacy");
    (void)engine::process_single_order_update(*e.ctx, official_price(e.echo(o, TradeStatus::PartiallyFilled, 4, "100"), "100"), Money{});
    o = e.current(o);
    REQUIRE(o.filled_quantity == Shares::of(4));
    e.ledger->delete_order_fills_above(o.id, Shares{});
    o.legacy_without_fills = true;
    e.ledger->save_order(o);
    auto r = e.review(o);
    r.fill_price = px("100");
    r.fee = Money{};
    r.idempotency_key = "historical-topup";
    const auto original = e.cash();
    REQUIRE(engine::resolve_review_order(*e.ctx, r).at("ok") == true);
    e.reopen();
    REQUIRE(e.ledger->list_order_fills(o.id).size() == 2);
    const auto good = e.current(o);
    for (const auto* key : {"pre_manual_pos_json", "post_manual_pos_json"}) {
        auto snap = storage::codec::parse_json(*good.manual_fill_snapshot_json);
        snap.at(key)["pure_cost"] = 390;
        auto bad = good;
        bad.manual_fill_snapshot_json = storage::codec::python_json_dumps(snap);
        e.ledger->save_order(bad);
        const auto cash = e.cash();
        CHECK_THROWS_AS(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(bad)), engine::EngineError);
        CHECK(e.cash() == cash);
        CHECK(e.ledger->list_order_fills(o.id).size() == 2);
    }
    e.ledger->save_order(good);
    REQUIRE(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(good)).at("ok") == true);
    CHECK(e.cash() == original);
    REQUIRE(e.ledger->list_order_fills(o.id).size() == 1);
    CHECK(engine::booked_fills_match(e.current(o), e.ledger->list_order_fills(o.id)));
    CHECK(e.ledger->get_manual_position("NVDA")->pure_cost == money("400"));
}

namespace {
enum class Owner { Spot, Bot, Classic, Etf, EtfBot };
storage::OrderRecord sell_two(Book& e, Owner owner) {
    storage::BotConfig b;
    b.name = b.symbol = "NVDA";
    b.id = "holder";
    b.auto_reset_cycle = false;
    b.total_shares = Shares::of(1);
    b.avg_cost = px("1");
    b.total_cost_basis = money("1");
    b.pure_cost = money("1");
    b.budget_usd = money("1000");
    b.skim_ratio_pct = m4a::ratio("50");
    auto o = e.add("over", 2, "1", OrderStatus::Submitted, Action::Sell, owner == Owner::Spot ? "" : b.id);
    if (owner == Owner::Spot) {
        storage::ManualPosition p;
        p.symbol = b.symbol;
        p.shares = b.total_shares;
        p.avg_cost = b.avg_cost;
        p.total_cost_basis = b.total_cost_basis;
        p.pure_cost = b.pure_cost;
        e.ledger->save_manual_position(p, e.ctx->now_iso());
        return o;
    }
    if (owner == Owner::Classic) {
        b.strategy_type = storage::StrategyType::ClassicGrid;
        b.classic_grid.emplace();
        auto& grid = *b.classic_grid;
        grid.lower_price = px("1");
        grid.upper_price = px("3");
        grid.grid_count = 2;
        grid.per_grid_shares = Shares::of(1);
        grid.grid_prices = {px("1"), px("2"), px("3")};
        storage::ClassicGridLevel lv;
        lv.buy_price = px("1");
        lv.sell_price = px("2");
        lv.holding_shares = b.total_shares;
        lv.entry_price = b.avg_cost;
        grid.levels.push_back(lv);
        lv.index = 1;
        lv.buy_price = px("2");
        lv.sell_price = px("3");
        lv.holding_shares = {};
        lv.entry_price = {};
        grid.levels.push_back(lv);
    }
    if (owner == Owner::Etf || owner == Owner::EtfBot) {
        storage::EtfConstituent c;
        c.symbol = b.symbol;
        c.target_weight_pct = m4a::ratio("50");
        c.shares = b.total_shares;
        c.avg_cost = b.avg_cost;
        c.total_cost_basis = b.total_cost_basis;
        c.pure_cost = b.pure_cost;
        auto other = c;
        other.symbol = "AMD";
        storage::CustomEtf fund;
        fund.id = b.id;
        fund.name = fund.ticker = "BASK";
        fund.constituents = {c, other};
        if (owner == Owner::Etf) {
            e.ledger->save_custom_etf(fund, e.ctx->now_iso());
            o.leg_type = storage::LegType::CustomEtf;
            e.ledger->save_order(o);
            return o;
        }
        b.custom_etf_id = "fund";
        b.etf_constituents = fund.constituents;
        b.total_shares = Shares::of(2);
        b.total_cost_basis = money("2");
        b.pure_cost.reset();
    }
    e.ledger->save_bot(b, e.ctx->now_iso());
    return o;
}
}

TEST_CASE("R18 only one constituent share is owned even when aggregate holdings cover an overfill") {
    for (auto owner : {Owner::Etf, Owner::EtfBot, Owner::Classic, Owner::Bot, Owner::Spot}) {
        CAPTURE(static_cast<int>(owner));
        Book e(BrokerType::Paper);
        const auto o = sell_two(e, owner);
        auto r = e.review(o);
        r.fill_price = px("1");
        r.fee = money("4");
        r.idempotency_key = "signed-overfill";
        const auto cash = e.cash();
        REQUIRE(engine::resolve_review_order(*e.ctx, r).at("ok") == true);
        e.reopen();
        REQUIRE(e.cash() == cash - money("2"));
        const auto rows = e.ledger->list_order_fills(o.id);
        REQUIRE(rows.size() == 1);
        CHECK(rows.front().owned_qty == Shares::of(1));
        CHECK(rows.front().excess_qty == Shares::of(1));
        CHECK(rows.front().excess_cash_delta == money("-1"));
        const auto current = e.current(o);
        if (owner != Owner::Spot) CHECK(current.booked_realized_profit_usd == money("-2"));
        const auto snapshot = storage::codec::parse_json(*current.manual_fill_snapshot_json);
        CHECK(snapshot.at("owned_qty") == 1);
        CHECK(snapshot.at("excess_qty") == 1);
        CHECK(snapshot.at("excess_cash_delta") == -1);
        REQUIRE(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(current)).at("ok") == true);
        CHECK(e.cash() == cash);
        CHECK(e.ledger->list_order_fills(o.id).empty());
        if (owner == Owner::Etf) {
            const auto f = e.ledger->get_custom_etf(*o.bot_id).value();
            CHECK(f.constituents.front().shares == Shares::of(1));
            CHECK(f.fees_paid_usd.is_zero());
        } else if (owner == Owner::EtfBot) {
            const auto b = e.ledger->get_bot(*o.bot_id).value();
            CHECK(b.etf_constituents.front().shares == Shares::of(1));
            CHECK(b.total_shares == Shares::of(2));
        }
    }
}

TEST_CASE("R18 late overfill repricing credits all cash and realizes only the owned portion") {
    for (auto owner : {Owner::Etf, Owner::EtfBot, Owner::Classic, Owner::Bot, Owner::Spot}) {
        CAPTURE(static_cast<int>(owner));
        Book e;
        const auto o = sell_two(e, owner);
        const auto cash = e.cash();
        (void)engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Filled, 2, "1", true), Money{});
        REQUIRE(e.current(o).tentative_fill_price);
        e.reopen();
        for (int i = 0; i < 2; ++i)
            (void)engine::process_single_order_update(*e.ctx, official_price(e.echo(o, TradeStatus::Filled, 2, "3"), "3"), Money{});
        const auto row = e.current(o);
        CHECK(row.notional_usd == money("6"));
        CHECK(e.cash() + e.ctx->pools().skimmed_cash_pool_usd == cash + money("6"));
        CHECK(e.ledger->list_order_fills(o.id).front().excess_cash_delta == money("3"));
        if (owner == Owner::Spot) CHECK(e.ledger->total_manual_realized_pnl() == money("2"));
        else CHECK(row.booked_realized_profit_usd == money("2"));
        const bool skim = owner == Owner::Bot || owner == Owner::EtfBot;
        CHECK(row.booked_skimmed_profit_usd == (skim ? money("1") : Money{}));
    }
}

TEST_CASE("R18 HTTP live order replay separates booked amounts from a remainder and a blocked split") {
    m4capi::Rig rig;
    auto& db = rig.srv->context().store.ledger(BrokerType::Paper);
    for (bool split : {false, true}) {
        const std::string key = split ? "split-partial-r18" : "single-partial-r18";
        auto o = m4a::draft("NVDA", Action::Buy, 10, "100");
        o.id = key;
        o.broker_order_id = "p-" + key;
        o.idempotency_key = split ? key + "|twleg|0" : key;
        o.created_at = "2026-12-15T15:00:00Z";
        o.status = OrderStatus::PartiallyFilled;
        o.filled_quantity = Shares::of(3);
        o.fill_price = px("99");
        o.notional_usd = o.cum_filled_value_usd = money("297");
        o.booked_fee_usd = money("2");
        db.save_order(o);
        if (split) {
            const engine::Json blocked{{"quantity", 5}, {"block_code", "insufficient_cash"}, {"reason", "資金不足"}};
            const engine::Json result{{"blocked", engine::Json::array({blocked})}, {"message", "資金不足"}};
            storage::save_idempotency_result(db, key, engine::Json{{"kind", "spot"}, {"result", result}}, o.created_at);
        }
        engine::Json request{{"action", "BUY"}, {"symbol", "NVDA"}, {"quantity", split ? 15 : 10},
                             {"limit_price", 100}, {"idempotency_key", key}};
        const auto reply = rig.post("/api/spot/order", request);
        INFO(reply.detail());
        REQUIRE(reply.status == 200);
        const auto summary = reply.json.at("execution_summary");
        CHECK(summary.at("executed_quantity") == 3);
        CHECK(summary.at("booked_notional_usd") == 297);
        CHECK(summary.at("booked_fee_usd") == 2);
        CHECK(summary.at("remaining_quantity") == 7);
        CHECK(summary.at("estimated_remaining_settlement_usd") >= 700);
        CHECK(summary.at("estimated_remaining_settlement_usd") < 710);
        CHECK(reply.json.at("failed_quantity") == (split ? 5 : 0));
        CHECK(reply.json.at("partial_failure") == split);
        if (split) CHECK(reply.json.at("blocked").at(0).at("quantity") == 5);
    }
}

TEST_CASE("R18 an empty PartFilled at close cannot expire or roll an intent") {
    Book e;
    auto o = e.add("empty-close");
    const auto key = "intent_seen_working:" + o.id;
    e.ledger->set_kv(key, e.ctx->now_iso(), e.ctx->now_iso());
    const auto t = e.echo(o, TradeStatus::PartiallyFilled);
    e.mock->all_trades = {t};
    e.mock->set_status(o.broker_order_id, TradeStatus::PartiallyFilled, 10, 0, std::nullopt, "NVDA", Action::Buy);
    e.clock.set_utc_ms(ny("2026-12-15", 16, 5));
    (void)engine::run_session_closeout(*e.ctx);
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    CHECK_FALSE(e.ledger->get_kv(key));
    CHECK(e.ledger->list_compensation_orders().empty());
}

TEST_CASE("R18 price-only overfill correction reverses the exact signed principal and its fee") {
    Book e(BrokerType::Paper);
    const auto o = sell_two(e, Owner::Spot);
    (void)engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Filled, 2, "1", true), Money{});
    const auto before = e.cash();
    auto req = e.review(o);
    req.idempotency_key = "overfill-price-only";
    req.fill_price = px("1.20");
    req.fee = money("3");
    REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
    e.reopen();
    CHECK(e.ledger->list_order_fills(o.id).front().excess_cash_delta == money("-0.30"));
    CHECK(e.ledger->total_manual_realized_pnl() == money("-1.30"));
    REQUIRE(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(e.current(o))).at("ok") == true);
    CHECK(e.cash() == before);
    CHECK(e.ledger->list_order_fills(o.id).front().excess_cash_delta == money("1"));
    CHECK(e.ledger->total_manual_realized_pnl().is_zero());
}

TEST_CASE("R18 terminal ETF cancellations must be verified and cannot retry the already dispatched remainder") {
    for (bool tentative : {true, false}) {
        TaipeiBook e(10, 0);
        const auto id = tw_basket(e);
        queue_tw_basket(e, id, 1000);
        auto acknowledgement = m4a::result(OrderOutcome::Submitted, "partial-cancel");
        auto& t = acknowledgement.initial_trade.emplace();
        t.broker_order_id = acknowledgement.broker_order_id;
        t.symbol = "2317";
        t.action = Action::Buy;
        t.has_action = true;
        t.order_qty = Shares::of(1000);
        t.order_datetime_ms = e.clock.now_utc_ms();
        t.status = TradeStatus::Cancelled;
        t.filled_qty = Shares::of(300);
        t.avg_fill_price = px("100");
        t.price_is_tentative = tentative;
        if (!tentative) t.exact_avg_fill_price = m4a::ratio("100");
        e.mock->results.push_back(acknowledgement);
        (void)basket::process_custom_etf_compensations(*e.ctx, *e.gw, true);
        CHECK(e.mock->placed.size() == (tentative ? 1U : 2U));
        REQUIRE(e.ledger->get_order_by_broker_id(t.broker_order_id)->filled_quantity == Shares::of(300));
        e.reopen();
        t.price_is_tentative = false;
        t.exact_avg_fill_price = m4a::ratio("100");
        (void)engine::process_single_order_update(*e.ctx, t);
        (void)engine::reconcile_unknown_comps(*e.ctx);
        (void)basket::process_custom_etf_compensations(*e.ctx, *e.gw, true);
        CHECK_FALSE(e.ledger->get_compensation_order("comp-basket-0-rem"));
        REQUIRE(e.mock->placed.size() == 2);
        CHECK(e.mock->placed.back().symbol.value() == "2330");
    }
}

TEST_CASE("R18 a local ETF close cannot authorize unattended sibling orders") {
    TaipeiBook e(10, 0);
    const auto id = tw_basket(e);
    queue_tw_basket(e, id, 1000);
    e.mock->results.push_back(m4a::result(OrderOutcome::Unknown, "offline"));
    (void)basket::process_custom_etf_compensations(*e.ctx, *e.gw, true);
    REQUIRE(e.mock->placed.size() == 1);
    auto o = e.ledger->get_order_by_broker_id("offline").value();
    o.status = OrderStatus::Cancelled;
    o.user_cancel_requested = true;
    e.ledger->save_order(o);
    e.reopen();
    (void)engine::reconcile_unknown_comps(*e.ctx);
    (void)basket::process_custom_etf_compensations(*e.ctx, *e.gw, true);
    CHECK(e.mock->placed.size() == 1);
    CHECK(e.ledger->get_compensation_order("comp-basket-1")->wait_code == "basket_reconcile");
}

TEST_CASE("R18 an unattributed historical sell cannot turn excess proceeds into realized earnings") {
    Book e;
    const auto o = sell_two(e, Owner::Bot);
    (void)engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Filled, 2, "1", true), Money{});
    e.ledger->db().exec("UPDATE order_fills SET owned_qty=NULL,excess_qty=0,excess_cash_delta=0 WHERE order_id='over'");
    const auto before = e.cash();
    (void)engine::process_single_order_update(*e.ctx, official_price(e.echo(o, TradeStatus::Filled, 2, "3"), "3"), Money{});
    CHECK(e.cash() == before);
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    CHECK(e.current(o).notional_usd == money("2"));
    CHECK(e.current(o).booked_realized_profit_usd.is_zero());
    CHECK(e.ctx->pools().skimmed_cash_pool_usd.is_zero());
}

}  // TEST_SUITE
