// Wave 0 Phase 2 Re-Audit (D01/D04/D05/D07 — V-P1-1..V-P1-8) regression suite.
#include "api/app_server.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "broker/sidecar_supervisor.hpp"
#include "core/crypto.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/etf/etf_bot_plan.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/order_updates.hpp"
#include "market/calendar_twse.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "market/quote_board.hpp"
#include "m2_http_client.hpp"
#include "m3_env.hpp"
#include "m3_mock_http.hpp"
#include "m4a_support.hpp"
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace gt;
using namespace std::chrono_literals;
using core::Money;
using core::Px;
using core::Ratio;
using core::Shares;
using m4a::money;
using m4a::px;
using m4a::ratio;
using m4a::tpe;

broker::BrokerAccountBalance tw_bal(Money bank, std::vector<broker::BrokerSettlement> rows) {
    broker::BrokerAccountBalance b;
    b.currency = "TWD";
    b.available_cash = bank;
    b.total_cash = bank;
    Money net, pay;
    for (const auto& r : rows) {
        net = net + r.amount;
        if (r.amount.is_negative()) pay = pay + (-r.amount);
    }
    b.pending_payable = pay;
    b.pending_settlement = net;
    b.settlement_verified = true;
    b.buy_settlements_prefunded = false;
    b.settlement_rows = std::move(rows);
    return b;
}

storage::OrderFill make_fill(const std::string& id, const std::string& ord_id, const std::string& sym,
                             const std::string& action, const std::string& created_at, std::int64_t qty, Px price,
                             Money notional, Money fee) {
    storage::OrderFill f;
    f.id = id;
    f.order_id = ord_id;
    f.broker_order_id = "brk-" + id;
    f.symbol = sym;
    f.action = action;
    f.delta_qty = Shares::of(qty);
    f.cum_filled_qty = Shares::of(qty);
    f.fill_price = price;
    f.notional_usd = notional;
    f.fee_usd = fee;
    f.created_at = created_at;
    return f;
}

broker::FeedJson obj(std::initializer_list<std::pair<const char*, broker::FeedJson>> kvs) {
    broker::FeedJson j = broker::FeedJson::object();
    for (const auto& [k, v] : kvs) j[k] = v;
    return j;
}

struct SidecarEnv {
    m3test::MockHttp http;
    core::SystemClock clock;
    market::TwseCalendarRegistry cal;
    market::QuoteBoard board;
    broker::SessionPool pool;
    feeds::MarketDataProvider md_tw{feeds::MdpOptions{core::Market::TW, 60'000, true, false}, http, clock, cal};
    feeds::MarketDataProvider md_us{feeds::MdpOptions{core::Market::US, 60'000, true, false}, http, clock, cal};
    std::shared_ptr<broker::SidecarSupervisor> sup;
    broker::ShioajiCredentials creds{"key-p3", "sec-p3", "", "", "", true};

    explicit SidecarEnv(int ping_ms = 5'000) {
        sup = std::make_shared<broker::SidecarSupervisor>(m3test::sim_supervisor(ping_ms), clock);
        REQUIRE(sup->start().has_value());
    }
    ~SidecarEnv() {
        if (sup) sup->stop();
    }
    broker::ShioajiDeps tw_deps() { return {sup, md_tw, board, clock, cal, pool}; }
    broker::ShioajiDeps us_deps() { return {sup, md_us, board, clock, cal, pool}; }
    void configure(broker::FeedJson cfg) { REQUIRE(sup->call("fake.configure", std::move(cfg)).has_value()); }
    broker::FeedJson state() {
        auto r = sup->call("fake.state", broker::FeedJson::object());
        REQUIRE(r.has_value());
        return *r;
    }
};

}  // namespace

TEST_SUITE("wave0.p3_fixes") {
    TEST_CASE("V-P1-1: Delayed next-day sync / mark_filled uses order trade date instead of order_fills.created_at") {
        // 1) TW Live: Monday (2026-12-07) BUY 500,000 synced on Tuesday (2026-12-08T02:00:00Z).
        //    Shioaji already posted -500,712 on Wednesday (2026-12-09). Must NOT double-deduct into Thursday!
        {
            m4a::Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 30), false);
            e.set_cash(money("499288"));  // 1,000,000 bank - 500,712 Monday buy
            storage::OrderRecord ord;
            ord.id = "ord-mon-buy";
            ord.broker_order_id = "brk-mon-buy";
            ord.broker_type = core::BrokerType::ShioajiTwLive;
            ord.leg_type = storage::LegType::Spot;
            ord.symbol = "2330";
            ord.action = core::Action::Buy;
            ord.order_type = storage::OrderKind::Lmt;
            ord.tif = storage::TifType::Rod;
            ord.quantity = Shares::of(500);
            ord.filled_quantity = Shares::of(500);
            ord.limit_price = px("1000");
            ord.fill_price = px("1000");
            ord.status = core::OrderStatus::Filled;
            ord.submitted_et_date = "2026-12-07";
            ord.effective_et_date = "2026-12-07";
            ord.created_at = "2026-12-07T02:00:00Z";
            ord.updated_at = "2026-12-08T02:00:00Z";
            e.ledger->save_order(ord);
            // Fill synced/marked on Tuesday 2026-12-08!
            e.ledger->record_order_fill(make_fill("f-mon-buy", ord.id, "2330", "BUY", "2026-12-08T02:00:00Z", 500,
                                                  px("1000"), money("500000"), money("712")));

            e.mock->balance = tw_bal(money("1000000"), {
                {"2026-12-08", Money{}, 0, "TWD"},
                {"2026-12-09", money("-500712"), 1, "TWD"},
                {"2026-12-10", Money{}, 2, "TWD"},
            });
            const auto twp = engine::tw_combined_payable(*e.ctx, *e.mock->balance, e.mock->balance->pending_payable);
            CHECK(twp.statutory == money("500712"));  // NOT 1,001,424!
            CHECK(twp.net_for_reconcile_statutory == money("-500712"));
            engine::CashGateOptions opt;
            opt.symbol = "2330";
            CHECK(engine::evaluate_buy_cash_gate(*e.ctx, money("100000"), opt).allowed);
        }

        // 2) US Live: Monday (2026-12-07) SELL $50,000 marked filled on Tuesday (2026-12-08T15:00:00Z).
        //    On Tuesday (T+1), it is ALREADY settled -> recent_unsettled_fill_cashflows sell_net MUST be 0!
        {
            m4a::Env e(core::BrokerType::ShioajiLive, m4a::ny("2026-12-08", 11, 0), false);
            storage::OrderRecord ord;
            ord.id = "ord-us-mon-sell";
            ord.broker_order_id = "brk-us-mon-sell";
            ord.broker_type = core::BrokerType::ShioajiLive;
            ord.leg_type = storage::LegType::Spot;
            ord.symbol = "NVDA";
            ord.action = core::Action::Sell;
            ord.order_type = storage::OrderKind::Lmt;
            ord.tif = storage::TifType::Day;
            ord.quantity = Shares::of(500);
            ord.filled_quantity = Shares::of(500);
            ord.limit_price = px("100");
            ord.fill_price = px("100");
            ord.status = core::OrderStatus::Filled;
            ord.submitted_et_date = "2026-12-07";
            ord.effective_et_date = "2026-12-07";
            ord.created_at = "2026-12-07T16:00:00Z";
            ord.updated_at = "2026-12-08T15:00:00Z";
            e.ledger->save_order(ord);
            e.ledger->record_order_fill(make_fill("f-us-mon-sell", ord.id, "NVDA", "SELL", "2026-12-08T15:00:00Z", 500,
                                                  px("100"), money("50000"), money("40")));

            const auto [buy_unsettled, sell_unsettled] = engine::recent_unsettled_fill_cashflows(*e.ctx);
            CHECK(buy_unsettled == Money{});
            CHECK(sell_unsettled == Money{});
        }
    }

    TEST_CASE("V-P1-2: TW Custom ETF PriceBand never increments attempts or permanently halts TP/Tier 3") {
        m4a::Env e(core::BrokerType::ShioajiTwSim, tpe("2026-12-08", 10, 0), false);
        e.set_cash(money("2000000"));
        m4b::set_quote(e, "2330", "1000");
        e.mock->quotes["2330"] = px("1000");
        e.mock->limits = {px("900"), px("1100")};  // limit_up = 1100

        storage::CustomEtf etf;
        etf.id = "etf-tw-band";
        etf.ticker = "TWAI";
        etf.name = "TW AI";
        etf.broker_mode = core::BrokerType::ShioajiTwSim;
        storage::EtfConstituent c;
        c.symbol = "2330";
        c.name_zh = "台積電";
        c.target_weight_pct = ratio("100");
        c.shares = Shares::of(100);
        c.avg_cost = px("1000");
        c.total_cost_basis = money("100000");
        etf.constituents = {c};
        e.ledger->save_custom_etf(etf, e.ctx->now_iso());

        storage::BotConfig bot;
        bot.id = "bot-etf-band";
        bot.name = "TWAI Bot";
        bot.symbol = "TWAI";
        bot.custom_etf_id = etf.id;
        bot.broker_mode = core::BrokerType::ShioajiTwSim;
        bot.status = core::BotStatus::Holding;
        bot.budget_usd = money("200000");
        bot.total_shares = Shares::of(100);
        bot.avg_cost = px("1000");
        bot.total_cost_basis = money("100000");
        bot.etf_constituents = {c};
        bot.tranches.clear();
        storage::TakeProfitTierState tp1;
        tp1.tier = 1;
        tp1.label = "TP1";
        tp1.status = core::TierStatus::Submitted;
        tp1.etf_fired_date = "2026-12-07";
        tp1.etf_basket_id = "bsk-tp1-band";
        storage::EtfBasketLeg leg;
        leg.symbol = "2330";
        leg.planned_shares = Shares::of(100);
        leg.filled_shares = Shares::of(0);
        tp1.etf_legs = {leg};
        bot.tp_tiers = {tp1};
        e.ledger->save_bot(bot, e.ctx->now_iso());

        // Queued TP1 SELL with floor 1200 > today's limit_up 1100 -> BlockCode::PriceBand
        storage::QueuedCompensationOrder comp;
        comp.id = "comp-etf-band-1";
        comp.source = storage::CompSource::Bot;
        comp.bot_id = bot.id;
        comp.bot_name = bot.name;
        comp.custom_etf_id = etf.id;
        comp.etf_basket_id = tp1.etf_basket_id;
        comp.cycle_count = bot.cycle_count;
        comp.is_gap_fill = true;
        comp.leg_type = storage::LegType::TpTier;
        comp.leg_index = 1;
        comp.symbol = "2330";
        comp.action = core::Action::Sell;
        comp.quantity = Shares::of(100);
        comp.original_trigger_price = px("1200");
        comp.min_sell_floor_price = px("1200");
        comp.order_type = storage::OrderKind::Lmt;
        comp.tif = storage::TifType::Rod;
        comp.status = core::CompStatus::Queued;
        comp.created_at = e.ctx->now_iso();
        e.ledger->save_compensation_order(comp, e.ctx->now_iso());

        for (int i = 0; i < 6; ++i) {
            (void)engine::etf::process_etf_bot_compensations(*e.ctx, *e.gw, false);
            e.clock.advance_ms(200'000);  // past 180s backoff
        }
        const auto after_comp = e.ledger->get_compensation_order(comp.id).value();
        CHECK(after_comp.status == core::CompStatus::Queued);
        CHECK(after_comp.wait_code == "band_wait");
        const auto after_bot = e.ledger->get_bot(bot.id).value();
        CHECK(after_bot.tp_tiers[0].etf_legs[0].attempts == 0);
        CHECK(after_bot.tp_tiers[0].etf_legs[0].halt_reason.empty());
    }

    TEST_CASE("V-P1-3, V-P1-4, V-P1-5, V-P1-6, V-P1-7: Sidecar queue deadline, lanes ping, US fractional fill, crash & rollback") {
        // 1) RpcError::outcome_unknown honors explicit outcome_unknown:false pre-send proof while failing closed otherwise
        {
            broker::RpcError pre;
            pre.transport = true;
            pre.data = broker::FeedJson::object();
            pre.data["outcome_unknown"] = false;
            CHECK_FALSE(pre.outcome_unknown());

            broker::RpcError post;
            post.transport = true;
            CHECK(post.outcome_unknown());
        }

        // 2) Real fake sidecar: sys.ping lane telemetry + QUEUE_EXPIRED + US fractional fill + on_connected rollback
        {
            SidecarEnv e(5'000);
            auto ping = e.sup->call("sys.ping", broker::FeedJson::object());
            REQUIRE(ping.has_value());
            REQUIRE(ping->contains("lanes"));
            CHECK((*ping)["lanes"].is_object());

            broker::ShioajiTWBroker tw(e.tw_deps(), e.creds);
            REQUIRE(tw.connect().connected);
            const std::string sid = tw.session_id();
            REQUIRE(e.pool.refcount(sid) == 1);
            CHECK(e.state()["logins"][sid] == 1);

            // V-P1-7: Sibling US broker fails on_connected (no H account) -> rolls back pool/session/login_id
            // and NEVER force-kicks healthy TW sibling on ensure_connected()!
            e.configure(obj({{"us_account_absent", true}}));
            broker::ShioajiUSBroker us_bad(e.us_deps(), e.creds);
            CHECK_FALSE(us_bad.connect().connected);
            CHECK(us_bad.session_id().empty());
            CHECK(us_bad.login_id() == 0);
            CHECK(e.pool.refcount(sid) == 1);
            CHECK_FALSE(us_bad.ensure_connected());
            CHECK(e.state()["logins"][sid] == 1);  // TW sibling was NEVER kicked!
            CHECK(tw.is_healthy());

            // V-P1-4: US fractional fills are parsed with exact Ratio and trigger NeedsReview (whole sum 0.5+2.5=3.0 stays whole)
            e.configure(obj({{"us_account_absent", false}, {"fractional_us_trade", true}}));
            broker::ShioajiUSBroker us(e.us_deps(), e.creds);
            REQUIRE(us.connect().connected);
            const auto trades = us.list_all_trades();
            const auto find_t = [&](const std::string& id) -> const broker::BrokerTradeStatus* {
                for (const auto& t : trades) {
                    if (t.broker_order_id == id) return &t;
                }
                return nullptr;
            };
            const auto* frac = find_t("frac-us-1");
            REQUIRE(frac != nullptr);
            CHECK(frac->has_fractional_fill);
            REQUIRE(frac->exact_filled_qty.has_value());
            CHECK(*frac->exact_filled_qty == ratio("2.5"));
            CHECK(frac->avg_fill_price == std::optional<Px>(px("108")));  // (0.5*100 + 2.0*110) / 2.5 = 108

            const auto* whole = find_t("whole-us-1");
            REQUIRE(whole != nullptr);
            CHECK_FALSE(whole->has_fractional_fill);
            CHECK(whole->filled_qty == Shares::of(3));
            CHECK(whole->avg_fill_price == std::optional<Px>(px("108.3333")));

            // Feed fractional trade into engine order_updates -> must enter NeedsReview!
            m4a::Env eng(core::BrokerType::ShioajiLive, m4a::ny("2026-12-08", 11, 0), false);
            storage::OrderRecord uo;
            uo.id = "ord-frac-1";
            uo.broker_order_id = "frac-us-1";
            uo.broker_type = core::BrokerType::ShioajiLive;
            uo.leg_type = storage::LegType::Spot;
            uo.symbol = "AAPL";
            uo.action = core::Action::Buy;
            uo.order_type = storage::OrderKind::Lmt;
            uo.tif = storage::TifType::Day;
            uo.quantity = Shares::of(3);
            uo.limit_price = px("110");
            uo.status = core::OrderStatus::Submitted;
            uo.created_at = eng.ctx->now_iso();
            uo.updated_at = uo.created_at;
            eng.ledger->save_order(uo);
            (void)engine::process_single_order_update(*eng.ctx, *frac);
            CHECK(eng.ledger->get_order_by_id(uo.id)->status == core::OrderStatus::NeedsReview);

            // V-P1-3: Stall order lane with a slow order.sync while sending order.place with max_queue_ms=80 -> QUEUE_EXPIRED!
            e.configure(obj({{"order_sync_delay_ms", 450}}));
            const std::int64_t places_before = e.state()["place_calls"].get<std::int64_t>();
            auto slow_sync = std::async(std::launch::async, [&] {
                return e.sup->call("order.sync", obj({{"session_id", sid}, {"account", "us"}}), 5'000);
            });
            std::this_thread::sleep_for(60ms);
            auto place_r = e.sup->call(
                "order.place",
                obj({{"session_id", sid}, {"account", "us"}, {"code", "AAPL"}, {"action", "Buy"},
                     {"price_type", "LMT"}, {"time_in_force", "DAY"}, {"price", "190"}, {"quantity", 1},
                     {"timeout_ms", 8000}, {"max_queue_ms", 80}}),
                5'000);
            REQUIRE(slow_sync.get().has_value());
            REQUIRE_FALSE(place_r.has_value());
            CHECK(place_r.error().code == -32025);
            CHECK_FALSE(place_r.error().outcome_unknown());
            CHECK(e.state()["place_calls"].get<std::int64_t>() == places_before);  // NEVER reached SDK!

            // V-P1-6: Unexpected sidecar kill degrades broker IMMEDIATELY (without waiting 5s ping) and place_order
            // rejects cleanly instead of locking Unknown!
            e.configure(obj({{"order_sync_delay_ms", 0}}));
            e.sup->kill_process_for_test();
            REQUIRE(m3test::wait_for([&] { return !tw.is_healthy() && !e.sup->ready(); }, 1'500));
            broker::BrokerOrderRequest req;
            req.symbol = core::Symbol("2330");
            req.action = core::Action::Sell;
            req.quantity = Shares::of(1000);
            req.order_type = core::OrderType::Lmt;
            req.limit_price = core::OrderPx::snap(px("1000"), px("1"), core::Round::HalfEven).value();
            req.tif = storage::TifType::Rod;
            const auto rej = tw.place_order(req);
            CHECK(rej.status == broker::OrderOutcome::Rejected);  // NEVER Unknown!
        }
    }

    TEST_CASE("V-P1-8: AuthService & /api/health stay reachable for emergency kill-all even if foreground ledger DB is corrupt") {
        m4capi::Rig rig;
        const std::string origin = "http://127.0.0.1:" + std::to_string(rig.port);
        // Set a PIN via PUT /api/settings (minimum 8 chars)
        const auto set_pin = rig.call("PUT", "/api/settings", R"({"access_pin":"24681099"})", "paper", {{"Origin", origin}});
        REQUIRE(set_pin.status == 200);

        // Switch foreground to paper_tw, then destroy paper_tw's trading ledger kv_store table!
        const m2test::Headers pin_hdrs{
            {"X-Access-Pin", "24681099"}, {"X-Account-Id", "paper"}, {"Origin", origin}, {"Content-Type", "application/json"}};
        REQUIRE(m2test::request(rig.port, "POST", "/api/accounts/switch", pin_hdrs, R"({"account_id":"paper_tw"})").status == 200);
        {
            auto db = storage::SqliteDb::open(rig.data.path() / "grid_trader_paper_tw.db");
            db.exec("DROP TABLE kv_store");
        }

        // Unauthenticated GET /api/health MUST still return 200 with has_pin=true (no ledger or SecretsStore hit!)
        const auto h = m2test::request(rig.port, "GET", "/api/health");
        CHECK(h.status == 200);
        const auto hj = nlohmann::json::parse(h.body);
        CHECK(hj["has_pin"] == true);

        // Emergency POST /api/accounts/kill-all with valid PIN MUST pass auth (HTTP 200, NOT 503 lockout!)
        const auto ka = m2test::request(rig.port, "POST", "/api/accounts/kill-all", pin_hdrs, R"({"include_paper":true})");
        CHECK(ka.status == 200);

        // Cross-account POST /api/kill-switch on healthy paper MUST also succeed (HTTP 200)!
        const auto ks = m2test::request(rig.port, "POST", "/api/kill-switch", pin_hdrs, R"({"enabled":true})");
        CHECK(ks.status == 200);
    }
}
