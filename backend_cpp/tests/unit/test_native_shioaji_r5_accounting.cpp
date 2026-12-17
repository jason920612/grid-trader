// Wave R7 End-to-End Financial Accounting & Replay Red-Team regression suite:
//   R6-P1-01 (two-packet partial fill + cancel post_snap), P1-06 (cross-day deals_gross_pending),
//   R6-P1-02 (US point-in-time monthly fee baseline), P1-07 (raw deals[] parsing & interleaved buy-sell-buy),
//   R6-P2-01 (order-independent avg_cost $0.13), R6-P2-02 (non-negative cumulative-diff per-fill fees),
//   R6-P1-03 (ClassicGrid per-level split == bot cost), R6-P1-04 (WideGrid past-cycle isolation),
//   R6-P1-05 (CustomETF & ETF Bot replay), R6-P1-06 (50% realized-profit skim conservation).
#include "m4b_support.hpp"

#include "broker/shioaji_us.hpp"
#include "engine/cash_gate.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/tentative_price.hpp"

#include <memory>
#include <string>
#include <vector>

using namespace gt;
using namespace gt::broker;
using core::Action;
using core::BrokerType;
using core::Money;
using core::OrderStatus;
using core::Px;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::ratio;

namespace {

storage::OrderRecord mk_ord(m4a::Env& e, const std::string& id, const std::string& bid, const std::string& sym,
                            Action a, std::int64_t qty, const char* lmt, OrderStatus st = OrderStatus::Submitted,
                            bool save_now = true) {
    storage::OrderRecord o;
    o.id = id;
    o.broker_order_id = bid;
    o.broker_type = e.ctx->account();
    o.symbol = sym;
    o.action = a;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = storage::TifType::Day;
    o.leg_type = storage::LegType::Spot;
    o.quantity = Shares::of(qty);
    o.limit_price = px(lmt);
    o.status = st;
    o.submitted_et_date = e.ctx->session().et_date_str;
    o.created_at = e.ctx->now_iso();
    o.updated_at = e.ctx->now_iso();
    if (save_now) e.ledger->save_order(o);
    return o;
}

void seed_cash(m4a::Env& e, const char* amt) {
    auto p = e.ctx->pools();
    p.broker_cash_usd = money(amt);
    (void)e.ctx->save_pools(p, true);
}

storage::BotConfig mk_bot(const std::string& id, const std::string& sym) {
    storage::BotConfig b;
    b.id = id;
    b.name = sym + " 測試機器人";
    b.symbol = sym;
    b.broker_mode = BrokerType::ShioajiLive;
    b.status = core::BotStatus::Holding;
    b.budget_usd = money("100000");
    return b;
}

// Drives REAL ShioajiUSBroker::sync_open_orders -> parse_trade() on raw wire trade JSON!
std::optional<BrokerTradeStatus> parse_us_trade_wire(const FeedJson& raw_trade, std::int64_t utc_ms) {
    class OneTradeTransport : public IShioajiTransport {
    public:
        FeedJson trade;
        explicit OneTradeTransport(FeedJson t) : trade(std::move(t)) {}
        tl::expected<FeedJson, std::string> start() override { return FeedJson::object(); }
        void stop() override {}
        RpcResult call(const std::string& m, FeedJson, int) override {
            if (m == "session.open") {
                return FeedJson{{"session_id", "s-parse"}, {"login_id", 1}, {"lease_epoch", 1}, {"simulation", true},
                                {"us_account", FeedJson{{"account_id", "H001"}, {"signed", true}}},
                                {"us_halts", FeedJson::array()}, {"halt_coverage_ok", true}, {"halt_snapshot_gen", 1}};
            }
            if (m == "session.ca_expiry") return FeedJson{{"expire_at", nullptr}};
            if (m == "order.sync") return FeedJson{{"trades", FeedJson::array({trade})}};
            return FeedJson::object();
        }
        void add_event_handler(const std::string&, SidecarRpc::EventHandler) override {}
        void add_restart_handler(const std::string&, std::function<void(int)>) override {}
        void remove_handlers(const std::string&) override {}
        bool ready() const override { return true; }
        int generation() const override { return 1; }
        SidecarTier tier() const noexcept override { return SidecarTier::Sim; }
        ShioajiTransportKind kind() const noexcept override { return ShioajiTransportKind::Http; }
        std::string last_error() const override { return {}; }
    };
    FeedJson tr_json = raw_trade;
    if (tr_json.contains("trade") && tr_json["trade"].contains("order") && !tr_json["trade"]["order"].contains("account")) {
        tr_json["trade"]["order"]["account"] = FeedJson{{"account_type", "H"}, {"account_id", "H001"}, {"signed", true}};
    }
    auto tr = std::make_shared<OneTradeTransport>(std::move(tr_json));
    core::ManualClock clk(utc_ms, 1'000);
    m3test::MockHttp free_http;
    market::TwseCalendarRegistry cal;
    market::QuoteBoard board;
    feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::US, 60'000, false, false}, free_http, clk, cal, nullptr, &board);
    SessionPool pool;
    ShioajiCredentials cr{"k", "s", "", "", "", true};
    ShioajiUSBroker us(ShioajiDeps{tr, md, board, clk, cal, pool}, cr);
    if (!us.connect().connected) return std::nullopt;
    const std::string want_id = raw_trade.value("order_id", std::string("O-1"));
    const auto synced = us.sync_open_orders({want_id}, true);
    if (synced.empty()) return std::nullopt;
    return synced.begin()->second;
}

}  // namespace

TEST_SUITE("native.shioaji.r5.accounting") {

TEST_CASE("R7-5: R6-P1-01 post_snap, P1-06 cross-day, R6-P1-02 monthly fee, P1-07 deals[], R6-P2-01/02") {
    // 1. R6-P1-01: two-packet partial fill (1 of 10 @ $100) + later Cancelled preserves post_snap closed_pending_drop=true!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        seed_cash(e, "20000");
        auto o = mk_ord(e, "ord-2pkt", "BRK-2PKT", "AAPL", Action::Buy, 10, "100", OrderStatus::Submitted);
        e.ctx->balance().post_snap.emplace_back(
            o.id, engine::PostSnapBuy{money("1000"), money("1000.80"), Shares::of(10), e.ctx->mono_ms(), money("20000"), false});
        BrokerTradeStatus pf;
        pf.broker_order_id = "BRK-2PKT";
        pf.symbol = "AAPL";
        pf.action = Action::Buy;
        pf.has_action = true;
        pf.order_datetime_ms = ny("2026-12-15", 10, 0);
        pf.status = TradeStatus::PartiallyFilled;
        pf.order_qty = Shares::of(10);
        pf.filled_qty = Shares::of(1);
        pf.avg_fill_price = px("100");
        (void)engine::process_single_order_update(*e.ctx, pf);
        auto* ps1 = e.ctx->balance().find(o.id);
        REQUIRE(ps1 != nullptr);
        CHECK(ps1->remaining_qty == Shares::of(9));
        CHECK_FALSE(ps1->closed_pending_drop);
        // Packet 2: Cancelled with delta == 0
        BrokerTradeStatus cxl = pf;
        cxl.status = TradeStatus::Cancelled;
        (void)engine::process_single_order_update(*e.ctx, cxl);
        auto* ps2 = e.ctx->balance().find(o.id);
        REQUIRE(ps2 != nullptr);  // MUST NOT be erased!
        CHECK(ps2->closed_pending_drop);
        CHECK(ps2->remaining_qty == Shares::of(0));
        CHECK(ps2->est_gross == money("100"));
        CHECK(ps2->est_net == money("100.08"));
    }

    // 2. R6-P1-02: US monthly fee baseline uses point-in-time ($48,500) -> $1,500.01 fee is $1.20 (NOT $15.00!)
    //    + R6-P2-01: $1,500.00 -> $1,500.01 across 12,000 shares yields order-independent avg_cost == $0.13!
    //    + P1-06: cross-day deals_gross_pending survives next trading day sync!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        seed_cash(e, "100000");
        auto pre_o = mk_ord(e, "ord-pre", "B-PRE", "MSFT", Action::Buy, 485, "100", OrderStatus::Filled);
        storage::OrderFill f_pre{"f-pre", pre_o.id, "B-PRE", "MSFT", "BUY", Shares::of(485), Shares::of(485), px("100"),
                                 money("48500"), money("38.80"), e.ctx->now_iso()};
        e.ledger->record_order_fill(f_pre);
        auto oa = mk_ord(e, "ord-a", "B-A", "PENNY", Action::Buy, 12000, "0.13", OrderStatus::Submitted);
        BrokerTradeStatus u_a1;
        u_a1.broker_order_id = "B-A";
        u_a1.symbol = "PENNY";
        u_a1.action = Action::Buy;
        u_a1.order_datetime_ms = e.clock.now_utc_ms();
        u_a1.has_action = true;
        u_a1.status = TradeStatus::Filled;
        u_a1.order_qty = Shares::of(12000);
        u_a1.filled_qty = Shares::of(12000);
        u_a1.avg_fill_price = px("0.125");
        (void)engine::process_single_order_update(*e.ctx, u_a1);
        CHECK(e.ledger->get_kv("deals_gross_pending:" + oa.id).has_value());
        CHECK(e.ledger->get_order_by_id(oa.id)->booked_fee_usd == money("1.20"));
        // Order B fills right after (same ms!), consuming the $50,000 monthly promo cap!
        auto ob = mk_ord(e, "ord-b", "B-B", "MSFT", Action::Buy, 15, "100", OrderStatus::Submitted);
        BrokerTradeStatus u_b;
        u_b.broker_order_id = "B-B";
        u_b.symbol = "MSFT";
        u_b.action = Action::Buy;
        u_b.order_datetime_ms = e.clock.now_utc_ms();
        u_b.has_action = true;
        u_b.status = TradeStatus::Filled;
        u_b.order_qty = Shares::of(15);
        u_b.filled_qty = Shares::of(15);
        u_b.avg_fill_price = px("100");
        u_b.deals_qty = Shares::of(15);
        u_b.exact_cum_gross = money("1500");
        (void)engine::process_single_order_update(*e.ctx, u_b);
        CHECK(e.ledger->get_order_by_id(ob.id)->booked_fee_usd == money("15.00"));
        // Advance to NEXT trading day (P1-06) and sync: marker MUST NOT be deleted before exact deals arrive!
        e.clock.set_utc_ms(ny("2026-12-16", 10, 0));
        (void)engine::sync_broker_orders(*e.ctx, true);
        CHECK(e.ledger->get_kv("deals_gross_pending:" + oa.id).has_value());

        // Complete raw deals[] arrive through REAL ShioajiUSBroker::sync_open_orders -> parse_trade!
        FeedJson raw_a2{
            {"order_id", "B-A"}, {"status", "Filled"}, {"order_quantity", 12000}, {"deal_quantity", 12000},
            {"trade", {{"contract", {{"code", "PENNY"}, {"currency", "USD"}}},
                       {"order", {{"id", "B-A"}, {"trade_date", "2026-12-15"}, {"action", "Buy"}, {"quantity", 12000}, {"price", "0.13"}}},
                       {"status", {{"status", "Filled"}, {"deal_quantity", 12000},
                                   {"deals", FeedJson::array({{{"seq", "1"}, {"quantity", 11949}, {"price", "0.1250"}},
                                                              {{"seq", "2"}, {"quantity", 51}, {"price", "0.1251"}}})}}}}}};
        auto parsed = parse_us_trade_wire(raw_a2, ny("2026-12-16", 10, 0));
        REQUIRE(parsed.has_value());
        REQUIRE(parsed->exact_cum_gross.has_value());
        CHECK(*parsed->exact_cum_gross == money("1500.01"));
        (void)engine::process_single_order_update(*e.ctx, *parsed);
        auto oa_after = e.ledger->get_order_by_id(oa.id);
        REQUIRE(oa_after.has_value());
        CHECK(oa_after->notional_usd == money("1500.01"));
        CHECK(oa_after->booked_fee_usd == money("1.20"));  // R6-P1-02: $1.20, NOT $15.00!
        auto mp = e.ledger->get_manual_position("PENNY");
        REQUIRE(mp.has_value());
        CHECK(mp->avg_cost == px("0.13"));  // R6-P2-01: order-independent $0.13!
        CHECK_FALSE(e.ledger->get_kv("deals_gross_pending:" + oa.id).has_value());
    }

    // 3. P1-07: End-to-end interleaved buy 100 @ tentative $10 -> sell 100 @ $12 -> buy 100 @ $8 (raw deals[])!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        seed_cash(e, "10000");
        auto ob = mk_ord(e, "ord-il-buy", "B-ILB", "AAPL", Action::Buy, 200, "10", OrderStatus::Submitted);
        BrokerTradeStatus p1;
        p1.broker_order_id = "B-ILB";
        p1.symbol = "AAPL";
        p1.action = Action::Buy;
        p1.order_datetime_ms = e.clock.now_utc_ms();
        p1.has_action = true;
        p1.status = TradeStatus::PartiallyFilled;
        p1.order_qty = Shares::of(200);
        p1.filled_qty = Shares::of(100);
        p1.avg_fill_price = px("10");
        p1.price_is_tentative = true;
        (void)engine::process_single_order_update(*e.ctx, p1);
        auto os = mk_ord(e, "ord-il-sell", "B-ILS", "AAPL", Action::Sell, 100, "12", OrderStatus::Submitted);
        BrokerTradeStatus s1;
        s1.broker_order_id = "B-ILS";
        s1.symbol = "AAPL";
        s1.action = Action::Sell;
        s1.order_datetime_ms = e.clock.now_utc_ms();
        s1.has_action = true;
        s1.status = TradeStatus::Filled;
        s1.order_qty = Shares::of(100);
        s1.filled_qty = Shares::of(100);
        s1.avg_fill_price = px("12");
        s1.deals_qty = Shares::of(100);
        s1.exact_cum_gross = money("1200");
        (void)engine::process_single_order_update(*e.ctx, s1);
        const Money pnl_before = e.ledger->total_manual_realized_pnl();

        FeedJson raw_p2{
            {"order_id", "B-ILB"}, {"status", "Filled"}, {"order_quantity", 200}, {"deal_quantity", 200},
            {"trade", {{"contract", {{"code", "AAPL"}, {"currency", "USD"}}},
                       {"order", {{"id", "B-ILB"}, {"trade_date", "20261215"}, {"action", "Buy"}, {"quantity", 200}, {"price", "10"}}},
                       {"status", {{"status", "Filled"}, {"deal_quantity", 200},
                                   {"deals", FeedJson::array({{{"seq", "d1"}, {"quantity", 100}, {"price", "10"}},
                                                              {{"seq", "d2"}, {"quantity", 100}, {"price", "8"}}})}}}}}};
        auto parsed = parse_us_trade_wire(raw_p2, ny("2026-12-15", 10, 5));
        REQUIRE(parsed.has_value());
        CHECK(parsed->deals.size() == 2U);
        (void)engine::process_single_order_update(*e.ctx, *parsed);
        auto mp = e.ledger->get_manual_position("AAPL");
        REQUIRE(mp.has_value());
        CHECK(mp->shares == Shares::of(100));
        CHECK(mp->total_cost_basis == money("800.64"));
        CHECK(mp->avg_cost == px("8.00"));
        CHECK(e.ledger->total_manual_realized_pnl() == pnl_before);
    }

    // 4. R6-P2-02: 5-fill $0.03 total fee produces ZERO negative per-fill fees and exact sum $0.03!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        auto o = mk_ord(e, "ord-5f", "B-5F", "AAPL", Action::Buy, 5, "8", OrderStatus::Filled);
        for (int i = 1; i <= 5; ++i) {
            storage::OrderFill f{"f5-" + std::to_string(i), o.id, "B-5F", "AAPL", "BUY", Shares::of(1), Shares::of(i),
                                 px("8"), money("8"), money("0.01"), e.ctx->now_iso()};
            e.ledger->record_order_fill(f);
        }
        e.ledger->adjust_order_fills_for_price_correction(o.id, px("8"), money("40"), money("0.03"));
        const auto rows = e.ledger->list_order_fills(o.id);
        REQUIRE(rows.size() == 5U);
        Money sum_f;
        for (const auto& r : rows) {
            CHECK(r.fee_usd >= Money{});
            sum_f += r.fee_usd;
        }
        CHECK(sum_f == money("0.03"));
    }
}

TEST_CASE("R7-6: R6-P1-03 ClassicGrid, R6-P1-04 WideGrid past-cycle, R6-P1-05 ETF, R6-P1-06 50% Skim") {
    // 1. R6-P1-03: ClassicGrid Level 0 buys 100 @ tentative $10 (fee $0.80) -> sells 50 -> buy corrects to $9 (fee $0.72)
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        seed_cash(e, "10000");
        storage::BotConfig bot = mk_bot("bot-cg", "AAPL");
        bot.strategy_type = storage::StrategyType::ClassicGrid;
        bot.cycle_count = 1;
        storage::ClassicGridConfig cg;
        cg.lower_price = px("10");
        cg.upper_price = px("14");
        cg.grid_count = 2;
        cg.grid_prices = {px("10"), px("12"), px("14")};
        cg.per_grid_shares = Shares::of(100);
        storage::ClassicGridLevel lv;
        lv.index = 0;
        lv.buy_price = px("10");
        lv.sell_price = px("12");
        lv.holding_shares = Shares::of(50);
        lv.entry_price = px("10");
        lv.entry_fee_usd = money("0.40");
        cg.levels.push_back(lv);
        storage::ClassicGridLevel lv1;
        lv1.index = 1;
        lv1.buy_price = px("12");
        lv1.sell_price = px("14");
        cg.levels.push_back(lv1);
        bot.classic_grid = cg;
        bot.total_shares = Shares::of(50);
        bot.total_cost_basis = money("500.40");
        bot.avg_cost = px("10");
        e.ledger->save_bot(bot, e.ctx->now_iso());

        auto ob = mk_ord(e, "ord-cg-b", "B-CGB", "AAPL", Action::Buy, 100, "10", OrderStatus::Filled, false);
        ob.bot_id = bot.id;
        ob.leg_type = storage::LegType::Tranche;
        ob.leg_index = 0;
        ob.cycle_count = 1;
        ob.filled_quantity = Shares::of(100);
        ob.fill_price = px("10");
        ob.notional_usd = money("1000");
        ob.cum_filled_value_usd = money("1000");
        ob.fee_usd = money("0.80");
        ob.booked_fee_usd = money("0.80");
        ob.tentative_fill_price = true;
        e.ledger->save_order(ob);
        e.ledger->record_order_fill({"fcg-b", ob.id, "B-CGB", "AAPL", "BUY", Shares::of(100), Shares::of(100), px("10"),
                                     money("1000"), money("0.80"), e.ctx->now_iso()});
        auto os = mk_ord(e, "ord-cg-s", "B-CGS", "AAPL", Action::Sell, 50, "12", OrderStatus::Filled, false);
        os.bot_id = bot.id;
        os.leg_type = storage::LegType::TpTier;
        os.leg_index = 0;
        os.cycle_count = 1;
        e.ledger->save_order(os);
        e.ledger->record_order_fill({"fcg-s", os.id, "B-CGS", "AAPL", "SELL", Shares::of(50), Shares::of(50), px("12"),
                                     money("600"), money("0.48"), e.ctx->now_iso()});

        (void)engine::apply_tentative_price_correction(*e.ctx, ob, px("9"));
        auto b_after = e.ledger->get_bot(bot.id);
        REQUIRE(b_after.has_value());
        REQUIRE(b_after->classic_grid.has_value());
        const auto& lv_a = b_after->classic_grid->levels[0];
        CHECK(lv_a.entry_price == px("9.00"));
        CHECK(lv_a.entry_fee_usd == money("0.36"));
        CHECK(b_after->total_cost_basis == money("450.36"));
        CHECK(b_after->avg_cost == px("9.00"));
        CHECK(b_after->realized_profit_usd == money("50.04"));
        CHECK(b_after->classic_grid->realized_grid_profit_usd == money("50.04"));
    }

    // 2. R6-P1-04: WideGrid Cycle 1 buy correction MUST NOT pollute Cycle 2 holdings/avg_cost/TP!
    //    + R6-P1-06: 50% skim ratio skims $50.04 of +$100.08 Cycle-1 realized profit & conserves cash!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        seed_cash(e, "10000");
        storage::BotConfig bot = mk_bot("bot-wg", "AAPL");
        bot.cycle_count = 2;
        bot.skim_ratio_pct = ratio("50");
        bot.total_shares = Shares::of(100);
        bot.total_cost_basis = money("1000.80");
        bot.avg_cost = px("10");
        e.ledger->save_bot(bot, e.ctx->now_iso());

        auto ob1 = mk_ord(e, "ord-wg-b1", "B-WGB1", "AAPL", Action::Buy, 100, "10", OrderStatus::Filled, false);
        ob1.bot_id = bot.id;
        ob1.leg_type = storage::LegType::Tranche;
        ob1.cycle_count = 1;
        ob1.filled_quantity = Shares::of(100);
        ob1.fill_price = px("10");
        ob1.notional_usd = money("1000");
        ob1.cum_filled_value_usd = money("1000");
        ob1.fee_usd = money("0.80");
        ob1.booked_fee_usd = money("0.80");
        ob1.tentative_fill_price = true;
        e.ledger->save_order(ob1);
        e.ledger->record_order_fill({"fwg-b1", ob1.id, "B-WGB1", "AAPL", "BUY", Shares::of(100), Shares::of(100), px("10"),
                                     money("1000"), money("0.80"), e.ctx->now_iso()});

        auto os1 = mk_ord(e, "ord-wg-s1", "B-WGS1", "AAPL", Action::Sell, 100, "12", OrderStatus::Filled, false);
        os1.bot_id = bot.id;
        os1.leg_type = storage::LegType::TpTier;
        os1.cycle_count = 1;
        os1.booked_realized_profit_usd = money("200");
        os1.booked_skimmed_profit_usd = money("100");
        e.ledger->save_order(os1);
        e.ledger->record_order_fill({"fwg-s1", os1.id, "B-WGS1", "AAPL", "SELL", Shares::of(100), Shares::of(100), px("12"),
                                     money("1200"), money("0.96"), e.ctx->now_iso()});

        (void)engine::apply_tentative_price_correction(*e.ctx, ob1, px("9"));
        auto b_after = e.ledger->get_bot(bot.id);
        REQUIRE(b_after.has_value());
        CHECK(b_after->total_cost_basis == money("1000.80"));
        CHECK(b_after->avg_cost == px("10.00"));
        CHECK(b_after->realized_profit_usd == money("100.08"));
        CHECK(b_after->skimmed_profit_usd == money("50.04"));
        const auto pools = e.ctx->pools();
        CHECK(pools.skimmed_cash_pool_usd == money("50.04"));
        CHECK(pools.broker_cash_usd == money("10050.04"));
        auto os1_after = e.ledger->get_order_by_id(os1.id);
        REQUIRE(os1_after.has_value());
        CHECK(os1_after->booked_realized_profit_usd == money("300.08"));
        CHECK(os1_after->booked_skimmed_profit_usd == money("150.04"));
    }

    // 3. R6-P1-05: CustomETF partial sell (100 -> sell 50 -> correct buy $10 -> $9) splits cost $450.36 & PnL +$50.04!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        seed_cash(e, "10000");
        storage::CustomEtf etf;
        etf.id = "etf-r7";
        etf.ticker = "MYETF";
        etf.name = "MyETF";
        storage::EtfConstituent con;
        con.symbol = "AAPL";
        con.target_weight_pct = ratio("100");
        con.shares = Shares::of(50);
        con.avg_cost = px("10");
        con.total_cost_basis = money("500.40");
        etf.constituents.push_back(con);
        e.ledger->save_custom_etf(etf, e.ctx->now_iso());

        auto ob = mk_ord(e, "ord-etf-b", "B-ETFB", "AAPL", Action::Buy, 100, "10", OrderStatus::Filled, false);
        ob.bot_id = etf.id;
        ob.leg_type = storage::LegType::CustomEtf;
        ob.filled_quantity = Shares::of(100);
        ob.fill_price = px("10");
        ob.notional_usd = money("1000");
        ob.cum_filled_value_usd = money("1000");
        ob.fee_usd = money("0.80");
        ob.booked_fee_usd = money("0.80");
        ob.tentative_fill_price = true;
        e.ledger->save_order(ob);
        e.ledger->record_order_fill({"fetf-b", ob.id, "B-ETFB", "AAPL", "BUY", Shares::of(100), Shares::of(100), px("10"),
                                     money("1000"), money("0.80"), e.ctx->now_iso()});
        auto os = mk_ord(e, "ord-etf-s", "B-ETFS", "AAPL", Action::Sell, 50, "12", OrderStatus::Filled, false);
        os.bot_id = etf.id;
        os.leg_type = storage::LegType::CustomEtf;
        e.ledger->save_order(os);
        e.ledger->record_order_fill({"fetf-s", os.id, "B-ETFS", "AAPL", "SELL", Shares::of(50), Shares::of(50), px("12"),
                                     money("600"), money("0.48"), e.ctx->now_iso()});

        (void)engine::apply_tentative_price_correction(*e.ctx, ob, px("9"));
        auto etf_a = e.ledger->get_custom_etf(etf.id);
        REQUIRE(etf_a.has_value());
        CHECK(etf_a->constituents[0].total_cost_basis == money("450.36"));
        CHECK(etf_a->constituents[0].avg_cost == px("9.00"));
        CHECK(etf_a->constituents[0].realized_pnl_usd == money("50.04"));
        CHECK(etf_a->realized_pnl_usd == money("50.04"));
    }

    // 4. R6-P1-05 + R6-P1-06: ETF Bot partial sell + 50% skim splits constituent cost $450.36, PnL +$50.04, skim +$25.02!
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-15", 10, 0), false);
        seed_cash(e, "10000");
        storage::BotConfig eb = mk_bot("bot-etf", "MYETF");
        eb.custom_etf_id = "etf-src";
        eb.cycle_count = 1;
        eb.skim_ratio_pct = ratio("50");
        storage::EtfConstituent row;
        row.symbol = "AAPL";
        row.target_weight_pct = ratio("100");
        row.shares = Shares::of(50);
        row.avg_cost = px("10");
        row.total_cost_basis = money("500.40");
        eb.etf_constituents.push_back(row);
        eb.total_shares = Shares::of(50);
        eb.total_cost_basis = money("500.40");
        eb.avg_cost = px("10");
        e.ledger->save_bot(eb, e.ctx->now_iso());

        auto ob = mk_ord(e, "ord-eb-b", "B-EBB", "AAPL", Action::Buy, 100, "10", OrderStatus::Filled, false);
        ob.bot_id = eb.id;
        ob.leg_type = storage::LegType::Tranche;
        ob.cycle_count = 1;
        ob.filled_quantity = Shares::of(100);
        ob.fill_price = px("10");
        ob.notional_usd = money("1000");
        ob.cum_filled_value_usd = money("1000");
        ob.fee_usd = money("0.80");
        ob.booked_fee_usd = money("0.80");
        ob.tentative_fill_price = true;
        e.ledger->save_order(ob);
        e.ledger->record_order_fill({"feb-b", ob.id, "B-EBB", "AAPL", "BUY", Shares::of(100), Shares::of(100), px("10"),
                                     money("1000"), money("0.80"), e.ctx->now_iso()});
        auto os = mk_ord(e, "ord-eb-s", "B-EBS", "AAPL", Action::Sell, 50, "12", OrderStatus::Filled, false);
        os.bot_id = eb.id;
        os.leg_type = storage::LegType::TpTier;
        os.cycle_count = 1;
        os.etf_basket_id = "bsk-1";
        os.booked_realized_profit_usd = money("100");
        os.booked_skimmed_profit_usd = money("50");
        e.ledger->save_order(os);
        e.ledger->record_order_fill({"feb-s", os.id, "B-EBS", "AAPL", "SELL", Shares::of(50), Shares::of(50), px("12"),
                                     money("600"), money("0.48"), e.ctx->now_iso()});

        (void)engine::apply_tentative_price_correction(*e.ctx, ob, px("9"));
        auto eb_a = e.ledger->get_bot(eb.id);
        REQUIRE(eb_a.has_value());
        CHECK(eb_a->etf_constituents[0].total_cost_basis == money("450.36"));
        CHECK(eb_a->etf_constituents[0].avg_cost == px("9.00"));
        CHECK(eb_a->etf_constituents[0].realized_pnl_usd == money("50.04"));
        CHECK(eb_a->realized_profit_usd == money("50.04"));
        CHECK(eb_a->skimmed_profit_usd == money("25.02"));
        const auto pools = e.ctx->pools();
        CHECK(pools.skimmed_cash_pool_usd == money("25.02"));
        CHECK(pools.broker_cash_usd == money("10075.06"));
    }
}

}  // TEST_SUITE
