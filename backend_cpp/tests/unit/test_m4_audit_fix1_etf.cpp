// M4-Fix-1 red-team audit wave 1, group C (custom ETF / corporate actions) regressions - every case fails on the
// pre-fix code:
//   P0-3   persisted split history + sync date (ConfigDb <-> MarketDataProvider); a real account's synthetic NAV fails
//          CLOSED on an unverified post-split print (stale split sync / missing Yahoo cross-check) and the ETF bot
//          never fires on it
//   P1-8   a user-cancelled ETF-bot leg (order or queued refill) is held for the day, never re-sent next cycle
//   P1-9   pause / stop-buy / kill halt in-flight ETF baskets; a resume never refills them without a fresh trigger
//   P1-10  the live server wires the TWSE TWT48U + TPEx ex-rights fetcher (never the network with --offline) and
//          shares the persisted split history with every market data provider
//   P1-11  ETF bots and their constituents are covered by the TW corporate-action guard
#include "m4b_support.hpp"

#include "api/app_server.hpp"
#include "engine/bot_evaluate.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/comp_exec.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_bot_plan.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/etf/etf_nav.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_updates.hpp"
#include "engine/spot_orders.hpp"
#include "storage/config_db.hpp"
#include "storage/data_store.hpp"

#include <chrono>
#include <thread>

using namespace m4b;
namespace etf = gt::engine::etf;

namespace {

std::optional<std::string> no_env(std::string_view) { return std::nullopt; }

// A Yahoo /v8/finance/chart document (JSON floats like Yahoo), US bars stamped 14:30 UTC.
std::string chart(const std::vector<std::pair<const char*, const char*>>& closes, const std::string& meta, const std::string& splits) {
    std::string ts, c, v;
    for (const auto& [d, close] : closes) {
        const std::int64_t t = core::to_utc_ms({core::parse_iso_date(d).value(), {14, 30, 0, 0}}, 0) / 1000;
        ts += (ts.empty() ? "" : ",") + std::to_string(t);
        c += (c.empty() ? "" : ",") + std::string(close);
        v += (v.empty() ? "" : ",") + std::string("1000");
    }
    return R"({"chart":{"result":[{"meta":{)" + meta + R"(},"timestamp":[)" + ts + R"(],"events":{"splits":{)" + splits +
           R"(}},"indicators":{"quote":[{"open":[)" + c + "],\"high\":[" + c + "],\"low\":[" + c + "],\"close\":[" + c +
           "],\"volume\":[" + v + "]}]}}],\"error\":null}}";
}

std::string split_event(const char* date, int num, int den) {
    const std::int64_t t = core::to_utc_ms({core::parse_iso_date(date).value(), {14, 30, 0, 0}}, 0) / 1000;
    return "\"" + std::to_string(t) + "\":{\"date\":" + std::to_string(t) + ",\"numerator\":" + std::to_string(num) +
           ",\"denominator\":" + std::to_string(den) + "}";
}

// A real (mock-broker) account whose engine context also sees a free market data provider (split history).
void attach_md(Env& e, bool enable_live) {
    const core::Market m = core::market_of(e.settings.broker_type);
    e.md = std::make_unique<feeds::MarketDataProvider>(feeds::MdpOptions{m, 60'000, enable_live, false}, e.http, e.clock, e.cal);
    engine::EngineDeps d;
    d.account = e.settings.broker_type;
    d.ledger = e.ledger.get();
    d.broker = e.broker;
    d.clock = &e.clock;
    d.calendar = &e.cal;
    d.calendar_rw = &e.cal;
    d.settings = [&e] { return e.settings; };
    d.marker_dir = e.dir.path();
    d.on_event = [&e](const engine::EngineEvent& ev) { e.events.push_back(ev); };
    d.on_notify = [&e](const std::vector<engine::EngineEvent>& v) { e.notified.insert(e.notified.end(), v.begin(), v.end()); };
    d.market_data = e.md.get();
    e.gw.reset();
    e.ctx = std::make_unique<engine::EngineContext>(std::move(d));
    e.ctx->set_recovery_complete(true);
    e.gw = std::make_unique<engine::OrderGateway>(*e.ctx);
}

std::string make_etf(Env& e, const char* a, const char* pa, const char* b, const char* pb) {
    set_quote(e, a, pa);
    set_quote(e, b, pb);
    e.set_cash(money("5000000"));
    etf::CreateEtfRequest r;
    r.ticker = core::market_of(e.settings.broker_type) == core::Market::TW ? "TW-AI" : "AI-DUO";
    r.name = "雙成分測試籃子";
    r.constituents = {{a, ratio("50"), "", ""}, {b, ratio("50"), "", ""}};
    return etf::create_custom_etf(*e.ctx, r)["id"].get<std::string>();
}

storage::BotConfig make_bot(Env& e, const std::string& etf_id, const char* drop1, const char* budget = "20000") {
    engine::CreateBotRequest req;
    req.custom_etf_id = etf_id;
    req.budget_usd = money(budget);
    req.reference_high = px("100");
    req.buy_drops_pct = {ratio(drop1), ratio("10"), ratio("20")};
    return engine::create_bot(*e.ctx, *e.gw, req).bot;
}

void tick(Env& e, const std::string& bot_id) {
    (void)engine::evaluate_bot(*e.ctx, *e.gw, bot_id);
    (void)engine::process_compensation_queue(*e.ctx, *e.gw);
}

std::optional<storage::OrderRecord> open_order(Env& e, const std::string& sym) {
    for (auto& o : e.ledger->list_open_orders()) {
        if (o.symbol == sym) return o;
    }
    return std::nullopt;
}

void report(Env& e, const storage::OrderRecord& o, broker::TradeStatus st, std::int64_t filled) {
    broker::BrokerTradeStatus u;
    u.broker_order_id = o.broker_order_id;
    u.symbol = o.symbol;
    u.action = o.action;
    u.has_action = true;
    u.order_datetime_ms = e.clock.now_utc_ms();
    u.status = st;
    u.order_qty = o.quantity;
    u.filled_qty = Shares::of(filled);
    if (filled > 0) u.avg_fill_price = o.limit_price;
    e.mock->set_status(o.broker_order_id, st, o.quantity.count(), filled, u.avg_fill_price, o.symbol, o.action);
    (void)engine::process_single_order_update(*e.ctx, u);
}

const storage::EtfBasketLeg& leg_of(const storage::BotConfig& b, std::size_t tranche, const std::string& sym) {
    for (const auto& l : b.tranches.at(tranche).etf_legs) {
        if (l.symbol == sym) return l;
    }
    throw std::runtime_error("no leg " + sym);
}

std::int64_t comps_for(Env& e, const std::string& sym) {
    std::int64_t n = 0;
    for (const auto& c : e.ledger->list_compensation_orders()) n += (c.symbol == sym && c.status == core::CompStatus::Queued) ? 1 : 0;
    return n;
}

std::int64_t placed_for(Env& e, const std::string& sym) {
    const std::lock_guard<std::mutex> lock(e.mock->mu);
    return std::count_if(e.mock->placed.begin(), e.mock->placed.end(), [&](const auto& r) { return r.symbol.value() == sym; });
}

}  // namespace

TEST_SUITE("m4.fix1.etf") {
    TEST_CASE("P0-3: Yahoo splits + sync date persist in the config DB; a fresh provider hydrates / lazily re-reads them") {
        TempDir dir;
        storage::ConfigDb cfg(dir.path() / "grid_trader.db");
        core::ManualClock clock(ny("2026-12-04", 16), 1'000'000);
        market::TwseCalendarRegistry cal;
        m3test::MockHttp http, dead;
        http.on("/chart/NVDA?", 200,
                chart({{"2026-12-02", "200"}, {"2026-12-03", "101"}, {"2026-12-04", "100"}}, R"("regularMarketPrice":100.0)",
                      split_event("2026-12-03", 2, 1)));
        const feeds::MdpOptions live{core::Market::US, 60'000, true, false};
        feeds::MarketDataProvider late(live, dead, clock, cal);
        late.set_split_store(&cfg);  // attached while the DB is still empty
        feeds::MarketDataProvider a(live, http, clock, cal);
        a.set_split_store(&cfg);
        (void)a.get_raw_quote_no_override("NVDA");
        const auto [rows, sync] = cfg.get_stock_splits("NVDA");
        REQUIRE(rows.size() == 1);
        CHECK(rows[0].split_date == "2026-12-03");
        CHECK(rows[0].ratio == ratio("2"));
        CHECK(sync == "2026-12-04");
        // a restart: a brand-new provider (no network) knows the split and its verification date
        feeds::MarketDataProvider b(live, dead, clock, cal);
        b.set_split_store(&cfg);
        CHECK(b.splits("NVDA").size() == 1);
        CHECK(b.split_sync_date("NVDA") == "2026-12-04");
        auto chk = b.split_factor_checked("NVDA", "2026-12-01", "2026-12-04", "", true);
        CHECK(chk.factor == ratio("2"));
        CHECK(chk.verified);
        chk = b.split_factor_checked("NVDA", "2026-12-01", "2026-12-07", "", true);  // the sync does not reach 12-07
        CHECK_FALSE(chk.verified);
        CHECK(b.split_factor_checked("NVDA", "2026-12-01", "2026-12-07", "", false).verified);
        CHECK(b.split_factor_checked("NVDA", "2026-12-07", "2026-12-07", "", true).verified);  // base session itself
        CHECK(b.split_factor_checked("NVDA", "2026-12-03", "2026-12-04", "", true).factor == ratio("1"));  // (since, until]
        CHECK_FALSE(b.split_factor_checked("NVDA", "", "2026-12-04", "", false).verified);
        // the provider attached before the write lazily re-reads the stale symbol from the shared DB
        CHECK(late.split_sync_date("NVDA").empty());
        CHECK(late.split_factor_checked("NVDA", "2026-12-01", "2026-12-04", "", true).verified);
        CHECK(late.split_factor_checked("NVDA", "2026-12-01", "2026-12-04", "", true).factor == ratio("2"));
        // an unchanged refetch never rewrites the row (updated_at stays)
        const std::string stamp = rows[0].updated_at;
        clock.advance_ms(120'000);
        (void)a.get_raw_quote_no_override("NVDA");
        CHECK(cfg.get_stock_splits("NVDA").first.at(0).updated_at == stamp);
    }

    TEST_CASE("P0-3: a real account's ETF NAV holds on an unverified post-split print and the bot never fires on it") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        attach_md(e, false);  // real account, Yahoo not reachable: verification is still REQUIRED
        const std::string id = make_etf(e, "NVDA", "100", "AVGO", "200");
        const auto bot0 = make_bot(e, id, "5");  // T1 at NAV 95
        tick(e, bot0.id);
        CHECK(e.mock->place_calls == 0);  // NAV 100 above every line
        // ex-date: NVDA trades 2:1 split-adjusted but Yahoo has not published the split yet
        e.clock.set_utc_ms(ny("2026-12-08", 11));
        set_quote(e, "NVDA", "50");
        const auto def = e.ledger->get_custom_etf(id).value();
        const etf::QuoteMap quotes{{"NVDA", e.mock->get_quote("NVDA")}, {"AVGO", e.mock->get_quote("AVGO")}};
        auto nav = etf::evaluate_virtual_nav(*e.ctx, def, quotes);
        CHECK(nav.held);
        CHECK(nav.unverified == std::vector<std::string>{"AVGO", "NVDA"});
        CHECK(nav.nav == px("100"));  // never the fake 75
        const auto m = etf::snapshot_market(*e.ctx, def, &bot0, nullptr);
        CHECK_FALSE(m.nav_ok);
        CHECK(etf::market_blocker(*e.ctx, m).find("尚未完成拆合股驗證") != std::string::npos);
        for (int i = 0; i < 3; ++i) tick(e, bot0.id);
        CHECK(e.mock->place_calls == 0);  // T1 / T2 / T3 lines (95 / 90 / 80) never fire on the fake crash
        CHECK_FALSE(has_event(e.events, "etf_bot_basket_sent"));
        // Yahoo publishes the split (persisted, synced through 12-08): the NAV is verified and correct
        storage::ConfigDb cfg(e.dir.path() / "grid_trader.db");
        cfg.merge_stock_splits("NVDA", {{"2026-12-08", ratio("2")}}, "2026-12-08", "2026-12-08T16:00:00+00:00");
        cfg.merge_stock_splits("AVGO", {}, "2026-12-08", "2026-12-08T16:00:00+00:00");
        e.md->set_split_store(&cfg);
        nav = etf::evaluate_virtual_nav(*e.ctx, def, quotes);
        CHECK_FALSE(nav.held);
        CHECK(nav.nav == px("100"));
        tick(e, bot0.id);
        CHECK(e.mock->place_calls == 0);
        // a paper sandbox without live Yahoo data does not require the verification (Python parity)
        Env p(core::BrokerType::Paper, ny("2026-12-08", 11), true);
        CHECK(etf::require_split_verification(*p.ctx) == false);  // no provider attached + paper
        CHECK(etf::require_split_verification(*e.ctx));
    }

    TEST_CASE("P0-3: a pre-market print dated after the base session without any Yahoo cross-check is unverified") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-08", 7), false);
        attach_md(e, false);
        storage::ConfigDb cfg(e.dir.path() / "grid_trader.db");
        cfg.merge_stock_splits("NVDA", {}, "2026-12-07", "2026-12-07T21:00:00+00:00");
        cfg.merge_stock_splits("AVGO", {}, "2026-12-07", "2026-12-07T21:00:00+00:00");
        e.md->set_split_store(&cfg);
        const std::string req_d = etf::effective_base_date(*e.ctx);
        REQUIRE(req_d == "2026-12-07");
        storage::CustomEtf def;
        def.id = "etf-pre";
        def.ticker = "AI-DUO";
        def.broker_mode = core::BrokerType::ShioajiSim;
        def.constituents = {{"NVDA", "", "", ratio("50"), {}, {}, {}, {}, {}}, {"AVGO", "", "", ratio("50"), {}, {}, {}, {}, {}}};
        def.base_prices = {{"NVDA", px("100")}, {"AVGO", px("200")}};
        def.base_prices_dates = {{"NVDA", "2026-12-07"}, {"AVGO", "2026-12-07"}};
        def.base_prices_date = "2026-12-07";
        etf::QuoteMap quotes;
        for (const auto& [sym, price] : std::vector<std::pair<std::string, const char*>>{{"NVDA", "50"}, {"AVGO", "200"}}) {
            feeds::Quote q = live_quote(sym, price, core::Market::US);
            q.ts_utc_ms = e.clock.now_utc_ms();  // a 07:00 ET broker print of 12-08
            quotes[sym] = q;
        }
        REQUIRE(etf::quote_effective_date(*e.ctx, &quotes["NVDA"], req_d) == "2026-12-08");
        const auto nav = etf::evaluate_virtual_nav(*e.ctx, def, quotes);
        CHECK(nav.held);  // pre-fix: the missing cross-check passed silently -> NAV 75
        CHECK(nav.unverified == std::vector<std::string>{"AVGO", "NVDA"});
        CHECK(nav.nav == px("100"));
    }

    TEST_CASE("P1-8: a user-cancelled ETF-bot leg (order or queued refill) is held for the day, never re-sent") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        const std::string id = make_etf(e, "NVDA", "100", "AVGO", "200");
        const auto bot0 = make_bot(e, id, "0");  // T1 at NAV 100: the basket goes out now
        tick(e, bot0.id);
        REQUIRE(e.mock->place_calls == 2);
        const auto avgo = open_order(e, "AVGO").value();
        const engine::Json res = engine::cancel_order_by_id(*e.ctx, avgo.id);
        CHECK(res["message"].get<std::string>().find("不會自動重掛") != std::string::npos);
        report(e, avgo, broker::TradeStatus::Cancelled, 0);
        CHECK(leg_of(*e.ledger->get_bot(bot0.id), 0, "AVGO").user_hold_date == std::optional<std::string>("2026-12-07"));
        for (int i = 0; i < 3; ++i) tick(e, bot0.id);
        CHECK(placed_for(e, "AVGO") == 1);  // pre-fix: re-queued and re-sent within one cycle
        CHECK(comps_for(e, "AVGO") == 0);
        // a cancel in the broker app on a US account is NOT a GridTrader cancel: that leg is refilled
        const auto nvda = open_order(e, "NVDA").value();
        report(e, nvda, broker::TradeStatus::Cancelled, 0);
        (void)engine::evaluate_bot(*e.ctx, *e.gw, bot0.id);
        std::optional<storage::QueuedCompensationOrder> gap;
        for (const auto& c : e.ledger->list_compensation_orders()) {
            if (c.symbol == "NVDA" && c.status == core::CompStatus::Queued) gap = c;
        }
        REQUIRE(gap.has_value());
        // cancelling that queued refill sticks as well
        const auto cancelled = engine::cancel_compensation_order(*e.ctx, gap->id);
        CHECK(cancelled.resolution_note.find("不會自動重排") != std::string::npos);
        CHECK(leg_of(*e.ledger->get_bot(bot0.id), 0, "NVDA").user_hold_date == std::optional<std::string>("2026-12-07"));
        const std::int64_t nv_sent = placed_for(e, "NVDA");
        for (int i = 0; i < 3; ++i) tick(e, bot0.id);
        CHECK(placed_for(e, "NVDA") == nv_sent);
        CHECK(comps_for(e, "NVDA") == 0);
    }

    TEST_CASE("P1-9: pause / stop-buy / kill halt in-flight ETF baskets; a resume needs a fresh NAV trigger") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        const std::string id = make_etf(e, "NVDA", "100", "AVGO", "200");
        const auto bot0 = make_bot(e, id, "0");
        tick(e, bot0.id);
        REQUIRE(e.mock->place_calls == 2);
        report(e, open_order(e, "NVDA").value(), broker::TradeStatus::Filled, open_order(e, "NVDA")->quantity.count());
        const auto avgo = open_order(e, "AVGO").value();  // still resting: the basket is half done
        SUBCASE("pause -> resume") {
            REQUIRE(engine::set_bot_paused(*e.ctx, bot0.id, true));
            CHECK(leg_of(*e.ledger->get_bot(bot0.id), 0, "AVGO").halt_reason == etf::kHaltPaused);
            CHECK(leg_of(*e.ledger->get_bot(bot0.id), 0, "NVDA").halt_reason.empty());  // a complete leg is untouched
            report(e, avgo, broker::TradeStatus::Cancelled, 0);
            set_quote(e, "NVDA", "105");  // NAV above the T1 line now
            set_quote(e, "AVGO", "210");
            REQUIRE(engine::set_bot_paused(*e.ctx, bot0.id, false));
            for (int i = 0; i < 3; ++i) tick(e, bot0.id);
            CHECK(placed_for(e, "AVGO") == 1);  // pre-fix: the old partial basket was refilled right after the resume
            CHECK(comps_for(e, "AVGO") == 0);
            set_quote(e, "NVDA", "100");  // the line is hit again: the halted leg is completed
            set_quote(e, "AVGO", "200");
            tick(e, bot0.id);
            CHECK(placed_for(e, "AVGO") == 2);
        }
        SUBCASE("stop buying") {
            (void)engine::halt_bot_buys(*e.ctx, bot0.id, "使用者停止加碼");
            CHECK(leg_of(*e.ledger->get_bot(bot0.id), 0, "AVGO").halt_reason == etf::kHaltBuyPaused);
        }
        SUBCASE("kill switch sweep") {
            (void)engine::engage_kill_switch(*e.ctx, "急停測試");
            CHECK(leg_of(*e.ledger->get_bot(bot0.id), 0, "AVGO").halt_reason == etf::kHaltKill);
            report(e, avgo, broker::TradeStatus::Cancelled, 0);
            engine::unlock_kill_switch(*e.ctx);
            set_quote(e, "NVDA", "105");
            set_quote(e, "AVGO", "210");
            for (int i = 0; i < 2; ++i) tick(e, bot0.id);
            CHECK(placed_for(e, "AVGO") == 1);  // no surprise buy after the unlock
        }
    }

    TEST_CASE("P1-11: TW corporate actions cover ETF bots and their constituents") {
        Env e(core::BrokerType::ShioajiTwSim, tpe("2026-12-07", 10), false);
        const std::string id = make_etf(e, "2330", "1000", "2317", "200");
        const auto bot0 = make_bot(e, id, "5", "500000");
        REQUIRE(e.ledger->get_bot(bot0.id)->reference_high == px("100"));
        // 13:40: the constituents' official closes are recorded (pre-fix: ETF constituents were skipped)
        e.clock.set_utc_ms(tpe("2026-12-07", 13, 40));
        engine::record_tw_closes(*e.ctx, e.ctx->session());
        CHECK(engine::recorded_tw_close(*e.ctx, "2330", "2026-12-07") == std::optional<Px>(px("1000")));
        CHECK(engine::recorded_tw_close(*e.ctx, "2317", "2026-12-07") == std::optional<Px>(px("200")));
        e.clock.set_utc_ms(tpe("2026-12-08", 9));
        {
            const std::lock_guard<std::mutex> lock(e.mock->mu);
            e.mock->refs["2317"] = px("200");
        }
        SUBCASE("announced cash dividend: NAV lines scaled by the exact basket NAV ratio") {
            {
                const std::lock_guard<std::mutex> lock(e.mock->mu);
                e.mock->refs["2330"] = px("990");
            }
            e.ctx->runtime().ex_rights_fetcher = [] { return std::optional<market::ExRightsSchedule>(market::ExRightsSchedule{{"2330", {"2026-12-08", "息"}}}); };
            const auto evs = engine::check_tw_corporate_actions(*e.ctx);
            REQUIRE(has_event(evs, "ex_dividend_adjusted"));
            const auto b = *e.ledger->get_bot(bot0.id);
            CHECK(b.reference_high == px("99.5"));  // (50 x 990 / 1000 + 50 x 200 / 200) / 100 = 0.995
            CHECK(b.tranches[0].trigger_price == px("94.52"));  // 95 x 0.995 = 94.525 -> half-even cents
            CHECK_FALSE(b.is_paused);
            CHECK_FALSE(b.buy_paused);
        }
        SUBCASE("share-count change on one constituent pauses the whole ETF bot") {
            {
                const std::lock_guard<std::mutex> lock(e.mock->mu);
                e.mock->refs["2330"] = px("1000");
                e.mock->refs["2317"] = px("180");
            }
            e.ctx->runtime().ex_rights_fetcher = [] { return std::optional<market::ExRightsSchedule>(market::ExRightsSchedule{{"2317", {"2026-12-08", "權"}}}); };
            const auto evs = engine::check_tw_corporate_actions(*e.ctx);
            REQUIRE(has_event(evs, "corporate_action_paused"));
            const auto b = *e.ledger->get_bot(bot0.id);
            CHECK(b.is_paused);
            CHECK(b.pause_reason == std::optional<std::string>("corporate_action"));
            CHECK(b.corporate_action_note.find("成分股 2317") != std::string::npos);
        }
        SUBCASE("unannounced reference change (schedule unavailable) only pauses buys") {
            {
                const std::lock_guard<std::mutex> lock(e.mock->mu);
                e.mock->refs["2330"] = px("990");
            }
            e.ctx->runtime().ex_rights_fetcher = [] { return std::optional<market::ExRightsSchedule>{}; };
            const auto evs = engine::check_tw_corporate_actions(*e.ctx);
            REQUIRE(has_event(evs, "corporate_action_buy_paused"));
            const auto b = *e.ledger->get_bot(bot0.id);
            CHECK(b.buy_paused);
            CHECK_FALSE(b.is_paused);
            CHECK(b.buy_pause_reason == std::optional<std::string>("corporate_action"));
        }
        CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
    }

    TEST_CASE("P1-10 / P0-3 wiring: the live server fetches TWT48U + TPEx (never with --offline) and hydrates split history") {
        TempDir dir;
        {
            storage::DataStoreOptions so;
            so.data_dir = dir.path();
            so.mode = storage::OpenMode::ReadWrite;
            so.env = no_env;
            storage::DataStore ds(so);
            ds.config().merge_stock_splits("NVDA", {{"2024-06-10", ratio("10")}}, "2026-12-04", "2026-12-04T21:00:00+00:00");
        }
        auto http = std::make_shared<m3test::MockHttp>();
        http->on("TWT48U_ALL", 200, R"([{"Date":"1151208","Code":"2330","Exdividend":"息"}])");
        http->on("tpex_exright_prepost", 200, R"([{"ExRrightsExDividendDate":"1151209","SecuritiesCompanyCode":"6488","ExRrightsExDividend":"權"}])");
        const auto run = [&](bool offline) {
            api::AppServerConfig c;
            c.host = "127.0.0.1";
            c.port = 0;
            c.data_dir = dir.path();
            c.monitor = false;
            c.offline = offline;
            c.sidecars = false;
            c.seed_demo = false;
            c.http_workers = 4;
            c.engine_threads = 2;
            c.market_http = http;
            c.telegram_http = std::make_shared<m3test::MockHttp>();
            c.env = no_env;
            api::AppServer srv(c);
            for (const auto a : {core::BrokerType::Paper, core::BrokerType::ShioajiTwLive}) {
                feeds::MarketDataProvider* md = srv.context().market_data(a);
                REQUIRE(md != nullptr);
                CHECK(md->splits("NVDA").size() == 1);
                CHECK(md->split_sync_date("NVDA") == "2026-12-04");
            }
            srv.start();
            std::optional<market::ExRightsSchedule> got;
            bool wired = false;
            srv.manager().actor(core::BrokerType::PaperTw).post_sync([&](engine::EngineContext& ctx, engine::OrderGateway&) {
                wired = static_cast<bool>(ctx.runtime().ex_rights_fetcher);
                if (wired) got = ctx.runtime().ex_rights_fetcher();
            });
            srv.stop();
            CHECK(wired);  // pre-fix: never wired -> every TW reference gap was an "unknown" action
            return got;
        };
        const auto live = run(false);
        REQUIRE(live.has_value());
        CHECK(live->at("2330") == market::ExRightsRecord{"2026-12-08", "息"});
        CHECK(live->at("6488") == market::ExRightsRecord{"2026-12-09", "權"});
        const int twse = http->count("TWT48U_ALL"), tpex = http->count("tpex_exright_prepost");
        CHECK(twse == 1);
        CHECK(tpex == 1);
        CHECK_FALSE(run(true).has_value());
        CHECK(http->count("TWT48U_ALL") == twse);  // --offline: zero exchange requests
        CHECK(http->count("tpex_exright_prepost") == tpex);
    }

    TEST_CASE("Perf Fix: put_live_quote retains Yahoo reference quote across Shioaji snapshots in US pre-market") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-08", 7), false);
        e.http.on("/chart/NVDA?", 200,
                  chart({{"2026-12-06", "99"}, {"2026-12-07", "100"}}, R"("regularMarketPrice":100.0)", ""));
        e.http.on("/chart/AVGO?", 200,
                  chart({{"2026-12-06", "198"}, {"2026-12-07", "200"}}, R"("regularMarketPrice":200.0)", ""));
        attach_md(e, true);
        (void)e.md->get_raw_quote_no_override("NVDA");
        (void)e.md->get_raw_quote_no_override("AVGO");
        // Overwrite live quote cache with Shioaji US pre-market prints dated 2026-12-08 (> req_d 2026-12-07).
        feeds::Quote nvda_live = live_quote("NVDA", "101", core::Market::US);
        nvda_live.ts_utc_ms = e.clock.now_utc_ms();
        feeds::Quote avgo_live = live_quote("AVGO", "202", core::Market::US);
        avgo_live.ts_utc_ms = e.clock.now_utc_ms();
        e.md->put_live_quote(nvda_live);
        e.md->put_live_quote(avgo_live);
        REQUIRE(e.md->latest_yahoo_quote_no_network("NVDA").has_value());
        CHECK(e.md->latest_yahoo_quote_no_network("NVDA")->price == px("100"));
        REQUIRE(e.md->latest_yahoo_quote_no_network("AVGO").has_value());
        CHECK(e.md->latest_yahoo_quote_no_network("AVGO")->price == px("200"));
        storage::CustomEtf def;
        def.id = "etf-pre-ok";
        def.ticker = "AI-PRE";
        def.broker_mode = core::BrokerType::ShioajiSim;
        def.constituents = {{"NVDA", "", "", ratio("50"), {}, {}, {}, {}, {}},
                            {"AVGO", "", "", ratio("50"), {}, {}, {}, {}, {}}};
        def.base_prices = {{"NVDA", px("100")}, {"AVGO", px("200")}};
        def.base_prices_dates = {{"NVDA", "2026-12-07"}, {"AVGO", "2026-12-07"}};
        def.base_prices_date = "2026-12-07";
        etf::QuoteMap ok_quotes{{"NVDA", nvda_live}, {"AVGO", avgo_live}};
        const auto nav_ok = etf::evaluate_virtual_nav(*e.ctx, def, ok_quotes);
        CHECK_FALSE(nav_ok.held);
        CHECK(nav_ok.unverified.empty());
        CHECK(nav_ok.nav == px("101"));
        // Fail-closed invariant intact: a real 2:1 unsplit pre-market divergence STILL holds NAV!
        feeds::Quote nvda_split = nvda_live;
        nvda_split.price = px("50");
        etf::QuoteMap bad_quotes{{"NVDA", nvda_split}, {"AVGO", avgo_live}};
        const auto nav_bad = etf::evaluate_virtual_nav(*e.ctx, def, bad_quotes);
        CHECK(nav_bad.held);
        CHECK(nav_bad.unverified == std::vector<std::string>{"NVDA"});
    }

    TEST_CASE("Perf Fix: async_split_sync never blocks the calling strand and cancels cleanly on stop") {
        struct SlowHttp final : feeds::IHttpClient {
            std::atomic<int> delay_ms{120};
            std::atomic<int> calls{0};
            std::string body_nvda;
            std::string body_avgo;
            feeds::HttpResult perform(const feeds::HttpRequestSpec& req) override {
                ++calls;
                const int total = delay_ms.load();
                for (int waited = 0; waited < total; waited += 10) {
                    if (req.cancel_flag != nullptr && req.cancel_flag->load(std::memory_order_acquire)) {
                        feeds::HttpResult r;
                        r.outcome = feeds::HttpOutcome::Transport;
                        r.error = "cancelled";
                        return r;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                feeds::HttpResult r;
                r.outcome = feeds::HttpOutcome::Ok;
                r.status = 200;
                r.body = req.url.find("/NVDA?") != std::string::npos ? body_nvda : body_avgo;
                return r;
            }
        };
        SlowHttp http;
        http.body_nvda = chart({{"2026-12-06", "99"}, {"2026-12-07", "100"}}, R"("regularMarketPrice":100.0)", "");
        http.body_avgo = chart({{"2026-12-06", "198"}, {"2026-12-07", "200"}}, R"("regularMarketPrice":200.0)", "");
        core::ManualClock clock(ny("2026-12-08", 7), 1'000'000);
        market::TwseCalendarRegistry cal;
        feeds::MdpOptions opt{core::Market::US, 60'000, true, false, true};
        feeds::MarketDataProvider md(opt, http, clock, cal);
        const auto t0 = std::chrono::steady_clock::now();
        md.sync_splits({"NVDA", "AVGO"}, "2026-12-07", false, true);
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(elapsed_ms < 80);  // returns immediately instead of blocking 240ms+ on the strand
        bool hydrated = false;
        for (int i = 0; i < 60; ++i) {
            if (md.latest_yahoo_quote_no_network("NVDA").has_value() && md.latest_yahoo_quote_no_network("AVGO").has_value()) {
                hydrated = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        CHECK(hydrated);
        CHECK(md.split_sync_date("NVDA") == "2026-12-07");
        CHECK(md.split_sync_date("AVGO") == "2026-12-07");
        // Cancel an in-flight slow background fetch promptly on stop_background_tasks().
        http.delay_ms.store(3000);
        md.sync_splits({"MSFT"}, "2026-12-07", false, true);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        const auto stop_t0 = std::chrono::steady_clock::now();
        md.stop_background_tasks();
        const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - stop_t0).count();
        CHECK(stop_ms < 500);
    }
}
