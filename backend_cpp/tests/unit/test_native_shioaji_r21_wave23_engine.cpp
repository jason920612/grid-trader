#include "native_order_book.hpp"
#include "m4b_support.hpp"
#include "engine/comp_queue.hpp"
#include "engine/etf/etf_comp.hpp"
#include "engine/etf/etf_plan.hpp"
#include "engine/etf/etf_trade.hpp"
#include "engine/order_sync.hpp"
#include "engine/previews.hpp"
#include "engine/manual_orders.hpp"
#include "engine/order_updates.hpp"
#include "engine/reservations.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/tentative_price.hpp"
#include "engine/unknown_orders.hpp"

#include <algorithm>

namespace {
using m4a::ratio;
using m4a::tpe;
using storage::OrderKind;
using storage::OrderRecord;
using storage::TifType;

BrokerDeal deal(int qty, std::int64_t ms, std::string seq, const char* price = "100") {
    return {Shares::of(qty), px(price), ratio(price), std::move(seq), ms, 0, Ratio::from_units(qty)};
}

struct Us : Book {
    explicit Us(BrokerType type = BrokerType::ShioajiLive) : Book(type) {
        settings.monthly_fee_cap_usd = money("1000");
        settings.fee_rate_pct = ratio("0.08");
        settings.overflow_fee_rate_pct = ratio("1");
        settings.overflow_min_fee_usd = money("10");
        settings.buy_cash_buffer_pct = {};
        settings.strict_live_balance_check = false;
    }
    void report(const OrderRecord& o, bool unknown, std::vector<BrokerDeal> deals) {
        auto u = echo(o, TradeStatus::Filled, static_cast<int>(o.quantity.count()), "100");
        u.limit_price = o.limit_price;
        u.deals = std::move(deals);
        if (unknown) {
            auto local = o;
            local.broker_order_id.clear();
            local.status = OrderStatus::Unknown;
            ledger->save_order(local);
            mock->all_trades.push_back(u);
        } else mock->statuses[o.broker_order_id] = u;
    }
};

void settle(Book& e, const OrderRecord& o, int qty, const char* price, std::optional<Money> fee = {},
            std::optional<std::int64_t> time = {}) {
    const auto st = o.quantity == Shares::of(qty) ? TradeStatus::Filled : TradeStatus::PartiallyFilled;
    engine::CaptureDeltas capture;
    if (time) {
        capture.fill_created_at_override = format_iso_utc(*time);
        capture.sync_report_qty = Shares::of(qty);
    }
    (void)engine::process_single_order_update(*e.ctx, e.echo(o, st, qty, price), fee, time ? &capture : nullptr);
    REQUIRE(e.current(o).filled_quantity == Shares::of(qty));
}

void make_bot(Book& e, const std::string& symbol) {
    storage::BotConfig bot;
    bot.id = "r21-bot";
    bot.name = "Wave 23";
    bot.symbol = symbol;
    bot.broker_mode = e.ctx->account();
    bot.status = BotStatus::Monitoring;
    bot.budget_usd = money("500000");
    bot.auto_reset_cycle = false;
    e.ledger->save_bot(bot, e.ctx->now_iso());
}

TEST_SUITE("native_shioaji_r21_wave23_engine") {
TEST_CASE("R21-01 recovered and linked orders share one timeline and one timestamp guard") {
    for (const bool standalone : {false, true}) for (const bool missing : {false, true}) {
        CAPTURE(standalone);
        CAPTURE(missing);
        Us e;
        e.settings.monthly_fee_cap_usd = money("500");
        const auto later = e.add("a", 6);
        const auto earlier = e.add("z", 5);
        const auto now = e.clock.now_utc_ms();
        e.report(later, true, missing ? std::vector<BrokerDeal>{} : std::vector{deal(6, now + 2, "2")});
        e.report(earlier, standalone, {deal(5, now + 1, "1")});
        const auto events = standalone ? engine::reconcile_unknown_orders(*e.ctx, true)
                                       : engine::sync_broker_orders(*e.ctx, false, true);
        CHECK(std::count_if(events.begin(), events.end(), [](const auto& ev) {
            return ev.type == "unknown_order_bound";
        }) == (standalone ? 2 : 1));
        CHECK(e.current(later).broker_order_id == later.broker_order_id);
        if (missing) {
            CHECK(e.current(later).status == OrderStatus::Filled);
            CHECK(e.current(earlier).status == OrderStatus::Filled);
            CHECK(e.ledger->list_order_fills(later.id).size() == 1);
            // `later` ($600 > $500 monthly cap) settles first using created_at <= now+1 and pays $10 overflow min;
            // `earlier` ($500) settles chronologically after $600 and also crosses the cap ($10 -> $48,880 total cash).
            CHECK(e.current(later).booked_fee_usd == money("10"));
            CHECK(e.current(earlier).booked_fee_usd == money("10"));
            CHECK(e.cash() == money("48880"));
        } else {
            CHECK(e.current(earlier).booked_fee_usd == money("0.40"));
            CHECK(e.current(later).booked_fee_usd == money("10"));
            const auto combined = e.current(later).booked_fee_usd + e.current(earlier).booked_fee_usd;
            CHECK(combined == money("10.40"));
            CHECK(money("20") - combined == money("9.60"));
            CHECK(e.cash() == money("48889.60"));
        }
    }
}

TEST_CASE("R21-02 canonical raw sequences survive slicing, restart, repricing and owner replay") {
    Us e;
    const std::vector<std::string> seqs{"", "02", "2", "10", "18446744073709551616", "999999999999999999999", "X"};
    auto a = e.add("a", static_cast<int>(seqs.size()));
    const auto now = e.clock.now_utc_ms();
    std::vector<BrokerDeal> deals;
    for (auto i = seqs.rbegin(); i != seqs.rend(); ++i) deals.push_back(deal(1, now, *i));
    e.report(a, false, std::move(deals));
    (void)engine::sync_broker_orders(*e.ctx, false, true);
    const auto verify = [&] {
        const auto rows = e.ledger->list_order_fills(a.id);
        const auto history = e.ledger->monthly_fee_slices("2026-12");
        const auto owner = e.ledger->list_owner_fills_chronological("NVDA", {});
        REQUIRE(rows.size() == seqs.size());
        REQUIRE(history.size() == rows.size());
        REQUIRE(owner.size() == rows.size());
        auto sql = e.ledger->db().prepare("SELECT deal_seq, deal_seq IS NULL FROM order_fills ORDER BY rowid");
        for (std::size_t i = 0; i < rows.size(); ++i) {
            REQUIRE(sql.step());
            CHECK(sql.col_int(1) == (i == 0 ? 1 : 0));
            if (i != 0) CHECK(sql.col_text(0) == seqs[i]);
            CHECK(rows[i].deal_seq.value_or("") == seqs[i]);
            CHECK(rows[i].cum_filled_qty == Shares::of(static_cast<std::int64_t>(i + 1)));
            CHECK(history[i].fill_id == rows[i].id);
            CHECK(owner[i].fill_id == rows[i].id);
        }
    };
    verify();
    e.reopen();
    verify();
    a = e.current(a);
    REQUIRE(engine::apply_tentative_price_correction(*e.ctx, a, px("99")));
    e.reopen();
    verify();
}

TEST_CASE("R21-02 a callback preserves row order for missing sequences and breaks matching sequence ties by order ID") {
    Us e;
    const auto now = e.clock.now_utc_ms();
    for (const char* id : {"z", "a"}) {
        const auto order = e.add(id, 3);
        auto report = e.echo(order, TradeStatus::Filled, 3, "100");
        report.deals = {deal(1, now, "10"), deal(1, now, "2"), deal(1, now, "")};
        engine::handle_broker_order_callback(*e.ctx, report);
        REQUIRE(e.current(order).status == OrderStatus::Filled);
    }
    e.reopen();
    const auto rows = e.ledger->monthly_fee_slices("2026-12");
    const std::vector<std::string> ids{"z", "a", "a", "z", "a", "z"};
    const std::vector<std::string> seqs{"", "", "2", "2", "10", "10"};
    REQUIRE(rows.size() == ids.size());
    for (std::size_t i = 0; i < ids.size(); ++i) {
        CHECK(rows[i].order_id == ids[i]);
        CHECK(rows[i].deal_seq.value_or("") == seqs[i]);
    }
}

TEST_CASE("R21-03 a historical purchase changes both principal and realized proceeds on an intervening sale") {
    for (const bool seeded : {false, true}) {
        CAPTURE(seeded);
        Book e;
        if (seeded) {
            storage::ManualPosition p;
            p.symbol = "NVDA";
            p.shares = Shares::of(10);
            p.avg_cost = px("100");
            p.total_cost_basis = p.pure_cost.emplace(money("1000"));
            e.ledger->save_manual_position(p, e.ctx->now_iso());
        } else settle(e, e.add("initial"), 10, "100", Money{});
        const auto late = e.add("missing", 10, "120", OrderStatus::NeedsReview);
        const auto time = e.clock.now_utc_ms() + 1000;
        e.clock.advance_ms(2000);
        const auto sell = e.add("sale", 5, "130", OrderStatus::Submitted, Action::Sell);
        settle(e, sell, 5, "130", Money{});
        CHECK(e.ledger->total_manual_realized_pnl() == money("150"));
        e.reopen();
        REQUIRE(e.ledger->get_kv("spot_seed:NVDA").has_value());
        settle(e, late, 10, "120", Money{}, time);
        e.reopen();
        const auto p = e.ledger->get_manual_position("NVDA").value();
        CHECK(p.shares == Shares::of(15));
        CHECK(p.avg_cost == px("110"));
        CHECK(p.pure_cost == money("1650"));
        CHECK(p.total_cost_basis == money("1650"));
        CHECK(p.realized_pnl_usd == money("100"));
        CHECK(e.current(sell).booked_realized_profit_usd == money("100"));
        CHECK(e.ledger->total_manual_realized_pnl() == money("100"));
        CHECK(e.cash() + p.total_cost_basis == money(seeded ? "51100" : "50100"));
    }
}

TEST_CASE("R21-03 a bot buy booked after an exit restates the exit and remaining holding") {
    Book e;
    make_bot(e, "NVDA");
    const auto buy = e.add("initial", 10, "100", OrderStatus::Submitted, Action::Buy, "r21-bot");
    settle(e, buy, 10, "100", Money{});
    const auto late = e.add("missing", 10, "120", OrderStatus::NeedsReview, Action::Buy, "r21-bot");
    const auto time = e.clock.now_utc_ms() + 1000;
    e.clock.advance_ms(2000);
    const auto sale = e.add("sale", 5, "130", OrderStatus::Submitted, Action::Sell, "r21-bot");
    settle(e, sale, 5, "130", Money{});
    settle(e, late, 10, "120", Money{}, time);
    e.reopen();
    const auto bot = e.ledger->get_bot("r21-bot").value();
    CHECK(bot.total_cost_basis == money("1650"));
    CHECK(bot.pure_cost == money("1650"));
    CHECK(e.current(sale).booked_realized_profit_usd == money("100"));
}

TEST_CASE("R21-04 reversal checks downstream state and restores original fills under the old rates") {
    for (const int changed : {0, 1, 2}) {
        CAPTURE(changed);
        Us e;
        e.settings.overflow_min_fee_usd = {};
        const auto a = e.add("a");
        auto b = e.add("b", 5);
        b.symbol = "AAPL";
        e.ledger->save_order(b);
        (void)engine::process_single_order_update(*e.ctx, e.echo(a, TradeStatus::Filled, 10, "100", true));
        settle(e, b, 5, "100");
        REQUIRE(e.current(b).booked_fee_usd == money("5"));
        const auto cash = e.cash();
        e.clock.advance_ms(1000);
        auto req = e.review(a);
        req.fill_price = px("99");
        req.filled_quantity = a.quantity;
        req.idempotency_key = "r23-reverse-01";
        REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
        REQUIRE(e.current(b).booked_fee_usd == money("4.91"));
        const auto snap = engine::Json::parse(e.current(a).manual_fill_snapshot_json.value());
        CHECK(snap.contains("fee_settings_snapshot"));
        CHECK(snap.at("pre_downstream").at("orders").contains(b.id));
        CHECK(snap.at("post_downstream").at("orders").contains(b.id));
        e.settings.overflow_fee_rate_pct = ratio("2");
        e.reopen();
        const auto rev = engine::review_revision(e.current(a));
        if (changed) {
            if (changed == 1) {
                auto row = e.current(b);
                row.note += " independent update";
                e.ledger->save_order(row);
            } else {
                const auto f = e.ledger->list_order_fills(b.id).at(0);
                REQUIRE(e.ledger->update_order_fill_amounts(f.id, f.fill_price, f.notional_usd, money("4.92")));
            }
            CHECK_THROWS_AS(engine::reverse_manual_fill(*e.ctx, a.id, "", rev), engine::EngineError);
            CHECK(e.cash() == cash + money("10.10"));
            CHECK(e.current(b).booked_fee_usd == money("4.91"));
        } else {
            REQUIRE(engine::reverse_manual_fill(*e.ctx, a.id, "", rev).at("ok") == true);
            e.reopen();
            CHECK(e.current(b).booked_fee_usd == money("5"));
            CHECK(e.ledger->list_order_fills(b.id).at(0).fee_usd == money("5"));
            CHECK(e.ledger->get_manual_position(b.symbol)->total_cost_basis == money("505"));
            CHECK(e.cash() == cash);
        }
    }
}

TEST_CASE("R21-03/04 correcting two buys across one sale restates the sale exactly once and reverses both changes") {
    Us e;
    e.settings.overflow_min_fee_usd = {};
    const auto a = e.add("a");
    (void)engine::process_single_order_update(*e.ctx, e.echo(a, TradeStatus::Filled, 10, "100", true));
    const auto b = e.add("b", 5);
    settle(e, b, 5, "100");
    const auto sale = e.add("sell", 5, "130", OrderStatus::Submitted, Action::Sell);
    settle(e, sale, 5, "130");
    const auto cash = e.cash();
    const auto verify = [&](Money basis, Money profit) {
        const auto pos = e.ledger->get_manual_position("NVDA").value();
        CHECK(pos.total_cost_basis == basis);
        CHECK(e.current(sale).booked_realized_profit_usd == profit);
        CHECK(pos.realized_pnl_usd == profit);
        CHECK(e.ledger->total_manual_realized_pnl() == profit);
    };
    verify(money("1003.87"), money("141.57"));
    e.clock.advance_ms(2000);
    auto req = e.review(a);
    req.fill_price = px("99");
    req.filled_quantity = a.quantity;
    req.idempotency_key = "r23-reverse-sale";
    REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
    verify(money("997.13"), money("144.93"));
    e.settings.overflow_fee_rate_pct = ratio("2");
    e.reopen();
    REQUIRE(engine::reverse_manual_fill(*e.ctx, a.id, "", engine::review_revision(e.current(a))).at("ok") == true);
    verify(money("1003.87"), money("141.57"));
    CHECK(e.cash() == cash);
}

TEST_CASE("R21-03 a late buy restates a custom ETF constituent and its realized profit") {
    Book e;
    storage::CustomEtf etf;
    etf.id = "test-etf";
    etf.broker_mode = e.ctx->account();
    etf.name = "Test";
    etf.ticker = "US23";
    storage::EtfConstituent c;
    c.symbol = "NVDA";
    c.target_weight_pct = ratio("100");
    etf.constituents.push_back(c);
    e.ledger->save_custom_etf(etf, e.ctx->now_iso());
    const auto order = [&](std::string id, Action action, OrderStatus status) {
        auto o = e.add(id, action == Action::Buy ? 10 : 5, "130", status, action, etf.id);
        o.leg_type = storage::LegType::CustomEtf;
        return e.ledger->save_order(o);
    };
    settle(e, order("initial", Action::Buy, OrderStatus::Submitted), 10, "100", Money{});
    const auto late = order("missing", Action::Buy, OrderStatus::NeedsReview);
    const auto time = e.clock.now_utc_ms() + 1000;
    e.clock.advance_ms(2000);
    const auto sale = order("sell", Action::Sell, OrderStatus::Submitted);
    settle(e, sale, 5, "130", Money{});
    settle(e, late, 10, "120", Money{}, time);
    e.reopen();
    const auto saved = e.ledger->get_custom_etf(etf.id).value();
    CHECK(saved.constituents.at(0).total_cost_basis == money("1650"));
    CHECK(saved.constituents.at(0).realized_pnl_usd == money("100"));
    CHECK(saved.realized_pnl_usd == money("100"));
    CHECK(e.current(sale).booked_realized_profit_usd == money("100"));
}

TEST_CASE("R21-04 a single reversal restores cascaded bot and custom ETF fees and cost bases") {
    Us e;
    e.settings.overflow_min_fee_usd = {};
    make_bot(e, "NVDA");
    storage::CustomEtf etf;
    etf.id = "custom";
    etf.broker_mode = e.ctx->account();
    etf.ticker = "US23";
    etf.name = "Test";
    e.ledger->save_custom_etf(etf, e.ctx->now_iso());
    const auto a = e.add("origin");
    (void)engine::process_single_order_update(*e.ctx, e.echo(a, TradeStatus::Filled, 10, "100", true));
    const auto b = e.add("bot", 1, "100", OrderStatus::Submitted, Action::Buy, "r21-bot");
    settle(e, b, 1, "5");
    auto c = e.add("basket", 5, "100", OrderStatus::Submitted, Action::Buy, etf.id);
    c.leg_type = storage::LegType::CustomEtf;
    e.ledger->save_order(c);
    settle(e, c, 5, "100");
    REQUIRE(e.current(b).booked_fee_usd == money("0.05"));
    REQUIRE(e.current(c).booked_fee_usd == money("5"));
    const auto cash = e.cash();
    e.clock.advance_ms(2000);
    auto req = e.review(a);
    req.fill_price = px("99");
    req.filled_quantity = a.quantity;
    req.idempotency_key = "r23-reverse-owners";
    REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
    CHECK(e.current(b).booked_fee_usd == money("0.01"));
    CHECK(e.current(c).booked_fee_usd == money("4.95"));
    e.settings.overflow_fee_rate_pct = ratio("2");
    e.reopen();
    REQUIRE(engine::reverse_manual_fill(*e.ctx, a.id, "", engine::review_revision(e.current(a))).at("ok") == true);
    CHECK(e.ledger->get_bot("r21-bot")->total_cost_basis == money("5.05"));
    CHECK(e.ledger->get_custom_etf(etf.id)->constituents.at(0).total_cost_basis == money("505"));
    CHECK(e.current(b).booked_fee_usd == money("0.05"));
    CHECK(e.current(c).booked_fee_usd == money("5"));
    CHECK(e.cash() == cash);
}

TEST_CASE("R21-07 a competing open, queued or candidate BUY can execute ahead of the partial") {
    for (const bool queued : {false, true}) {
        CAPTURE(queued);
        Us e(BrokerType::Paper);
        const auto partial = e.add("partial", 10, "100");
        settle(e, partial, 5, "100");
        REQUIRE(e.current(partial).booked_fee_usd == money("0.40"));
        CHECK(engine::buy_reservations(*e.ctx, e.settings).all == money("500.40"));
        e.set_cash(money("1111"));
        engine::ManualOrderRequest req;
        req.symbol = "NVDA";
        req.action = Action::Buy;
        req.quantity = Shares::of(6);
        req.limit_price = px("100");
        const auto preview = engine::preview_spot_order(*e.ctx, req);
        CHECK(preview.at("sufficient_funds") == false);
        CHECK(preview.at("max_buyable_shares") == 5);
        CHECK(preview.at("buy_cash_reserve_usd") == engine::money_json(money("619.20")));
        const auto blocked = m4a::submit(e, m4a::draft("NVDA", Action::Buy, 6, "100"));
        CHECK(blocked.block_code == engine::BlockCode::InsufficientCash);
        CHECK(e.mock->place_calls == 0);
        if (queued) {
            storage::QueuedCompensationOrder c;
            c.id = "queued";
            c.symbol = "NVDA";
            c.quantity = Shares::of(6);
            c.original_trigger_price = px("100");
            c.max_buy_limit_price = px("100");
            c.created_at = e.ctx->now_iso();
            e.ledger->save_compensation_order(c, c.created_at);
        } else (void)e.add("other", 6, "100");
        CHECK(engine::buy_reservations(*e.ctx, e.settings).all == money("1119.60"));
        e.settings.overflow_min_fee_usd = {};
        CHECK(engine::buy_reservations(*e.ctx, e.settings).all == money("1106.40"));
        e.settings.monthly_fee_cap_usd = money("1600");
        CHECK(engine::buy_reservations(*e.ctx, e.settings).all == money("1100.88"));
    }
}

TEST_CASE("R21-07 zero overflow minimum preserves the cent floor without assuming a placement order") {
    for (const bool small_first : {false, true}) {
        Us e;
        e.settings.monthly_fee_cap_usd = money("500");
        e.settings.overflow_min_fee_usd = {};
        const auto add = [&](bool small) {
            if (small) (void)e.add("tiny", 1, "1");
            else (void)e.add("large", 5, "100");
            e.clock.advance_ms(1000);
        };
        add(small_first);
        add(!small_first);
        // The $1 order always costs one cent. If it fills first the other fee is
        // round(499 * 0.0008 + 1 * 0.01) = $0.41, one cent more than in reverse.
        CHECK(engine::buy_reservations(*e.ctx, e.settings).all == money("501.42"));
        e.settings.monthly_fee_cap_usd = money("501");
        CHECK(engine::buy_reservations(*e.ctx, e.settings).all == money("501.41"));
    }
}

TEST_CASE("R21-P2-01 an ordinary append moves the one-cent minimum to the larger slice") {
    Book e;
    const auto a = e.add("partial", 2, "200");
    settle(e, a, 1, "100");
    REQUIRE(e.ledger->list_order_fills(a.id).at(0).fee_usd == money("0.01"));
    e.clock.advance_ms(1000);
    const auto sale = e.add("sale", 1, "120", OrderStatus::Submitted, Action::Sell);
    settle(e, sale, 1, "120");
    e.clock.advance_ms(1000);
    settle(e, a, 2, "150");
    e.reopen();
    const auto rows = e.ledger->list_order_fills(a.id);
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].notional_usd == money("100"));
    CHECK(rows[1].notional_usd == money("200"));
    CHECK(rows[0].fee_usd == Money{});
    CHECK(rows[1].fee_usd == money("0.01"));
    CHECK(e.current(a).booked_fee_usd == money("0.01"));
    CHECK(e.current(sale).booked_realized_profit_usd == money("19.99"));
    CHECK(e.ledger->total_manual_realized_pnl() == money("19.99"));
    CHECK(e.ledger->get_manual_position("NVDA")->total_cost_basis == money("200.01"));
}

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

TEST_CASE("R21-P2-02/03 TW ETF sizing, fee trim, queue and execution preserve board lots and today's open") {
    for (const auto tif : {TifType::Ioc, TifType::Fok, TifType::Rod}) {
        CAPTURE(tif);
        Tw e;
        storage::CustomEtf etf;
        etf.id = "r23-etf";
        etf.name = "Test";
        etf.ticker = "TW23";
        etf.broker_mode = e.ctx->account();
        storage::EtfConstituent c;
        c.symbol = "2317";
        c.target_weight_pct = ratio("100");
        etf.constituents.push_back(c);
        e.ledger->save_custom_etf(etf, e.ctx->now_iso());
        engine::etf::TradeRequest req;
        req.idempotency_key = "r23-etf-queued";
        req.queue_for_open = true;
        req.slippage_limit_pct = Ratio{};
        req.tif = tif;
        const bool rod = tif == TifType::Rod;
        const std::string when = rod ? "今日 08:30" : "今日 09:00";
        for (const auto* budget : {"150000", "200000"}) {
            req.budget = money(budget);
            const auto plan = engine::etf::plan_custom_etf_legs(*e.ctx, etf, req, nullptr, false, true);
            REQUIRE(plan.legs.size() == 1);
            CHECK(plan.scheduled_open_tw == when);
            CHECK(plan.total_buy_reserve <= *req.budget);
            const auto qty = plan.legs.front().planned_shares;
            if (rod) CHECK(qty > Shares::of(1000));
            else CHECK(qty == Shares::of(1000));
        }
        const auto receipt = engine::etf::trade_custom_etf(*e.ctx, *e.gw, etf.id, req);
        CHECK(receipt.at("scheduled_open_tw") == when);
        const auto queue = e.ledger->list_compensation_orders();
        REQUIRE(queue.size() == 1);
        auto comp = queue.front();
        CHECK(comp.target_et_date == "2026-12-15");
        CHECK(comp.scheduled_open_tw == when);
        if (rod) continue;
        REQUIRE(comp.quantity == Shares::of(1000));
        (void)engine::etf::process_custom_etf_compensations(*e.ctx, *e.gw, false);
        CHECK(e.mock->placed.empty());
        comp.quantity = Shares::of(2500);
        comp.budget_cap_usd = money("200000");
        e.ledger->save_compensation_order(comp, e.ctx->now_iso());
        e.clock.set_utc_ms(tpe("2026-12-15", 10, 0));
        m4b::set_quote(e, "2317", "100");
        (void)engine::etf::process_custom_etf_compensations(*e.ctx, *e.gw, true);
        REQUIRE(e.mock->placed.size() == 1);
        CHECK(e.mock->placed.front().quantity == Shares::of(1000));
    }
}

TEST_CASE("R21-P2-03 at 08:45 a bot or manual bot uses today's eligible TW opening time") {
    for (const auto leg : {storage::LegType::ManualBot, storage::LegType::Tranche}) {
        for (const auto tif : {TifType::Rod, TifType::Ioc, TifType::Fok}) {
            Tw e;
            make_bot(e, "2317");
            engine::CompRequest req;
            req.source = storage::CompSource::Bot;
            req.bot_id = "r21-bot";
            req.leg_type = leg;
            req.symbol = "2317";
            req.quantity = Shares::of(1000);
            req.tif = tif;
            req.limit_price = px("100");
            const auto queued = engine::enqueue_compensation(*e.ctx, req);
            CHECK(queued.target_et_date == "2026-12-15");
            CHECK(queued.scheduled_open_tw == (tif == TifType::Rod ? "今日 08:30" : "今日 09:00"));
            req.limit_price.reset();
            req.order_type = OrderKind::Mkt;
            CHECK(engine::enqueue_compensation(*e.ctx, req).scheduled_open_tw == "今日 09:00");
        }
    }
}

}  // TEST_SUITE
}  // namespace
