#include <doctest/doctest.h>

#include "m5fix_exits_support.hpp"
#include "m4c_api_support.hpp"
#include "native_broker_fixture.hpp"
#include "api/auth.hpp"
#include "market/feeds/twse_mis.hpp"
#include "api/manual_bot_order.hpp"
#include "broker/sidecar_environment.hpp"
#include "core/text.hpp"
#include "engine/cash_gate.hpp"
#include "engine/classic_grid.hpp"
#include "engine/previews.hpp"
#include "engine/resting_sync.hpp"
#include "engine/settlement_fallback.hpp"
#include "engine/trailing_exit.hpp"
#include "notify/format.hpp"
#include "notify/telegram_notifier.hpp"

namespace wave24 {
using namespace gt;
using namespace m5fix_exits;
using core::Action;
using core::BrokerType;
using core::Shares;
using engine::Json;
using F = broker::FeedJson;

void fill(Env& e, const std::string& id, Action action, const std::string& date, const std::string& ts,
          const char* fee = "39") {
    auto o = draft(e.ctx->profile().tw() ? "0050" : "NVDA", action, 1000, "100");
    o.id = id;
    o.broker_order_id = "broker-" + id;
    o.broker_type = e.settings.broker_type;
    o.status = core::OrderStatus::Filled;
    o.submitted_et_date = o.effective_et_date = date;
    o.created_at = ts;
    o.updated_at = o.created_at;
    o.filled_quantity = o.quantity;
    o.notional_usd = money("100000");
    o.fee_usd = money(fee);
    e.ledger->save_order(o);
    storage::OrderFill f;
    f.id = "fill-" + id;
    f.order_id = o.id;
    f.broker_order_id = o.broker_order_id;
    f.symbol = o.symbol;
    f.action = action == Action::Buy ? "BUY" : "SELL";
    f.delta_qty = f.cum_filled_qty = o.quantity;
    f.fill_price = px("100");
    f.fee_usd = o.fee_usd;
    f.notional_usd = o.notional_usd;
    f.created_at = ts;
    e.ledger->record_order_fill(f);
}

broker::BrokerAccountBalance tw_balance() {
    broker::BrokerAccountBalance b;
    b.currency = "TWD";
    b.settlement_verified = true;
    b.buy_settlements_prefunded = false;
    b.total_cash = b.available_cash = money("200000");
    return b;
}

void resting_buy(Env& e) {
    e.mock->live_balance_check = true;
    e.settings.auto_sync_broker_cash = true;
    e.set_cash(money("19900"));
    auto o = draft("NVDA", Action::Buy, 10, "100");
    o.id = "rest";
    o.broker_order_id = "br";
    o.broker_type = BrokerType::ShioajiLive;
    o.status = core::OrderStatus::Submitted;
    o.notional_usd = money("1000");
    o.submitted_et_date = o.effective_et_date = "2026-12-14";
    o.created_at = e.ctx->now_iso();
    o.updated_at = o.created_at;
    e.ledger->save_order(o);
    e.mock->set_status("br", broker::TradeStatus::Submitted, 10, 0, std::nullopt, "NVDA", Action::Buy);
    e.mock->statuses["br"].order_datetime_ms = e.clock.now_utc_ms();
    e.mock->all_trades = {e.mock->statuses["br"]};
    e.mock->positions = std::vector<broker::BrokerPosition>{};
    broker::BrokerAccountBalance b;
    b.currency = "USD";
    b.settlement_verified = false;
    b.buy_settlements_prefunded = true;
    b.total_cash = money("20000");
    b.available_cash = money("19000");
    e.mock->balance = b;
}

TEST_SUITE("wave24_broker_safety") {
TEST_CASE("P1-01 partial postings cannot turn unsettled purchases into cash, including fee rebates") {
    Env e(BrokerType::ShioajiTwLive, tpe("2026-12-14", 11), false);
    e.settings.tw_fee_discount = ratio("0.28");
    e.set_cash(money("99961"));
    fill(e, "buy", Action::Buy, "2026-12-11", "2026-12-11T01:10:00Z");
    auto b = tw_balance();
    b.pending_payable = money("50000");
    b.settlement_rows = {{"2026-12-15", money("-50000"), 1, "TWD"}};
    const auto p = engine::tw_combined_payable(*e.ctx, b, b.pending_payable);
    CHECK(p.net_for_reconcile == money("-100039"));
    CHECK(p.net_for_reconcile_statutory == money("-100142"));
    e.mock->balance = b;
    e.mock->live_balance_check = true;
    (void)engine::apply_verified_balance_sync(*e.ctx, b, std::nullopt, true, true);
    CHECK(e.ctx->pools().broker_cash_usd == money("99961"));
    e.ledger->set_kv("tw_fee_rebate_absorbed", R"({"2026-12-11":103})", e.ctx->now_iso());
    (void)engine::apply_verified_balance_sync(*e.ctx, b, std::nullopt, true, true);
    CHECK(e.ctx->pools().broker_cash_usd == money("99858"));
    // The second settlement is already fully posted at the statutory fee.
    // Its unused rebate must never replenish the first date's consumed gap.
    fill(e, "buy2", Action::Buy, "2026-12-14", "2026-12-14T01:10:00Z");
    b.settlement_rows.push_back({"2026-12-16", money("-100142"), 2, "TWD"});
    b.pending_payable = money("150142");
    CHECK(engine::tw_manual_sync_net(*e.ctx, b, b.pending_payable, {}, false) == money("-200284"));
}

TEST_CASE("P1-01 zero T+0, T+1 and T+2 rows never hide active local settlement") {
    Env e(BrokerType::ShioajiTwLive, tpe("2026-12-14", 8, 35), false);
    auto b = tw_balance();
    b.settlement_rows = {{"2026-12-14", {}, 0, "TWD"}, {"", {}, 1, "TWD"}, {"", {}, 2, "TWD"}};
    for (const std::string date : {"2026-12-10", "2026-12-11", "2026-12-14"}) {
        fill(e, date, Action::Sell, date, date + "T00:30:00Z", "189");
    }
    fill(e, "buy", Action::Buy, "2026-12-11", "2026-12-11T01:00:00Z");
    const auto p = engine::tw_combined_payable(*e.ctx, b, {});
    CHECK(p.unposted_sell_only == money("299433"));
    CHECK(p.net_for_reconcile == money("199394"));
}

TEST_CASE("P1-12 validated fallback permits auto, manual and downward sync for resting zero-fill US BUY") {
    Env e(BrokerType::ShioajiLive, ny("2026-12-14", 11, 0), false);
    resting_buy(e);
    SUBCASE("automatic") {
        const auto r = engine::build_cash_report(*e.ctx, e.settings, 1, 0);
        INFO(r.json.dump());
        REQUIRE(r.json.at("auto_synced").get<bool>());
    }
    SUBCASE("manual") { CHECK(engine::sync_broker_balance_to_pools(*e.ctx).at("ok").get<bool>()); }
    SUBCASE("deficit") {
        e.set_cash(money("25000"));
        (void)engine::acknowledge_cash_deficit(*e.ctx, "外部轉出", false, "deficit-24");
    }
    CHECK(e.ctx->pools().broker_cash_usd == money("20000"));
}

TEST_CASE("P1-12 and D11-P2-2 fallback retains the evidence, hold and cooldown fences") {
    Env e(BrokerType::ShioajiLive, ny("2026-12-14", 11, 0), false);
    resting_buy(e);
    auto& b = *e.mock->balance;
    CHECK_FALSE(engine::resting_sync_policy(*e.ctx, b, false).allow_safe_buy);
    REQUIRE(engine::resting_sync_policy(*e.ctx, b, true).allow_safe_buy);
    SUBCASE("malformed") {
        b.settlement_payload_malformed = true;
        CHECK_FALSE(engine::resting_sync_policy(*e.ctx, b, true).allow_safe_buy);
    }
    SUBCASE("unexplained hold") { b.available_cash = money("9000"); }
    SUBCASE("unabsorbed post-snapshot reservation") {
        // The same hold was already present before submission, so the new
        // order has not yet reduced available cash or increased the earmark.
        e.ctx->balance().last_observed_avail = b.available_cash;
        e.ctx->balance().last_observed_earmark = money("1000");
        e.ctx->balance().post_snap.emplace_back(
            "rest", engine::PostSnapBuy{money("1000"), money("1001"), Shares::of(10), e.ctx->mono_ms(),
                                        b.available_cash, false});
    }
    SUBCASE("partial BUY cannot use a fallback to unlock") {
        auto partial = *e.ledger->get_order_by_id("rest");
        partial.status = core::OrderStatus::PartiallyFilled;
        partial.filled_quantity = Shares::of(1);
        e.ledger->save_order(partial);
        CHECK_FALSE(engine::resting_sync_policy(*e.ctx, b, true).allow_safe_buy);
        return;
    }
    SUBCASE("recent execution") {
        fill(e, "fresh", Action::Buy, "2026-12-14", e.ctx->now_iso());
        e.clock.advance_ms(89'000);
        CHECK_FALSE(engine::resting_sync_policy(*e.ctx, b, true).allow_safe_buy);
    }
    SUBCASE("failed trade query") {
        e.mock->list_trades_throws = true;
        const auto v = engine::evaluate_settlement_fallback(*e.ctx, b, {true, true, std::nullopt, 0});
        CHECK_FALSE(v.allowed);
        CHECK_FALSE(v.reason.empty());
        CHECK(v.reason.find("mock list_all_trades") == std::string::npos);
        return;
    }
    CHECK_THROWS_AS(engine::sync_broker_balance_to_pools(*e.ctx), engine::EngineError);
    CHECK(e.ctx->pools().broker_cash_usd == money("19900"));
}

TEST_CASE("P1-04 a cash dividend restores only the corporate-action pause, once") {
    for (bool manual : {false, true}) {
        CAPTURE(manual);
        Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 8, 30), false);
        auto b = holding_bot(e, "2330", 1000, "80", "100");
        if (manual) {
            b.buy_paused = true;
            b.buy_pause_reason = "manual";
            e.ledger->save_bot(b, e.ctx->now_iso());
        }
        record_close(e, "2330", "2026-12-07", "100");
        e.mock->refs["2330"] = px("95");
        set_schedule(e, std::nullopt);
        (void)engine::check_tw_corporate_actions(*e.ctx);
        const auto paused = e.ledger->get_bot(b.id);
        REQUIRE(paused->buy_paused);
        CHECK(paused->buy_pause_reason == (manual ? "manual" : "corporate_action"));
        REQUIRE(engine::is_bot_corp_action_exit_frozen(*e.ctx, *paused));
        e.clock.advance_ms(660'000);
        set_schedule(e, market::ExRightsSchedule{{"2330", {"2026-12-08", "息"}}});
        const auto ev = engine::check_tw_corporate_actions(*e.ctx);
        const auto after = e.ledger->get_bot(b.id);
        CHECK(after->trailing_high_price == px("95"));
        CHECK(after->buy_paused == manual);
        CHECK(after->corporate_action_note.empty());
        CHECK(after->buy_pause_reason == (manual ? std::optional<std::string>("manual") : std::nullopt));
        CHECK_FALSE(engine::is_bot_corp_action_exit_frozen(*e.ctx, *after));
        CHECK(has_event(ev, "corporate_action_buy_resumed") == !manual);
        CHECK(engine::check_tw_corporate_actions(*e.ctx).empty());
    }
}

TEST_CASE("P1-04/05 ETF incomplete NAV and unknown constituents retry together and unfreeze once") {
    Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 8, 35), false);
    auto b = make_etf_bot(e, make_tw_etf(e, "2330", "1000", "2317", "200"));
    b.total_shares = Shares::of(1);
    e.ledger->save_bot(b, e.ctx->now_iso());
    record_close(e, "2330", "2026-12-07", "1000");
    e.mock->refs["2330"] = px("990");
    const market::ExRightsSchedule schedule{{"2330", {"2026-12-08", "息"}}};
    SUBCASE("a second constituent has no reference or close") { set_schedule(e, schedule); }
    SUBCASE("the exchange feed is unavailable") {
        record_close(e, "2317", "2026-12-07", "200");
        e.mock->refs["2317"] = px("200");
        set_schedule(e, std::nullopt);
    }
    REQUIRE(has_event(engine::check_tw_corporate_actions(*e.ctx), "corporate_action_buy_paused"));
    CHECK_FALSE(checked_today(e, "2330", "2026-12-08"));
    CHECK(engine::is_bot_corp_action_exit_frozen(*e.ctx, b));
    CHECK(e.ledger->get_bot(b.id)->buy_pause_reason == "corporate_action");
    (void)engine::check_tw_corporate_actions(*e.ctx);
    CHECK_FALSE(checked_today(e, "2330", "2026-12-08"));
    CHECK(notified_count(e, "corporate_action_buy_paused") == 1);
    e.clock.advance_ms(660'000);
    if (!e.mock->refs.contains("2317")) record_close(e, "2317", "2026-12-07", "200");
    e.mock->refs["2317"] = px("200");
    set_schedule(e, schedule);
    const auto ev = engine::check_tw_corporate_actions(*e.ctx);
    CHECK(has_event(ev, "corporate_action_buy_resumed"));
    CHECK(checked_today(e, "2330", "2026-12-08"));
    const auto recovered = e.ledger->get_bot(b.id);
    CHECK_FALSE(recovered->buy_paused);
    CHECK_FALSE(recovered->buy_pause_reason.has_value());
    CHECK(recovered->corporate_action_note.empty());
    CHECK_FALSE(engine::is_bot_corp_action_exit_frozen(*e.ctx, *recovered));
    CHECK(recovered->reference_high == px("99.5"));
    CHECK(engine::check_tw_corporate_actions(*e.ctx).empty());
}

TEST_CASE("P1-05 partial schedules must not mark the known or unknown ETF leg done before a joint retry") {
    Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 8, 35), false);
    auto b = make_etf_bot(e, make_tw_etf(e, "2330", "1000", "2317", "200"));
    b.total_shares = Shares::of(1);
    e.ledger->save_bot(b, e.ctx->now_iso());
    record_close(e, "2330", "2026-12-07", "1000");
    record_close(e, "2317", "2026-12-07", "200");
    e.mock->refs["2330"] = px("990");
    e.mock->refs["2317"] = px("196");
    int fetches = 0;
    market::ExRightsSchedule schedule{{"2330", {"2026-12-08", "息"}}};
    set_schedule(e, schedule, &fetches);
    REQUIRE(has_event(engine::check_tw_corporate_actions(*e.ctx), "corporate_action_buy_paused"));
    REQUIRE(engine::is_bot_corp_action_exit_frozen(*e.ctx, b));
    schedule["2317"] = {"2026-12-08", "息"};
    set_schedule(e, schedule, &fetches);
    (void)engine::check_tw_corporate_actions(*e.ctx);
    CHECK(fetches == 1);
    for (auto sym : {"2330", "2317"}) CHECK_FALSE(checked_today(e, sym, "2026-12-08"));
    e.clock.advance_ms(600'000);
    CHECK(has_event(engine::check_tw_corporate_actions(*e.ctx), "corporate_action_buy_resumed"));
    CHECK(fetches == 2);
    CHECK_FALSE(engine::is_bot_corp_action_exit_frozen(*e.ctx, b));
    CHECK(e.ledger->get_bot(b.id)->reference_high == px("98.5"));
    for (auto sym : {"2330", "2317"}) CHECK(checked_today(e, sym, "2026-12-08"));
}

TEST_CASE("D03-P2-1 classic profit is unavailable until the fill price is final") {
    Env e(BrokerType::Paper, ny("2026-12-14", 11, 0), true);
    e.set_cash(money("50000"));
    e.md->set_override("NVDA", px("120"));
    engine::ClassicGridParams req;
    req.symbol = "NVDA";
    req.lower_price = px("100");
    req.upper_price = px("140");
    req.grid_count = 4;
    req.budget_usd = money("10000");
    req.idempotency_key = "create-wave24";
    const auto created = engine::create_classic_grid_bot(*e.ctx, *e.gw, req);
    auto b = *e.ledger->get_bot(created.at("bot").at("id").get<std::string>());
    b.classic_grid->realized_grid_profit_usd = money("100");
    e.ledger->save_bot(b, e.ctx->now_iso());
    auto o = draft("NVDA", Action::Sell, 1, "100");
    o.id = "unpriced";
    o.broker_order_id = "provisional";
    o.leg_type = storage::LegType::ManualBot;
    o.bot_id = b.id;
    o.filled_quantity = o.quantity;
    o.tentative_fill_price = true;
    o.status = core::OrderStatus::Filled;
    o.created_at = e.ctx->now_iso();
    o.updated_at = o.created_at;
    e.ledger->save_order(o);
    CHECK_THROWS_WITH_AS(engine::extract_classic_grid_profit(*e.ctx, b.id, money("10"), "extract"),
                         doctest::Contains("最終成交"), engine::EngineError);
    CHECK(e.ledger->get_bot(b.id)->classic_grid->extracted_profit_usd.is_zero());
    o.tentative_fill_price = false;
    e.ledger->save_order(o);
    (void)engine::extract_classic_grid_profit(*e.ctx, b.id, money("10"), "extract");
    CHECK(e.ledger->get_bot(b.id)->classic_grid->extracted_profit_usd == money("10"));
}

TEST_CASE("P1-08/11 only controlled TW auction orders can use a stale print's contract reference") {
    Env e(BrokerType::ShioajiTwLive, tpe("2026-12-14", 8, 35), false);
    const auto sess = e.ctx->session();
    REQUIRE(sess.is_preopen_auction);
    set_quote(e, "2330", "98", false);
    auto& q = e.mock->full_quotes.at("2330");
    REQUIRE(engine::quote_usable_for_valuation(*e.ctx, q));
    q.is_simtrade = true;
    CHECK_FALSE(engine::quote_usable_for_valuation(*e.ctx, q));
    q.is_simtrade = false;
    q.is_stale = true;
    CHECK_FALSE(engine::quote_usable_for_valuation(*e.ctx, q));
    CHECK(engine::quote_usable_for_offhours(*e.ctx, q));
    e.mock->refs["2330"] = px("100");
    for (auto a : {Action::Buy, Action::Sell}) {
        CHECK(api::manual_bot_reference(*e.ctx, "2330", a, sess) == px("100"));
        q.is_halted = true;
        CHECK_THROWS_AS(api::manual_bot_reference(*e.ctx, "2330", a, sess), engine::EngineError);
        q.is_halted = false;
    }
    q.is_stale = false;
    q.is_halted = true;
    CHECK_FALSE(engine::quote_usable_for_valuation(*e.ctx, q));
}

TEST_CASE("D11-P2-1 both edges of TW BUY band preview match a queued order") {
    Env e(BrokerType::ShioajiTwLive, tpe("2026-12-14", 10), false);
    set_quote(e, "2330", "100");
    e.mock->limits = {px("90"), px("110")};
    e.set_cash(money("900000"));
    engine::ManualOrderRequest req;
    req.symbol = "2330";
    req.action = Action::Buy;
    req.quantity = Shares::of(1000);
    req.order_type = storage::OrderKind::Lmt;
    req.tif = storage::TifType::Rod;
    for (auto limit : {"89", "90", "110", "112"}) {
        CAPTURE(limit);
        req.limit_price = px(limit);
        const bool queued = *req.limit_price < px("90") || *req.limit_price > px("110");
        const auto j = engine::preview_spot_order(*e.ctx, req);
        CHECK((j.value("wait_code", "") == "band_wait") == queued);
        CHECK(j.contains("scheduled_open_tw") == queued);
    }
}

TEST_CASE("D12-P2-1 no-band ETF carry-over requires a verified reference below the stop") {
    Env e(BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
    const auto order = start_tw_exit(e, "00646");
    next_morning(e, "00646", 8, 35, 2000);
    (void)engine::sync_broker_orders(*e.ctx);
    e.mock->limits = {core::Px{}, core::Px{}};
    const auto id = order.bot_id.value();
    for (auto ref : {"0", "123"}) {
        e.mock->refs["00646"] = px(ref);
        (void)preopen_pass(e, id);
        CHECK(e.mock->placed.size() == 1);
    }
    e.mock->refs["00646"] = px("108");
    (void)preopen_pass(e, id);
    REQUIRE(e.mock->placed.size() == 2);
    CHECK(e.mock->placed.back().limit_or_zero() == engine::exit_common_price(*e.ctx, "00646", px("108")));
    CHECK(e.mock->placed.back().limit_or_zero() < px("108"));
    CHECK(e.mock->placed.back().limit_or_zero() >= px("107"));
    (void)preopen_pass(e, id);
    CHECK(e.mock->placed.size() == 2);
}

TEST_CASE("R22-P1-01 timestamped executions keep missing sequences and compare arbitrary digit lengths") {
    F rows = F::array();
    for (auto seq : {"10", "10000000000000000000", "2", "", "9999999999999999999"}) {
        rows.push_back({{"seq", seq}, {"quantity", 1}, {"price", std::to_string(100 + rows.size())},
                        {"ts", ny("2026-12-14", 11, 0)}});
    }
    auto parse = [&] {
        broker::BrokerTradeStatus st;
        st.order_qty = Shares::of(10);
        broker::parse_trade_deals_and_status(F::object(), F{{"deal_quantity", 5}, {"deals", rows}},
                                             std::nullopt, 1, true, "PartFilled", st);
        return st;
    };
    const auto st = parse();
    REQUIRE(st.deals.size() == 5);
    CHECK(st.deals[0].seq.empty());
    CHECK(st.deals[1].seq == "2");
    CHECK(st.deals[2].seq == "10");
    CHECK(st.deals[3].seq == "9999999999999999999");
    CHECK(st.deals[4].seq == "10000000000000000000");
    rows.at(3)["ts"] = nullptr;
    CHECK(parse().deals.empty());
}


struct QuoteTransport final : broker::IShioajiTransport {
    broker::SidecarRpc::EventHandler event;
    F snapshot;
    bool suspended = false;
    bool fail_positions = false;
    bool fail_sync = false;
    int syncs = 0;
    int sends = 0;
    int opens = 0;

    tl::expected<F, std::string> start() override { return F::object(); }
    void stop() override {}
    broker::RpcResult call(const std::string& method, F, int) override {
        if (method == "session.open") return native_broker_fixture::opened(++opens);
        if (method == "contract.get") {
            return F{{"contract", {{"code", "2330"}, {"reference", "600"}, {"exchange", "TSE"},
                                   {"limit_down", "540"}, {"limit_up", "660"}, {"update_date", "2026-12-15"},
                                   {"trading_suspended", suspended}}}};
        }
        if (method == "quote.snapshots")
            return F{{"snapshots", snapshot.is_null() ? F::array() : F::array({snapshot})}};
        if (method == "order.place") ++sends;
        if (method == "order.sync") ++syncs;
        if ((method == "order.sync" && fail_sync) || (method == "account.positions" && fail_positions)) {
            broker::RpcError err;
            err.message = "internal sdk error shioaji_api_key=test-only";
            return tl::unexpected(err);
        }
        return F{{"trades", F::array()}, {"positions", F::array()}};
    }
    void add_event_handler(const std::string&, broker::SidecarRpc::EventHandler h) override { event = std::move(h); }
    void add_restart_handler(const std::string&, std::function<void(int)>) override {}
    void remove_handlers(const std::string&) override { event = {}; }
    bool ready() const override { return true; }
    int generation() const override { return 1; }
    broker::SidecarTier tier() const noexcept override { return broker::SidecarTier::Sim; }
    broker::ShioajiTransportKind kind() const noexcept override { return broker::ShioajiTransportKind::Python; }
    std::string last_error() const override { return {}; }
    void tick(bool tw, const char* price, std::int64_t ts, bool suspend = false, const char* session = "Regular") {
        event("evt.tick", F{{"region", tw ? "TW" : "US"}, {"code", tw ? "2330" : "AAPL"}, {"simtrade", false},
                           {"tick", {{"open", tw ? "600" : "100"}, {"close", price}, {"volume", 100},
                                     {"session", session}, {"suspend", suspend}, {"datetime", core::format_iso_utc(ts)}}}});
    }
};

TEST_CASE("P1-08 a spike or nonregular event cannot displace a healthy RTH cache entry") {
    native_broker_fixture::Fixture f;
    auto deps = f.deps();
    auto tr = std::make_shared<QuoteTransport>();
    deps.sidecar = tr;
    broker::ShioajiUSBroker us(deps, f.simulated);
    REQUIRE(us.connect().connected);
    tr->snapshot = {{"code", "AAPL"}, {"ts", f.clock.now_utc_ms()}, {"open", "100"}, {"close", "100"},
                    {"reference", "100"}, {"session", "Regular"}, {"tradable_status", 1}, {"volume", 10}};
    const auto first = us.get_quote("AAPL");
    REQUIRE(first.rth_session_ready);
    REQUIRE_FALSE(first.is_stale);
    f.clock.advance_ms(16'000);
    tr->snapshot["ts"] = f.clock.now_utc_ms();
    tr->snapshot["close"] = "180";
    const auto spike = us.get_quote("AAPL");
    CHECK(spike.is_stale);
    CHECK_FALSE(spike.rth_session_ready);
    CHECK(f.md.cached_raw_quote_no_override("AAPL").price == px("100"));
    tr->tick(false, "98", f.clock.now_utc_ms(), false, "Pre");
    const auto cached = us.get_cached_quote_with_age("AAPL").first;
    REQUIRE(cached.has_value());
    CHECK(cached->rth_session_ready);
    CHECK(cached->price == px("100"));
    CHECK(cached->ts_utc_ms == first.ts_utc_ms);
}

TEST_CASE("D05-P2-1 and P1-08 TW contract or stream halts block fallback, cache and submission") {
    for (bool via_contract : {false, true}) {
        CAPTURE(via_contract);
        native_broker_fixture::Fixture f;
        f.clock.set_utc_ms(tpe("2026-12-15", 10));
        auto deps = f.deps();
        auto tr = std::make_shared<QuoteTransport>();
        deps.sidecar = tr;
        tr->suspended = via_contract;
        broker::ShioajiTWBroker tw(deps, f.simulated);
        REQUIRE(tw.connect().connected);
        REQUIRE(tw.get_reference_price("2330") == px("600"));
        if (via_contract) CHECK(tw.get_quote("2330").is_halted);
        tr->tick(true, "600", f.clock.now_utc_ms());
        tr->tick(true, "580", f.clock.now_utc_ms() - 901'000);
        auto cached = tw.get_cached_quote_with_age("2330").first;
        REQUIRE(cached.has_value());
        CHECK(cached->price == px("600"));
        CHECK(cached->rth_session_ready == !via_contract);
        f.clock.advance_ms(1000);
        tr->tick(true, "600", f.clock.now_utc_ms(), !via_contract);
        REQUIRE(tw.get_quote("2330").is_halted);
        CHECK(tw.get_cached_quote_with_age("2330").first.value().is_halted);
        const auto res = tw.place_order(native_broker_fixture::request(true));
        CHECK(res.message.find("暫停交易") != std::string::npos);
        CHECK(tr->sends == 0);
    }
}

TEST_CASE("D05-P2-2/3 only consecutive position errors count and a reconnect runs one sync") {
    for (bool tw : {false, true}) {
        CAPTURE(tw);
        native_broker_fixture::Fixture f;
        auto deps = f.deps();
        auto tr = std::make_shared<QuoteTransport>();
        deps.sidecar = tr;
        std::unique_ptr<broker::ShioajiBrokerBase> b;
        if (tw) b = std::make_unique<broker::ShioajiTWBroker>(deps, f.simulated);
        else b = std::make_unique<broker::ShioajiUSBroker>(deps, f.simulated);
        REQUIRE(b->connect().connected);
        for (int i = 0; i < 4; ++i) {
            tr->fail_positions = true;
            CHECK_FALSE(b->list_positions().has_value());
            tr->fail_positions = false;
            REQUIRE(b->list_positions().has_value());
            CHECK(b->is_healthy());
        }
        tr->fail_sync = true;
        const int before = tr->syncs;
        tr->event("evt.session", {{"kind", "session_down"}, {"session_id", "fixture"}});
        b->request_relogin();
        (void)b->ensure_connected();
        CHECK(tr->syncs == before + 1);
        CHECK_FALSE(b->is_healthy());
        CHECK(b->get_status().message.find("test-only") == std::string::npos);
        CHECK(b->get_status().message.find("異常 1 次") != std::string::npos);
    }
}

TEST_CASE("D07-P2-1/2 credential fields are scrubbed and only runtime environment names are inherited") {
    const auto safe = core::text::sanitize_sensitive_text(
        R"(shioaji_api_key=alpha key_id=42 {"shioaji_secret_key":"bravo\"charlie"} gridtrader_master_key=delta)");
    for (auto s : {"alpha", "bravo", "charlie", "delta"}) CHECK(safe.find(s) == std::string::npos);
    CHECK(safe.find("key_id=42") != std::string::npos);
    const auto msg = core::text::user_facing_broker_error("unexpected SDK traceback shioaji_api_key=echo");
    CHECK_FALSE(msg.empty());
    CHECK(msg.find("traceback") == std::string::npos);
    CHECK(msg.find("echo") == std::string::npos);
    using broker::detail::allowed_sidecar_variable;
    for (std::string_view name : {"GRIDTRADER_MASTER_KEY", "SHIOAJI_API_KEY", "TELEGRAM_BOT_TOKEN",
                                   "X_CUSTOM_SECRET", "PYTHONPATH", "PATH_SUFFIX"}) {
        CHECK_FALSE(allowed_sidecar_variable(name));
    }
    CHECK_FALSE(allowed_sidecar_variable(std::wstring_view(L"GridTrader_Master_Key")));
    CHECK(allowed_sidecar_variable(std::wstring_view(L"SystemRoot")));
    CHECK(allowed_sidecar_variable(std::string_view("PATH")));
}

TEST_CASE("D07-P2-3/5 proxy trust needs an explicit loopback opt-in, kill-all priority is authenticated") {
    m4capi::TempDir tmp("auth24");
    storage::DataStoreOptions opt;
    opt.data_dir = tmp.path();
    opt.mode = storage::OpenMode::ReadWrite;
    bool trust = false;
    opt.env = [&](std::string_view name) -> std::optional<std::string> {
        if (trust && name == "GRIDTRADER_TRUST_REVERSE_PROXY") return "1";
        return std::nullopt;
    };
    storage::DataStore store(opt);
    store.config().set_kv("settings", R"({"access_pin":"246810"})", "2026-12-14T10:00:00Z");
    core::ManualClock clock(ny("2026-12-14", 11, 0), 10'000);
    api::AuthService auth(store, clock, opt.env);
    api::HttpRequest req;
    req.peer_ip = "127.0.0.1";
    req.method = "POST";
    req.path = "/api/accounts/kill-all";
    req.headers = {{"x-real-ip", "192.0.2.1"}};
    CHECK(auth.client_ip(req) == req.peer_ip);
    trust = true;
    CHECK(auth.client_ip(req) == "192.0.2.1");
    req.peer_ip = "192.0.2.2";
    CHECK(auth.client_ip(req) == req.peer_ip);
    const auto settings = auth.settings();
    REQUIRE(api::AuthService::has_pin_enabled(settings));
    CHECK_FALSE(auth.allow_kill_priority_dispatch(req));
    req.headers.push_back({"x-session-token", "invalid-session"});
    CHECK_FALSE(auth.allow_kill_priority_dispatch(req));
    const auto token = auth.issue_session(settings);
    REQUIRE(token.has_value());
    req.headers.back().value = *token;
    CHECK(auth.allow_kill_priority_dispatch(req));
    req.body.assign(4097, ' ');
    CHECK_FALSE(auth.allow_kill_priority_dispatch(req));
    CHECK(auth.guard(req).reject.value().status == 413);
}

TEST_CASE("D07-P2-4 credential copy checks the account header before accessing credentials") {
    m4capi::Rig rig;
    const Json body{{"source_account_id", "shioaji_sim"}, {"target_account_id", "shioaji_tw_sim"}};
    const std::string path = "/api/accounts/copy-shioaji-credentials";
    CHECK(rig.post(path, body, "").status == 428);
    CHECK(rig.post(path, body, "paper").status == 400);
    CHECK(rig.post(path, body, "shioaji_sim").status == 400);
}

TEST_CASE("R22-P3-01 split counts and their old aliases reject coerced integers on either side") {
    m4capi::Rig rig;
    for (auto side : {"BUY", "SELL"}) {
        for (auto key : {"expected_immediate_shares", "expected_deferred_shares",
                         "expected_immediate_quantity", "expected_t1_deferred_quantity"}) {
            for (const Json& bad : Json::parse(R"([false,"1",1.0,1.2,-1,18446744073709551615])")) {
                const auto reply = rig.post("/api/spot/preview",
                    Json{{"symbol", "AAPL"}, {"action", side}, {"quantity", 1}, {"limit_price", 100}, {key, bad}});
                REQUIRE(reply.status == 422);
                CHECK(reply.json.at("detail").at(0).at("loc").back() == key);
            }
        }
    }
}

TEST_CASE("D10-P2-1/P3-1 duplicate execution and broker health alerts use the critical lane") {
    for (auto kind : {"rolled_comp_duplicate_order_alert", "broker_recovered_alert", "ca_expiry_warning",
                      "bot_eval_error", "bot_eval_recovered", "corrupt_row_quarantined", "compensation_expired",
                      "unknown_order_bound"}) {
        CAPTURE(kind);
        CHECK(notify::is_critical_event_kind(kind));
    }
    const auto text = notify::format_event_telegram_html(Json{{"event", "rolled_comp_duplicate_order_alert"},
                                                              {"symbol", "2330"}, {"reason", "成交 <重複>"}});
    REQUIRE(text.has_value());
    CHECK(text->find("2330") != std::string::npos);
    CHECK(text->find("&lt;重複&gt;") != std::string::npos);
}

TEST_CASE("D10-P2-2 a manual bot delivery notifies once and skips stored or replayed responses") {
    Json result{{"event", "order_submitted"}};
    CHECK(api::manual_bot_notification_due(result));
    CHECK_FALSE(api::manual_bot_notification_due(result, true));
    result["_notified"] = true;
    CHECK_FALSE(api::manual_bot_notification_due(result));
    result["_notified"] = false;
    result["idempotent_replay"] = true;
    CHECK_FALSE(api::manual_bot_notification_due(result));
    CHECK_FALSE(api::manual_bot_notification_due(Json{{"event", "broker_unhealthy_alert"}}));
}

TEST_CASE("D08-P2-1 repeated malformed feeds trigger symbol cooldown and a shared breaker") {
    native_broker_fixture::Fixture f;
    f.http.on("/chart/", 200, "{");
    (void)f.md.get_raw_quote_no_override("AAPL");
    const int calls = f.http.count("/chart/");
    REQUIRE(calls > 0);
    f.clock.advance_ms(16'000);
    (void)f.md.get_raw_quote_no_override("AAPL");
    CHECK(f.http.count("/chart/") == calls);
    for (auto sym : {"NVDA", "MSFT", "GOOG"}) (void)f.md.get_raw_quote_no_override(sym);
    const int blocked = f.http.count("/chart/");
    (void)f.md.get_raw_quote_no_override("META");
    CHECK(f.http.count("/chart/") == blocked);
    f.clock.advance_ms(31'000);
    (void)f.md.get_raw_quote_no_override("META");
    CHECK(f.http.count("/chart/") > blocked);
}

TEST_CASE("D08-P2-2 invalid and future provider timestamps never become real-time prints") {
    const auto now = tpe("2026-12-14", 10);
    const auto bar = daily_bar("2026-12-14", "100");
    for (const auto& ts : F::array({nullptr, -1, now / 1000 + 1, INT64_MAX, UINT64_MAX})) {
        F meta = F::object();
        if (!ts.is_null()) meta["regularMarketTime"] = ts;
        const auto q = feeds::YahooClient::build_quote("2330", {bar}, meta, core::Market::TW, now, {});
        CHECK(q.is_stale);
        CHECK_FALSE(q.rth_session_ready);
        CHECK(q.ts_utc_ms == 0);
    }
    F row{{"c", "2330"}, {"z", "100"}, {"o", "99"}};
    for (auto ts : {std::int64_t{0}, now + 1, now}) {
        if (ts > 0) row["tlong"] = ts;
        const auto items = feeds::parse_twse_mis_payload(F{{"msgArray", F::array({row})}}, now);
        REQUIRE(items.size() == 1);
        CHECK(items.front().quote.is_stale == (ts != now));
        CHECK(items.front().quote.rth_session_ready == (ts == now));
    }
}

TEST_CASE("D08-P2-3 bid/ask rejects missing clocks and invalid levels but accepts one-sided depth") {
    market::QuoteBoard board;
    market::BidAskUpdate book;
    book.simtrade = false;
    auto apply = [&] { return board.apply_bidask(core::Symbol("2330"), core::OrderLot::Common, book, 200); };
    book.bids[0] = {px("100"), 1};
    CHECK_FALSE(apply());
    book.ts_utc_ms = 201;
    CHECK_FALSE(apply());
    book.ts_utc_ms = 100;
    book.bids[0].volume = -1;
    CHECK_FALSE(apply());
    book.bids[0] = {core::Px{}, 1};
    CHECK_FALSE(apply());
    book.bids[0] = {px("100"), 1};
    CHECK(apply());
}
}  // TEST_SUITE
}  // namespace wave24
