// M5-Fix group CASH regressions (P1-A P2-1 P2-2: event-mode cash-block back-off, forced balance refresh throttle,
// proximity sync throttle).
#include "engine/cash_sync.hpp"
#include "m5fix_cash_support.hpp"

// >>> M5-Fix P1-A
namespace m5fix_p1a {
using namespace m5fix_cash;
TEST_CASE("M5-Fix P1-A: 1,000 event-mode 2330 ticks while the broker is short of the local pool -> <= 1 balance call per 10 s, no order_blocked storm") {
    constexpr BrokerType kTw = BrokerType::ShioajiTwLive;
    CashRig rig(tpe("2026-12-08", 10), {BrokerType::PaperTw, kTw});
    MockBroker* mock = rig.mocks[kTw];
    mock->live_balance_check = true;  // strict live balance check (set before the manager shares the broker)
    mock->balance = cash_balance("TWD", money("300000"), money("300000"));  // the settlement account holds NT$300k
    rig.mgr->start();
    REQUIRE(push_tick(rig.board, "2330", "1000", rig.now()));
    rig.set_cash(kTw, "1000000");  // ... the local pool says NT$1.0M: a material deficit hard-locks buys (cash_mismatch)
    const auto bot = rig.make_bot(kTw, "2330", "400000", "1000");  // T1 (~NT$100k) rests as a ROD at 950
    REQUIRE(bot.tranches[0].planned_shares.is_positive());
    rig.start_monitor(60'000);
    REQUIRE(rig.wait_first_poll(kTw));  // reconcile flags the deficit; the bots stage tries T1 once -> blocked
    const std::size_t blocked0 = rig.count("order_blocked");
    REQUIRE(blocked0 >= 1);
    CHECK(rig.last_block_code() == "cash_mismatch");
    const std::int64_t calls0 = rig.balance_calls(kTw);
    REQUIRE(calls0 >= 1);
    const std::uint64_t eval0 = rig.evaluated(kTw);
    // 1,000 ticks inside the 10 s window, each evaluated on its own (pre-fix: every one forced account.balance +
    // settlements and broadcast order_blocked - a Shioaji rate-limit ban and a saturated strand)
    CHECK(rig.ticks(kTw, "2330", 1'000) == 1'000);
    CHECK(rig.evaluated(kTw) - eval0 == 1'000);
    CHECK(rig.balance_calls(kTw) - calls0 <= 1);
    CHECK(rig.count("order_blocked") == blocked0);
    CHECK(rig.place_calls(kTw) == 0);
    // the 10 s back-off expires: exactly one more attempt with one more (forced) balance call, then quiet again
    rig.clock.advance_ms(10'001);
    const std::int64_t calls1 = rig.balance_calls(kTw);
    CHECK(rig.ticks(kTw, "2330", 1) == 1);
    CHECK(rig.balance_calls(kTw) == calls1 + 1);
    CHECK(rig.count("order_blocked") == blocked0 + 1);
    CHECK(rig.last_block_code() == "cash_mismatch");
    CHECK(rig.ticks(kTw, "2330", 200) == 200);
    CHECK(rig.balance_calls(kTw) == calls1 + 1);
    CHECK(rig.count("order_blocked") == blocked0 + 1);
    // a pools patch clears the back-off at once (no clock advance): the very next tick re-evaluates the leg, which the
    // gate decides on the balance cached < 10 s ago (the internal forced refresh stays throttled) - still blocked
    rig.on(kTw, [](engine::EngineContext& ctx, engine::OrderGateway&) {
        engine::PoolPatch p;
        p.emergency_cash_usd = Money{};
        (void)engine::patch_pools(ctx, p);
    });
    const std::int64_t calls2 = rig.balance_calls(kTw);  // the patch's own recovery check re-read the invalidated cache
    CHECK(rig.ticks(kTw, "2330", 1) == 1);
    CHECK(rig.count("order_blocked") == blocked0 + 2);
    CHECK(rig.ticks(kTw, "2330", 200) == 200);
    CHECK(rig.count("order_blocked") == blocked0 + 2);
    CHECK(rig.balance_calls(kTw) - calls2 <= 1);
    CHECK(rig.place_calls(kTw) == 0);  // never a real order while the broker is short
    const auto st = rig.events().stats(kTw);
    CHECK(st.evaluation_errors == 0);
}
}  // namespace m5fix_p1a
// <<< M5-Fix P1-A

namespace {

using namespace m5fix_cash;
using core::Action;
using engine::SubmitKind;

// The cash half of a reconciliation that found the broker materially SHORT of the local ledger (cash_mismatch).
void deficit_report(Env& e, const char* local_expected, const char* diff) {
    auto& r = e.ctx->last_cash_report();
    r.supported = true;
    r.status = "mismatch";
    r.local_expected = money(local_expected);
    r.diff = money(diff);
    r.adjusted_diff = money(diff);
}

void add_manual(Env& e, const char* sym, std::int64_t shares, const char* avg) {
    storage::ManualPosition p;
    p.symbol = sym;
    p.shares = Shares::of(shares);
    p.avg_cost = px(avg);
    p.total_cost_basis = core::notional(px(avg), Shares::of(shares));
    e.ledger->save_manual_position(p, e.ctx->now_iso());
}

}  // namespace

TEST_SUITE("m5fix.cash") {
    TEST_CASE("P1-A throttle: an engine-internal forced refresh reaches the broker <= once per 10 s; user / cache miss still fetch") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-07", 11), false);
        live_usd_balance(e, money("1000"));
        engine::EngineContext& ctx = *e.ctx;
        const auto src = [&](bool user) { return engine::live_balance_cached(ctx, true, false, !user, !user).second; };
        CHECK(src(false) == "live");  // the first internal forced refresh fetches
        CHECK(e.mock->balance_calls == 1);
        for (int i = 0; i < 100; ++i) CHECK(src(false) == "cached");  // pre-fix: 100 more broker round trips
        CHECK(e.mock->balance_calls == 1);
        CHECK(src(true) == "live");  // a user-initiated refresh is never throttled
        CHECK(e.mock->balance_calls == 2);
        e.clock.advance_ms(9'999);
        CHECK(src(false) == "cached");  // 9.999 s after the last forced fetch (the user's): still throttled
        CHECK(e.mock->balance_calls == 2);
        engine::invalidate_live_balance_cache(ctx);
        CHECK(src(false) == "live");  // a cache miss is not "forced": it fetches (and does not restart the window)
        CHECK(e.mock->balance_calls == 3);
        CHECK(src(false) == "cached");
        e.clock.advance_ms(2);  // 10.001 s after the last FORCED fetch
        CHECK(src(false) == "live");
        CHECK(e.mock->balance_calls == 4);
        // a failed internal refresh is throttled too (and the 10 s fail cache answers in between)
        e.mock->balance.reset();
        e.clock.advance_ms(10'000);
        CHECK(src(false) == "unavailable");
        CHECK(e.mock->balance_calls == 5);
        CHECK(src(false) == "unavailable");
        CHECK(e.mock->balance_calls == 5);
    }

    TEST_CASE("P1-A gate: a deficit forces <= 1 internal refresh per 10 s; user-initiated BUYs keep the forced refresh + answer") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-07", 11), false);
        e.mock->quotes["SMH"] = px("100");
        e.set_cash(money("10000"));
        live_usd_balance(e, money("3000"));  // the broker holds $3,000 of the local $10,000
        deficit_report(e, "10000", "-7000");
        for (int i = 0; i < 20; ++i) {  // engine-internal BUYs (compensation origin: never backed off, always gated)
            const auto out = submit(e, draft("SMH", Action::Buy, 1, "100"), engine::OrderOrigin::Compensation);
            CHECK(out.block_code == engine::BlockCode::CashMismatch);
        }
        CHECK(e.mock->balance_calls == 1);  // pre-fix: 20 (plus a self-recovery refresh each)
        for (int i = 0; i < 3; ++i) {  // user-initiated BUYs: a forced refresh each, an immediate answer each
            CHECK(submit(e, draft("SMH", Action::Buy, 1, "100")).block_code == engine::BlockCode::CashMismatch);
        }
        CHECK(e.mock->balance_calls == 4);
        // the deposit lands at the broker: the next user tap sees it at once; internal BUYs within 10 s of that refresh
        // decide on that very fresh balance
        live_usd_balance(e, money("10000"));
        CHECK(submit(e, draft("SMH", Action::Buy, 1, "100")).kind == SubmitKind::Submitted);
        CHECK(submit(e, draft("SMH", Action::Buy, 1, "100"), engine::OrderOrigin::Compensation).kind == SubmitKind::Submitted);
        CHECK(e.mock->balance_calls == 5);
        CHECK(e.mock->place_calls == 2);
    }

    TEST_CASE("P1-A: the manual one-tap buy (locks a waiting tranche) is never backed off and keeps its unthrottled forced refresh") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-07", 11), false);
        e.set_cash(money("20000"));
        set_quote(e, "SMH", "100");
        const auto bot = engine::create_bot(*e.ctx, *e.gw, bot_request("SMH", "3000", "120")).bot;
        live_usd_balance(e, money("3000"));
        deficit_report(e, "20000", "-17000");
        engine::BuyExec x;  // what routes_bots.cpp manual_order_on_strand builds for 手動一鍵加碼
        x.tranche_index = bot.tranches[0].index;
        x.quantity = Shares::of(1);
        x.limit = px("100");
        x.note = "手動一鍵加碼";
        const auto calls0 = e.mock->balance_calls;
        for (int i = 0; i < 3; ++i) CHECK(engine::execute_buy_all_legs(*e.ctx, *e.gw, bot.id, x).block_code == engine::BlockCode::CashMismatch);
        CHECK(e.mock->balance_calls == calls0 + 3);  // every tap: its own forced broker refresh, an immediate answer
        CHECK_FALSE(engine::cash_block_backoff_active(*e.ctx, bot.id, x.tranche_index.value_or(0)));
        x.cash_backoff = true;  // the same tranche from an engine trigger: throttled (the tap's balance is fresh) + backed off
        CHECK(engine::execute_buy_all_legs(*e.ctx, *e.gw, bot.id, x).block_code == engine::BlockCode::CashMismatch);
        CHECK(e.mock->balance_calls == calls0 + 3);
        CHECK(engine::cash_block_backoff_active(*e.ctx, bot.id, x.tranche_index.value_or(0)));
        CHECK(e.mock->place_calls == 0);
    }

    TEST_CASE("P1-A back-off: expires after 10 s; cleared by invalidate_live_balance_cache and by a synchronous SELL fill") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        e.md->set_override("SMH", px("100"));
        e.set_cash(money("1000"));
        engine::EngineContext& ctx = *e.ctx;
        engine::note_cash_block_backoff(ctx, "bot-x", 1);
        CHECK(engine::cash_block_backoff_active(ctx, "bot-x", 1));
        CHECK_FALSE(engine::cash_block_backoff_active(ctx, "bot-x", 2));  // per (bot, tranche)
        CHECK_FALSE(engine::cash_block_backoff_active(ctx, "bot-y", 1));
        e.clock.advance_ms(9'999);
        CHECK(engine::cash_block_backoff_active(ctx, "bot-x", 1));
        e.clock.advance_ms(1);
        CHECK_FALSE(engine::cash_block_backoff_active(ctx, "bot-x", 1));
        CHECK(ctx.balance().cash_backoff_until.empty());  // an expired entry is dropped
        engine::note_cash_block_backoff(ctx, "bot-x", 1);
        engine::invalidate_live_balance_cache(ctx);  // pool patch / withdraw / broker fill or cancel / cash sync
        CHECK_FALSE(engine::cash_block_backoff_active(ctx, "bot-x", 1));
        // a paper marketable SELL fills synchronously (OrderGateway::finish never invalidates the cache for a SELL): the
        // pool write of the fill itself clears the back-off
        add_manual(e, "SMH", 10, "90");
        engine::note_cash_block_backoff(ctx, "bot-x", 1);
        const auto s = submit(e, draft("SMH", Action::Sell, 5, "99"));
        REQUIRE(s.kind == SubmitKind::Filled);
        CHECK_FALSE(engine::cash_block_backoff_active(ctx, "bot-x", 1));
    }

    TEST_CASE("P1-A paper US: a cash-blocked software stage backs the tranche off (no touch-trigger gateway retry); a cash top-up clears it") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        e.md->set_override("SMH", px("100"));
        e.set_cash(money("100"));
        const auto bot = engine::create_bot(*e.ctx, *e.gw, bot_request("SMH", "3000", "120")).bot;
        REQUIRE(bot.tranches[0].trigger_price == px("95"));
        e.md->set_override("SMH", px("95.5"));  // inside the 0.8 % stage band: the paper stage is cash-gated directly
        CHECK_FALSE(has_event(engine::evaluate_bot(*e.ctx, *e.gw, bot.id), "order_staged"));
        CHECK(e.notified_type("buy_blocked_insufficient_cash"));
        CHECK(engine::cash_block_backoff_active(*e.ctx, bot.id, 1));
        e.md->set_override("SMH", px("94.9"));  // through the trigger within 10 s: no gateway attempt, no order_blocked
        for (int i = 0; i < 20; ++i) (void)engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK_FALSE(e.saw("order_blocked"));
        CHECK(e.ledger->list_orders(10).empty());
        e.set_cash(money("10000"));  // a pool write clears the back-off at once
        CHECK(has_event(engine::evaluate_bot(*e.ctx, *e.gw, bot.id), "order_filled"));
        CHECK(e.ledger->get_bot(bot.id)->tranches[0].status == core::TrancheStatus::Filled);
    }

    TEST_CASE("P1-A TW: a cash-blocked odd remainder (whole lot accepted) backs the tranche off too") {
        Env e(core::BrokerType::PaperTw, tpe("2026-12-08", 10), true);
        e.md->set_override("2330", px("1000"));
        e.set_cash(money("5000000"));
        const auto bot = engine::create_bot(*e.ctx, *e.gw, bot_request("2330", "4000000", "1000")).bot;
        const Shares planned = bot.tranches[0].planned_shares;
        REQUIRE(planned > Shares::of(1000));  // T1 = one whole lot + an odd remainder at 950
        REQUIRE(planned < Shares::of(2000));
        e.set_cash(money("960000"));  // enough for the 1,000-share lot (~NT$950k), not for the remainder
        (void)engine::place_tw_resting_buys(*e.ctx, *e.gw, bot.id, e.ctx->session());
        auto orders = e.ledger->list_orders(10);
        REQUIRE(orders.size() == 1);
        CHECK(orders[0].quantity == Shares::of(1000));
        CHECK(orders[0].status == core::OrderStatus::Submitted);
        CHECK(e.saw("order_blocked"));
        CHECK(engine::cash_block_backoff_active(*e.ctx, bot.id, 1));
        e.events.clear();
        for (int i = 0; i < 20; ++i) (void)engine::place_tw_resting_buys(*e.ctx, *e.gw, bot.id, e.ctx->session());
        CHECK_FALSE(e.saw("order_blocked"));  // pre-fix: the odd remainder was re-submitted (and blocked) every pass
        CHECK(e.ledger->list_orders(10).size() == 1);
        e.clock.advance_ms(10'001);
        (void)engine::place_tw_resting_buys(*e.ctx, *e.gw, bot.id, e.ctx->session());
        CHECK(e.saw("order_blocked"));  // expired: exactly one more attempt
    }

    TEST_CASE("P2-1: a BUY the fresh broker balance already absorbed is never subtracted twice (no false cash_mismatch)") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-07", 11), false);
        e.mock->quotes["SMH"] = px("100");
        e.set_cash(money("10000"));
        live_usd_balance(e, money("10000"));  // the broker reports its available cash only (no total)
        const auto a = submit(e, draft("SMH", Action::Buy, 50, "100"));
        REQUIRE(a.kind == SubmitKind::Submitted);
        REQUIRE(e.ctx->balance().post_snap.size() == 1);  // A is tracked until a broker balance reflects it
        const Money net_a = e.ctx->balance().post_snap.front().second.est_net;
        REQUIRE(net_a > money("5000"));
        live_usd_balance(e, money("10000") - net_a);  // ... and the broker's available cash has now absorbed A
        // B's gateway precomputes reservations (A unconfirmed) BEFORE its gate fetches that balance and prunes A
        const auto b = submit(e, draft("SMH", Action::Buy, 10, "100"));
        CHECK(b.kind == SubmitKind::Submitted);  // pre-fix: cash_mismatch (A subtracted twice: "short" by ~$5,000)
        CHECK_FALSE(b.block_code.has_value());
        REQUIRE(e.ctx->balance().post_snap.size() == 1);
        CHECK(e.ctx->balance().post_snap.front().first == b.order.id);  // A was absorbed, B is tracked
        CHECK_FALSE(e.saw("order_blocked"));
        CHECK_FALSE(e.notified_type("buy_blocked_insufficient_cash"));
        CHECK(e.mock->place_calls == 2);
    }

    TEST_CASE("P2-2: prints at / through a live proximity stage force at most one broker order sync per 2 s per account") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-08", 11), false);
        e.set_cash(money("20000"));
        set_quote(e, "SMH", "100");
        const auto bot = engine::create_bot(*e.ctx, *e.gw, bot_request("SMH", "3000", "120")).bot;
        REQUIRE(bot.tranches[0].trigger_price == px("95"));
        set_quote(e, "SMH", "95.5");
        REQUIRE(has_event(engine::evaluate_bot(*e.ctx, *e.gw, bot.id), "order_staged"));  // a live resting BUY at 95
        const auto staged = engine::live_stage_orders(*e.ctx, *e.ledger->get_bot(bot.id), storage::LegType::Tranche, 1);
        REQUIRE(staged.size() == 1);
        e.mock->set_status(staged[0].broker_order_id, broker::TradeStatus::Submitted, staged[0].quantity.count(), 0, std::nullopt, "SMH");
        const auto through = [&] {
            const auto q = live_quote("SMH", "94.9", core::Market::US, true, e.clock.now_utc_ms());  // trusted RTH prints
            return engine::evaluate_us_buys(*e.ctx, *e.gw, bot.id, q, e.ctx->session(), q.price, false);
        };
        const auto sync0 = e.mock->sync_calls;
        for (int i = 0; i < 50; ++i) (void)through();
        CHECK(e.mock->sync_calls == sync0 + 1);  // pre-fix: 50 forced update_status round trips
        CHECK(e.mock->place_calls == 1);
        CHECK(e.mock->cancel_calls == 0);
        CHECK(engine::live_stage_orders(*e.ctx, *e.ledger->get_bot(bot.id), storage::LegType::Tranche, 1).size() == 1);
        e.clock.advance_ms(2'001);
        (void)through();
        CHECK(e.mock->sync_calls == sync0 + 2);
        // the take-profit side shares the account's window: TP1 rests at 110, prints at / above it
        const auto tp = staged_tp1_bot(e, "QQQ", "110", "MOCK-TP1");
        const auto at_target = [&] {
            const auto tq = live_quote("QQQ", "110.2", core::Market::US, true, e.clock.now_utc_ms());
            return engine::evaluate_us_take_profits(*e.ctx, *e.gw, tp.id, tq, e.ctx->session(), tq.price);
        };
        for (int i = 0; i < 50; ++i) CHECK(at_target().empty());  // throttled: returns exactly as an empty sync
        CHECK(e.mock->sync_calls == sync0 + 2);  // still inside the 2 s opened by the buy-side sync
        e.clock.advance_ms(2'001);
        for (int i = 0; i < 50; ++i) (void)at_target();
        CHECK(e.mock->sync_calls == sync0 + 3);
        CHECK(e.mock->cancel_calls == 0);
        CHECK(e.mock->place_calls == 1);
        const auto tp_now = *e.ledger->get_bot(tp.id);
        CHECK(tp_now.tp_tiers[0].status == core::TierStatus::Submitted);  // the stage keeps resting at the exchange
        CHECK(engine::live_stage_orders(*e.ctx, tp_now, storage::LegType::TpTier, 1).size() == 1);
    }

    TEST_CASE("TW monthly-rebate T+2 fee gap silently aligns downward and blocks withdrawals / double absorption") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-07", 13, 5), false);
        e.settings.auto_sync_broker_cash = false;  // Real live default: bounded downward TW monthly-rebate alignment still fires
        e.settings.cash_reconcile_tolerance_usd = money("1");
        e.settings.tw_fee_discount = core::Ratio::from_raw(20'000'000);  // 0.2
        e.set_cash(money("61706.5"));

        // Exact 7 real-money TW fills from 2026-12-07 (discounted NT$38,293.50 vs statutory NT$38,335 -> -41.50 TWD)
        struct F { const char* id; const char* sym; std::int64_t qty; const char* px; const char* gross; const char* fee; };
        const F fills[] = {
            {"ord-1", "3231", 27, "160", "4320", "1"},    {"ord-2", "2317", 33, "219.5", "7243.5", "2"},
            {"ord-3", "2308", 4, "1135", "4540", "1"},    {"ord-4", "2345", 2, "1500", "3000", "1"},
            {"ord-5", "2382", 27, "260", "7020", "2"},    {"ord-6", "0050", 25, "95", "2375", "1"},
            {"ord-7", "0050", 103, "95", "9785", "2"},
        };
        const std::string fill_ts = core::format_iso_utc(tpe("2026-12-07", 9, 1));
        for (const auto& f : fills) {
            storage::OrderFill rec;
            rec.id = std::string("fill-") + f.id;
            rec.order_id = f.id;
            rec.broker_order_id = std::string("brk-") + f.id;
            rec.symbol = f.sym;
            rec.action = "BUY";
            rec.delta_qty = core::Shares::of(f.qty);
            rec.cum_filled_qty = core::Shares::of(f.qty);
            rec.fill_price = px(f.px);
            rec.notional_usd = money(f.gross);
            rec.fee_usd = money(f.fee);
            rec.created_at = fill_ts;
            e.ledger->record_order_fill(rec);
        }

        broker::BrokerAccountBalance bal;
        bal.currency = "TWD";
        bal.available_cash = money("100000");
        bal.total_cash = money("100000");
        bal.pending_settlement = money("-38335");
        bal.pending_payable = money("38335");
        bal.pending_receivable = money("0");
        bal.settlement_verified = true;
        e.mock->balance = bal;

        const auto rep1 = engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0);
        CHECK(rep1.status == "synced");
        CHECK(rep1.json.value("fee_rebate_adjusted", false));
        CHECK(e.ctx->pools().broker_cash_usd == money("61665"));
        const auto kv = e.ledger->get_kv("tw_fee_rebate_absorbed");
        REQUIRE(kv.has_value());
        CHECK(nlohmann::json::parse(*kv).at("2026-12-07").get<double>() == doctest::Approx(41.5));

        // Subsequent NT$40 withdrawal exceeds remaining NT$7.50 budget -> MUST flag mismatch & never absorb
        bal.available_cash = money("99960");
        bal.total_cash = money("99960");
        e.mock->balance = bal;
        const auto rep2 = engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0);
        CHECK(rep2.status == "mismatch");
        CHECK(e.ctx->pools().broker_cash_usd == money("61665"));

        // External NT$500 withdrawal -> MUST flag mismatch & never absorb
        bal.available_cash = money("99500");
        bal.total_cash = money("99500");
        e.mock->balance = bal;
        const auto rep2b = engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0);
        CHECK(rep2b.status == "mismatch");
        CHECK(e.ctx->pools().broker_cash_usd == money("61665"));

        // Upward surplus during unsettled T+2 -> NEVER auto-sync upward
        bal.available_cash = money("100030");
        bal.total_cash = money("100030");
        e.mock->balance = bal;
        const auto rep3 = engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0);
        CHECK(rep3.status == "mismatch");
        CHECK(e.ctx->pools().broker_cash_usd == money("61665"));

        // Corrupt tw_fee_rebate_absorbed KV MUST fail closed (never reset budget to {})
        e.set_cash(money("61706.5"));
        e.ledger->set_kv("tw_fee_rebate_absorbed", "{corrupt-json", fill_ts);
        bal.available_cash = money("100000");
        bal.total_cash = money("100000");
        e.mock->balance = bal;
        const auto rep4 = engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0);
        CHECK(rep4.status == "mismatch");
        CHECK(e.ctx->pools().broker_cash_usd == money("61706.5"));
    }

    TEST_CASE("US live prefunded H-account: T+1 buy settlement does not double-deduct balance while real withdrawals still block") {
        // Exact live regression: started $3,907.74, bought 10 SPCX ($1,277.52) on 2026-12-07.
        // On T+1, SinoPac H-account returns balance=$2,630.22, buying_power=$2,630.22 (already deducted)
        // AND settlements() lists -$1,277.52. Must NOT double-deduct to $1,352.70!
        m4a::Env e(core::BrokerType::ShioajiLive, tpe("2026-12-08", 11, 41), false);
        e.set_cash(money("2630.22"));

        storage::OrderFill spcx;
        spcx.id = "fill-spcx-live";
        spcx.order_id = "ord-spcx-live";
        spcx.broker_order_id = "brk-spcx-live";
        spcx.symbol = "SPCX";
        spcx.action = "BUY";
        spcx.delta_qty = core::Shares::of(10);
        spcx.cum_filled_qty = core::Shares::of(10);
        spcx.fill_price = px("127.65");
        spcx.notional_usd = money("1276.50");
        spcx.fee_usd = money("1.02");
        spcx.created_at = "2026-12-07T14:32:03Z";
        e.ledger->record_order_fill(spcx);

        broker::BrokerAccountBalance bal;
        bal.currency = "USD";
        bal.available_cash = money("2630.22");
        bal.total_cash = money("2630.22");
        bal.pending_settlement = money("-1277.52");
        bal.pending_payable = money("1277.52");
        bal.pending_receivable = money("0");
        bal.settlement_verified = true;
        bal.buy_settlements_prefunded = true;
        e.mock->balance = bal;

        // 1) Matched balance: buying $440.68 SMH is ALLOWED with effective_free == $2,630.22 (or $1,812.25 after comp)!
        const auto rep = engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0);
        CHECK(rep.status == "matched");
        CHECK(rep.diff == money("0"));
        engine::CashGateOptions opt;
        opt.symbol = "SMH";
        const auto gate = engine::evaluate_buy_cash_gate(*e.ctx, money("440.68"), opt);
        CHECK(gate.allowed);
        CHECK(gate.effective_free == money("2630.22"));

        // 2) Real external withdrawal of $1,277.52 (balance drops to $1,352.70) MUST STILL hard-block!
        bal.available_cash = money("1352.70");
        bal.total_cash = money("1352.70");
        e.mock->balance = bal;
        engine::invalidate_live_balance_cache(*e.ctx);
        const auto gate_withdraw = engine::evaluate_buy_cash_gate(*e.ctx, money("440.68"), opt);
        CHECK_FALSE(gate_withdraw.allowed);
        CHECK(gate_withdraw.block_code == engine::BlockCode::CashMismatch);

        // 3) If broker balance had NOT yet deducted the $1,277.52 buy ($3,907.74), deduction still applies (zero fake buying power)
        bal.available_cash = money("2630.22");
        bal.total_cash = money("3907.74");
        e.mock->balance = bal;
        engine::invalidate_live_balance_cache(*e.ctx);
        const auto rep_unded = engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0);
        CHECK(rep_unded.status == "matched");
        const auto gate_unded = engine::evaluate_buy_cash_gate(*e.ctx, money("440.68"), opt);
        CHECK(gate_unded.allowed);
        CHECK(gate_unded.effective_free == money("2630.22"));

        // 3b) Freshly submitted order earmarked immediately in buying_power (unconf_res=$500, confirmed_res=$0)
        //     must NOT trigger a false 30s CashMismatch on T+1!
        bal.available_cash = money("2130.22");
        bal.total_cash = money("2630.22");
        const auto bnd_fresh_sub = engine::compute_live_balance_bounds(
            bal, money("2130.22"), money("2630.22"), money("0"), money("500"), money("500"), money("1277.52"), money("0"));
        CHECK(bnd_fresh_sub.cash_diff == money("0"));
        CHECK(bnd_fresh_sub.effective_broker_total == money("2630.22"));

        // 4) Non-prefunded account (TW S-account T+2): same numbers ($2,630.22 + -$1,277.52 payable) MUST STILL hard-block!
        bal.available_cash = money("2630.22");
        bal.total_cash = money("2630.22");
        bal.buy_settlements_prefunded = false;
        e.mock->balance = bal;
        engine::invalidate_live_balance_cache(*e.ctx);
        const auto gate_post = engine::evaluate_buy_cash_gate(*e.ctx, money("440.68"), opt);
        CHECK_FALSE(gate_post.allowed);
        CHECK(gate_post.block_code == engine::BlockCode::CashMismatch);
    }

    TEST_CASE("compute_safe_withdrawable: TW T+2, US prefunded T+1, active bot reserves, and fail-closed invariants") {
        // 1) TW Live: bank=120,895, payable=38,335, receivable=25,000 (must NOT be withdrawable before settlement!),
        //    open BUY order 0050 (36 @ 85.5 -> ~3,079), plus a running bot with waiting tranches.
        m4a::Env tw(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 12, 5), false);
        tw.set_cash(money("61665"));
        tw.mock->quotes["0050"] = px("85.5");
        tw.mock->quotes["2330"] = px("1000");

        storage::OrderRecord open_ord;
        open_ord.id = "ord-0050-open";
        open_ord.broker_order_id = "brk-0050-open";
        open_ord.broker_type = core::BrokerType::ShioajiTwLive;
        open_ord.symbol = "0050";
        open_ord.action = core::Action::Buy;
        open_ord.order_type = storage::OrderKind::Lmt;
        open_ord.tif = storage::TifType::Rod;
        open_ord.quantity = core::Shares::of(36);
        open_ord.limit_price = px("85.5");
        open_ord.status = core::OrderStatus::Submitted;
        open_ord.created_at = "2026-12-08T01:00:00Z";
        tw.ledger->save_order(open_ord);

        broker::BrokerAccountBalance tw_bal;
        tw_bal.currency = "TWD";
        tw_bal.available_cash = money("120895");
        tw_bal.total_cash = money("120895");
        tw_bal.pending_settlement = money("-13335");
        tw_bal.pending_payable = money("38335");
        tw_bal.pending_receivable = money("25000");
        tw_bal.settlement_verified = true;
        tw_bal.buy_settlements_prefunded = false;
        tw.mock->balance = tw_bal;

        const auto w_tw = engine::compute_safe_withdrawable(*tw.ctx, true);
        CHECK(w_tw["broker_verified"] == true);
        CHECK(w_tw["currency"] == "TWD");
        const double res_all = w_tw["buy_reservations_usd"].get<double>();
        // Wave 0 P0-2: TW live reserves statutory 0.1425% fee (floor(3078 * 0.001425) = 4 -> 3082) for T+2 settlement
        CHECK(res_all == doctest::Approx(3082.0).epsilon(0.05));
        // Receivable (25,000) is NEVER added before bank settlement!
        CHECK(w_tw["safe_withdrawable_usd"].get<double>() == doctest::Approx(120895.0 - 38335.0 - res_all).epsilon(0.05));
        CHECK(w_tw["pending_payable_usd"].get<double>() == doctest::Approx(38335.0));
        CHECK(w_tw["pending_receivable_usd"].get<double>() == doctest::Approx(25000.0));

        // 2) Add a strictly unsettled T+0 TW buy fill (10,000) NOT yet posted to settlements() while in cash deficit:
        tw.set_cash(money("150000"));  // local > bank so adjusted_excess == 0
        tw_bal.pending_payable = money("0");
        tw_bal.pending_receivable = money("0");
        tw_bal.pending_settlement = money("0");
        tw.mock->balance = tw_bal;
        storage::OrderFill t0_buy;
        t0_buy.id = "fill-tw-t0";
        t0_buy.order_id = "ord-tw-t0";
        t0_buy.broker_order_id = "brk-tw-t0";
        t0_buy.symbol = "2330";
        t0_buy.action = "BUY";
        t0_buy.delta_qty = core::Shares::of(10);
        t0_buy.cum_filled_qty = core::Shares::of(10);
        t0_buy.fill_price = px("1000");
        t0_buy.notional_usd = money("10000");
        t0_buy.fee_usd = money("3");
        t0_buy.created_at = "2026-12-08T02:00:00Z";
        tw.ledger->record_order_fill(t0_buy);
        // P2-4: forced refresh within 10 s is throttled (returns cached); advancing >10 s fetches fresh balance
        tw.clock.advance_ms(10'001);
        const auto w_t0 = engine::compute_safe_withdrawable(*tw.ctx, true);
        CHECK(w_t0["broker_verified"] == true);
        // Wave 0 P0-2: unposted T+0 buy reserves statutory 0.1425% (floor(10000 * 0.001425) = 14 -> 10014)
        CHECK(w_t0["pending_payable_usd"].get<double>() == doctest::Approx(10014.0));
        CHECK(w_t0["safe_withdrawable_usd"].get<double>() == doctest::Approx(120895.0 - 10014.0 - res_all).epsilon(0.05));

        // 3) Unverified settlements MUST fail closed to 0!
        tw_bal.settlement_verified = false;
        tw.mock->balance = tw_bal;
        tw.clock.advance_ms(10'001);
        const auto w_unv = engine::compute_safe_withdrawable(*tw.ctx, true);
        CHECK(w_unv["broker_verified"] == false);
        CHECK(w_unv["safe_withdrawable_usd"].get<double>() == 0.0);

        // 4) US Live prefunded H-account: balance=$2,630.22, payable=$1,277.52 (already prefunded), queued comp=$817.97 -> $1,812.25
        m4a::Env us(core::BrokerType::ShioajiLive, tpe("2026-12-08", 12, 5), false);
        us.set_cash(money("2630.22"));
        storage::QueuedCompensationOrder comp;
        comp.id = "comp-qqqm";
        comp.source = storage::CompSource::Spot;
        comp.symbol = "QQQM";
        comp.action = core::Action::Buy;
        comp.order_type = storage::OrderKind::Mkt;
        comp.quantity = core::Shares::of(3);
        comp.budget_cap_usd = money("817.97");
        comp.original_trigger_price = px("270");
        comp.status = core::CompStatus::Queued;
        comp.created_at = "2026-12-08T01:00:00Z";
        us.ledger->save_compensation_order(comp, us.ctx->now_iso());

        broker::BrokerAccountBalance us_bal;
        us_bal.currency = "USD";
        us_bal.available_cash = money("2630.22");
        us_bal.total_cash = money("2630.22");
        us_bal.pending_settlement = money("-1277.52");
        us_bal.pending_payable = money("1277.52");
        us_bal.settlement_verified = true;
        us_bal.buy_settlements_prefunded = true;
        us.mock->balance = us_bal;

        const auto w_us = engine::compute_safe_withdrawable(*us.ctx, true);
        CHECK(w_us["broker_verified"] == true);
        CHECK(w_us["safe_withdrawable_usd"].get<double>() == doctest::Approx(1812.25).epsilon(0.01));
        CHECK(w_us["buy_reservations_usd"].get<double>() == doctest::Approx(817.97).epsilon(0.01));
        CHECK(w_us["safe_after_bots_usd"].get<double>() == doctest::Approx(1812.25).epsilon(0.01));

        // 5) Active bot waiting tranches reduce safe_after_bots_usd (without reducing bank safe_withdrawable_usd)
        storage::BotConfig bot;
        bot.id = "bot-res-1";
        bot.name = "SMH Grid";
        bot.symbol = "SMH";
        bot.budget_usd = money("1000");
        bot.status = core::BotStatus::Monitoring;
        storage::TrancheState tr1;
        tr1.index = 1;
        tr1.allocated_usd = money("500");
        tr1.trigger_price = px("200");
        tr1.planned_shares = core::Shares::of(2);
        tr1.status = core::TrancheStatus::Waiting;
        bot.tranches.push_back(tr1);
        us.ledger->save_bot(bot, us.ctx->now_iso());
        const auto w_bot = engine::compute_safe_withdrawable(*us.ctx, true);
        CHECK(w_bot["safe_withdrawable_usd"].get<double>() == doctest::Approx(1812.25).epsilon(0.01));
        CHECK(w_bot["active_bots_reserve_usd"].get<double>() == doctest::Approx(500.0).epsilon(0.01));
        CHECK(w_bot["safe_after_bots_usd"].get<double>() == doctest::Approx(1312.25).epsilon(0.01));

        // 6) P2-6: US prefunded without total_cash deducts pending_receivable from buying_power
        us_bal.total_cash.reset();
        us_bal.pending_payable = money("0");
        us_bal.pending_receivable = money("600");
        us_bal.pending_settlement = money("600");
        us.mock->balance = us_bal;
        engine::invalidate_live_balance_cache(*us.ctx);
        const auto w_norecv = engine::compute_safe_withdrawable(*us.ctx, true);
        CHECK(w_norecv["safe_withdrawable_usd"].get<double>() == doctest::Approx(2630.22 - 600.0 - 817.97).epsilon(0.01));
    }

    TEST_CASE("P0-1 TW per-date payable union: 09:30 T=0/T=1/T=2 overlap & external App trades never overstate withdrawable or ack") {
        // 2026-12-08 09:30 Taipei: A=20k (T=0), B=15k (T=1), C=10k (T=2 unposted), Bank=85k, local=55k -> true net=40k.
        m4a::Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 30), false);
        e.set_cash(money("55000"));
        storage::OrderFill c_fill;
        c_fill.id = "fill-c-t0";
        c_fill.order_id = "ord-c-t0";
        c_fill.broker_order_id = "brk-c-t0";
        c_fill.symbol = "2330";
        c_fill.action = "BUY";
        c_fill.delta_qty = core::Shares::of(10);
        c_fill.cum_filled_qty = core::Shares::of(10);
        c_fill.fill_price = px("1000");
        c_fill.notional_usd = money("10000");
        c_fill.fee_usd = money("0");
        c_fill.created_at = "2026-12-08T01:10:00Z";  // 09:10 Taipei -> settles 2026-12-10
        e.ledger->record_order_fill(c_fill);

        broker::BrokerAccountBalance bal;
        bal.currency = "TWD";
        bal.available_cash = money("85000");
        bal.total_cash = money("85000");
        bal.pending_payable = money("35000");
        bal.pending_settlement = money("-35000");
        bal.settlement_rows = {
            {"2026-12-08", money("-20000"), std::int64_t{0}, "TWD"},
            {"2026-12-09", money("-15000"), std::int64_t{1}, "TWD"},
        };
        bal.settlement_verified = true;
        bal.buy_settlements_prefunded = false;
        e.mock->balance = bal;

        const auto w = engine::compute_safe_withdrawable(*e.ctx, true);
        CHECK(w["broker_verified"] == true);
        // Wave 0 P0-2: unposted 10,000 T+0 TW live buy reserves statutory 0.1425% fee (+14 -> 10,014; union = 45,014)
        CHECK(w["pending_payable_usd"].get<double>() == doctest::Approx(45014.0));
        CHECK(w["safe_withdrawable_usd"].get<double>() == doctest::Approx(39986.0));

        // V-01: 09:00-09:59 T=0 debit window blocks ack; post-10:00 once T=0 (-20k) settles (bank 65k), ack aligns to 39,986!
        CHECK_THROWS_AS((void)engine::acknowledge_cash_deficit(*e.ctx, "轉出資金", true, "idem-p01-early"), engine::EngineError);
        e.clock.set_utc_ms(tpe("2026-12-08", 10, 5));
        bal.available_cash = money("65000"); bal.total_cash = bal.available_cash;
        bal.pending_payable = money("15000");
        bal.pending_settlement = money("-15000");
        bal.settlement_rows = {{"2026-12-09", money("-15000"), std::int64_t{1}, "TWD"}};
        e.mock->balance = bal;
        const auto ack = engine::acknowledge_cash_deficit(*e.ctx, "轉出資金", true, "idem-p01-001");
        CHECK(ack["new_broker_cash_usd"].get<double>() == doctest::Approx(39986.0));
        CHECK(ack["delta_usd"].get<double>() == doctest::Approx(-15014.0));
        CHECK(e.ctx->pools().broker_cash_usd == money("39986"));
    }

    TEST_CASE("acknowledge_cash_deficit: P1-1 open-buy guard, strictly downward alignment, skimmed-first, idempotency, and guardrails") {
        m4a::Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 12, 10), false);
        auto p = e.ctx->pools();
        p.total_capital_usd = money("100000");
        p.broker_cash_usd = money("80000");
        p.skimmed_cash_pool_usd = money("5000");
        e.ctx->save_pools(p);

        e.mock->quotes["0050"] = px("85.5");
        storage::OrderRecord open_ord;
        open_ord.id = "ord-open-1";
        open_ord.broker_order_id = "brk-open-1";
        open_ord.broker_type = core::BrokerType::ShioajiTwLive;
        open_ord.symbol = "0050";
        open_ord.action = core::Action::Buy;
        open_ord.order_type = storage::OrderKind::Lmt;
        open_ord.tif = storage::TifType::Rod;
        open_ord.quantity = core::Shares::of(36);
        open_ord.limit_price = px("85.5");
        open_ord.status = core::OrderStatus::PendingSubmit;
        open_ord.created_at = "2026-12-08T01:00:00Z";
        e.ledger->save_order(open_ord);

        broker::BrokerAccountBalance bal;
        bal.currency = "TWD";
        bal.available_cash = money("65000");
        bal.total_cash = money("65000");
        bal.pending_settlement = money("-10000");
        bal.pending_payable = money("10000");
        bal.settlement_rows = {{"2026-12-09", money("-10000"), std::int64_t{1}, "TWD"}};
        bal.settlement_verified = true;
        bal.buy_settlements_prefunded = false;
        e.mock->balance = bal;

        engine::CashGateOptions opt;
        opt.symbol = "2330";
        CHECK(engine::evaluate_buy_cash_gate(*e.ctx, money("10000"), opt).block_code == engine::BlockCode::CashMismatch);

        // Guardrail 1: empty / control-char / bidi-override reason rejected
        CHECK_THROWS_AS(engine::acknowledge_cash_deficit(*e.ctx, "   ", true, "idem-bad-1"), engine::EngineError);
        CHECK_THROWS_AS(engine::acknowledge_cash_deficit(*e.ctx, "轉出\n資金", true, "idem-bad-2"), engine::EngineError);
        CHECK_THROWS_AS(engine::acknowledge_cash_deficit(*e.ctx, "轉出\xE2\x80\xAE資金", true, "idem-bad-3"), engine::EngineError);

        // Guardrail 2 (P1-1): live open BUY order MUST block ack to prevent unsynced-fill double deduction!
        CHECK_THROWS_AS(engine::acknowledge_cash_deficit(*e.ctx, "轉出資金", true, "idem-openbuy-1"), engine::EngineError);

        // Cancel the open BUY order and add a queued off-hours BUY comp (~3,079); ack is now allowed!
        open_ord.status = core::OrderStatus::Cancelled;
        e.ledger->save_order(open_ord);
        storage::QueuedCompensationOrder qcomp;
        qcomp.id = "comp-tw-1";
        qcomp.source = storage::CompSource::Spot;
        qcomp.symbol = "0050";
        qcomp.action = core::Action::Buy;
        qcomp.order_type = storage::OrderKind::Lmt;
        qcomp.quantity = core::Shares::of(36);
        qcomp.budget_cap_usd = money("3079");
        qcomp.original_trigger_price = px("85.5");
        qcomp.status = core::CompStatus::Queued;
        qcomp.created_at = "2026-12-08T01:00:00Z";
        e.ledger->save_compensation_order(qcomp, e.ctx->now_iso());

        // Guardrail 3: unverified settlements rejected
        bal.settlement_verified = false;
        e.mock->balance = bal;
        CHECK_THROWS_AS(engine::acknowledge_cash_deficit(*e.ctx, "轉出資金", true, "idem-unv-1"), engine::EngineError);
        bal.settlement_verified = true;
        e.mock->balance = bal;

        // Valid alignment: lowers broker_cash 80,000 -> 50,000 (keeps skimmed 5,000), total_capital 100,000 -> 70,000
        bool replayed_flag = true;
        const auto res = engine::acknowledge_cash_deficit(*e.ctx, "轉出資金", true, "idem-ack-001", false, &replayed_flag);
        CHECK_FALSE(replayed_flag);
        CHECK(res["delta_usd"].get<double>() == doctest::Approx(-30000.0));
        CHECK(e.ctx->pools().broker_cash_usd == money("50000"));
        CHECK(e.ctx->pools().skimmed_cash_pool_usd == money("5000"));
        CHECK(e.ctx->pools().total_capital_usd == money("70000"));
        REQUIRE(e.ledger->list_ledger(10).size() == 1);

        // Idempotent replay sets replayed_flag=true and does not duplicate ledger/mutations
        const auto replay = engine::acknowledge_cash_deficit(*e.ctx, "轉出資金", true, "idem-ack-001", false, &replayed_flag);
        CHECK(replayed_flag);
        CHECK(replay["ledger_entry_id"] == res["ledger_entry_id"]);
        CHECK(e.ledger->list_ledger(10).size() == 1);
        CHECK(engine::evaluate_buy_cash_gate(*e.ctx, money("10000"), opt).allowed);

        // Guardrail 4: positive surplus (broker > local) rejected (NEVER inflates!)
        bal.available_cash = money("95000");
        bal.total_cash = money("95000");
        e.mock->balance = bal;
        CHECK_THROWS_AS(engine::acknowledge_cash_deficit(*e.ctx, "膨脹", false, "idem-inflate-1"), engine::EngineError);

        // P2-3: deduct_skimmed_first=true takes skimmed 5,000 first before broker_cash (eff_total 52,000 -> -3,000)
        bal.available_cash = money("62000");
        bal.total_cash = money("62000");
        e.mock->balance = bal;
        const auto res_skim = engine::acknowledge_cash_deficit(*e.ctx, "提領已抽水獲利", false, "idem-ack-skim", true);
        CHECK(res_skim["new_skimmed_pool_usd"].get<double>() == doctest::Approx(2000.0));
        CHECK(res_skim["new_broker_cash_usd"].get<double>() == doctest::Approx(50000.0));
        CHECK(e.ctx->pools().total_capital_usd == money("70000"));

        // Guardrail 5: withdrawal below queued buy reservation (eff_total = 2,000 < 3,079) warns & keeps InsufficientCash
        bal.available_cash = money("12000");
        bal.total_cash = money("12000");
        e.mock->balance = bal;
        const auto res2 = engine::acknowledge_cash_deficit(*e.ctx, "緊急提款", false, "idem-ack-002");
        CHECK(res2["short_for_open_orders"] == true);
        CHECK(e.ctx->pools().broker_cash_usd == money("0"));
        CHECK(e.ctx->pools().skimmed_cash_pool_usd == money("2000"));
        CHECK(engine::evaluate_buy_cash_gate(*e.ctx, money("1000"), opt).block_code == engine::BlockCode::InsufficientCash);

        // P1-R2-1: negative broker_cash (-100) + skimmed (1000) -> total 900; bank net 850 (-50 deficit)
        // Must NEVER clamp broker_cash up to 0 or inflate total above 850 (in EITHER skimmed-first or default mode)!
        auto pneg = e.ctx->pools();
        pneg.broker_cash_usd = money("-100");
        pneg.skimmed_cash_pool_usd = money("1000");
        pneg.total_capital_usd = money("50000");
        e.ctx->save_pools(pneg);
        bal.available_cash = money("10850");
        bal.total_cash = money("10850");
        e.mock->balance = bal;
        const auto rneg1 = engine::acknowledge_cash_deficit(*e.ctx, "抽水匯出", true, "idem-neg-skim", true);
        CHECK(rneg1["delta_usd"].get<double>() == doctest::Approx(-50.0));
        CHECK(e.ctx->pools().broker_cash_usd == money("-100"));  // never raised!
        CHECK(e.ctx->pools().skimmed_cash_pool_usd == money("950"));
        CHECK(e.ctx->pools().total_capital_usd == money("50000"));  // skimmed covered it -> principal untouched!
        // Default branch with negative broker_cash (-100) + skimmed (950) -> bank net 800 (-50):
        bal.available_cash = money("10800");
        bal.total_cash = money("10800");
        e.mock->balance = bal;
        const auto rneg2 = engine::acknowledge_cash_deficit(*e.ctx, "再轉出", true, "idem-neg-def", false);
        CHECK(rneg2["delta_usd"].get<double>() == doctest::Approx(-50.0));
        CHECK(e.ctx->pools().broker_cash_usd == money("-100"));  // never masked to 0!
        CHECK(e.ctx->pools().skimmed_cash_pool_usd == money("900"));
    }
}
