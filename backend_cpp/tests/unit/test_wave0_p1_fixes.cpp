// Wave 0 Targeted Bank-Grade Audit V-P1-01..V-P1-11 regression suite.
#include "api/auth.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "core/crypto.hpp"
#include "core/log.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/close_out.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_bot_exit.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/intents.hpp"
#include "engine/kill_switch.hpp"
#include "engine/manual_orders.hpp"
#include "engine/order_gateway.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/pools.hpp"
#include "engine/position_protections.hpp"
#include "engine/reservations.hpp"
#include "engine/spot_orders.hpp"
#include "engine/t1_lock.hpp"
#include "notify/format.hpp"
#include "notify/telegram_notifier.hpp"
#include "storage/data_store.hpp"
#include "m3_mock_http.hpp"
#include "m4a_support.hpp"

#include <doctest/doctest.h>

#include <filesystem>

namespace {

using namespace gt;
using core::Money;
using core::Px;
using core::Ratio;
using core::Shares;
using m4a::money;
using m4a::px;
using m4a::ratio;
using m4a::tpe;

broker::BrokerAccountBalance tw_bal(Money bank, Money payable = Money{}, std::vector<broker::BrokerSettlement> rows = {}) {
    broker::BrokerAccountBalance b;
    b.currency = "TWD";
    b.available_cash = bank;
    b.total_cash = bank;
    b.pending_payable = payable;
    b.pending_settlement = -payable;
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

storage::OrderRecord make_buy_ord(const std::string& id, const std::string& sym, std::optional<std::string> bot_id,
                                  storage::LegType lt, std::int64_t qty, Px p, const std::string& ts) {
    storage::OrderRecord o;
    o.id = id;
    o.broker_order_id = "brk-" + id;
    o.broker_type = core::BrokerType::ShioajiTwLive;
    o.bot_id = std::move(bot_id);
    o.leg_type = lt;
    o.symbol = sym;
    o.action = core::Action::Buy;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = storage::TifType::Rod;
    o.quantity = Shares::of(qty);
    o.filled_quantity = Shares::of(qty);
    o.limit_price = p;
    o.fill_price = p;
    o.status = core::OrderStatus::Filled;
    o.submitted_et_date = "2026-12-08";
    o.effective_et_date = "2026-12-08";
    o.created_at = ts;
    o.updated_at = ts;
    return o;
}

}  // namespace

TEST_SUITE("wave0.p1_fixes") {
    TEST_CASE("V-P1-01: TW T+0 lock persists across bot/ETF share transfers and missing tw_yd_map symbol caps at 0") {
        m4a::Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 0), false);
        e.set_cash(money("5000000"));
        e.mock->quotes["2330"] = px("1000");
        e.mock->quotes["2454"] = px("1200");
        e.mock->quotes["2308"] = px("400");

        // 1) Normal bot buys 1,000 shares today, then transfers to manual -> manual MUST stay T+0 locked!
        storage::BotConfig bot;
        bot.id = "bot-t0-2330";
        bot.name = "2330 Bot";
        bot.symbol = "2330";
        bot.budget_usd = money("2000000");
        bot.total_shares = Shares::of(1000);
        bot.avg_cost = px("1000");
        bot.total_cost_basis = money("1000285");
        e.ledger->save_bot(bot, e.ctx->now_iso());
        const auto ord1 = make_buy_ord("ord-t0-bot", "2330", bot.id, storage::LegType::Tranche, 1000, px("1000"),
                                       "2026-12-08T01:15:00Z");
        e.ledger->save_order(ord1);
        e.ledger->record_order_fill(
            make_fill("f-t0-bot", ord1.id, "2330", "BUY", "2026-12-08T01:15:00Z", 1000, px("1000"), money("1000000"), money("285")));

        (void)engine::transfer_bot_shares_to_manual(*e.ctx, bot.id);
        const auto lock1 = engine::manual_sell_lock(*e.ctx, "2330");
        CHECK(lock1.held == Shares::of(1000));
        CHECK(lock1.t0_locked == Shares::of(1000));
        CHECK(lock1.sellable == Shares{});

        // 2) Custom ETF holds 500 shares bought today -> delete_custom_etf(transfer=true) -> manual MUST stay T+0 locked!
        storage::CustomEtf etf;
        etf.id = "cetf-t0";
        etf.ticker = "MYTWAI";
        etf.name = "My TW AI";
        storage::EtfConstituent c;
        c.symbol = "2454";
        c.target_weight_pct = ratio("100");
        c.shares = Shares::of(500);
        c.avg_cost = px("1200");
        c.total_cost_basis = money("600171");
        etf.constituents.push_back(c);
        e.ledger->save_custom_etf(etf, e.ctx->now_iso());
        const auto ord2 = make_buy_ord("ord-t0-cetf", "2454", etf.id, storage::LegType::CustomEtf, 500, px("1200"),
                                       "2026-12-08T01:20:00Z");
        e.ledger->save_order(ord2);
        e.ledger->record_order_fill(
            make_fill("f-t0-cetf", ord2.id, "2454", "BUY", "2026-12-08T01:20:00Z", 500, px("1200"), money("600000"), money("171")));
        REQUIRE(engine::etf::delete_custom_etf(*e.ctx, etf.id, true));
        const auto lock2 = engine::manual_sell_lock(*e.ctx, "2454");
        CHECK(lock2.held == Shares::of(500));
        CHECK(lock2.t0_locked == Shares::of(500));
        CHECK(lock2.sellable == Shares{});

        // 3) Verified tw_yd_map has 2330 (yd=1000) but NOT 2308 -> broker_sell_cap("2308") MUST return 0, not nullopt!
        broker::BrokerPosition p2330;
        p2330.symbol = "2330";
        p2330.quantity = Shares::of(1000);
        p2330.yd_quantity = Shares::of(1000);
        e.mock->positions = std::vector<broker::BrokerPosition>{p2330};
        e.ctx->yd() = {};
        const auto cap_missing = engine::broker_sell_cap(*e.ctx, "2308", true);
        REQUIRE(cap_missing.has_value());
        CHECK(*cap_missing == Shares{});
    }

    TEST_CASE("V-P1-02: US $0.00 balance preserved as total_cash=0 and prefunded !total_cash blocks unsettled sell withdrawal") {
        // 1) parse_us_balance keeps balance == 0 as total_cash = $0.00 (never nullopt)
        const auto bal_json =
            feeds::parse_feed_json(R"({"status":"Fetched","currency":"USD","buying_power":"10000","balance":"0"})");
        const std::optional<feeds::FeedJson> empty_settle = feeds::parse_feed_json("[]");
        const auto parsed = broker::parse_us_balance(bal_json, empty_settle);
        REQUIRE(parsed.has_value());
        REQUIRE(parsed->total_cash.has_value());
        CHECK(*parsed->total_cash == money("0"));
        CHECK(parsed->available_cash == money("10000"));

        // 2) Fully-invested US live account sells $10k today (unposted in settlements), external withdrawal $5k:
        //    local_expected=$15,000, balance=$0, buying_power=$10,000 -> withdrawable=$0, cash_diff=-$5,000
        m4a::Env us(core::BrokerType::ShioajiLive, m4a::ny("2026-12-08", 11, 0), false);
        us.set_cash(money("15000"));
        us.ledger->record_order_fill(
            make_fill("us-s1", "ord-us-s1", "NVDA", "SELL", "2026-12-08T15:30:00Z", 100, px("100"), money("10000"), money("0")));
        us.mock->balance = *parsed;

        const auto w1 = engine::compute_safe_withdrawable(*us.ctx, true);
        CHECK(w1["safe_withdrawable_usd"].get<double>() == doctest::Approx(0.0));
        CHECK(w1["cash_diff_usd"].get<double>() == doctest::Approx(-5000.0));

        // 3) Defense in depth: even when total_cash is literally absent on a prefunded broker,
        //    withdrawable must STILL be $0 and cash_diff must STILL be -$5,000 (never double-adding unposted sell!)
        auto no_tot = *parsed;
        no_tot.total_cash.reset();
        us.mock->balance = no_tot;
        engine::invalidate_live_balance_cache(*us.ctx);
        const auto w2 = engine::compute_safe_withdrawable(*us.ctx, true);
        CHECK(w2["safe_withdrawable_usd"].get<double>() == doctest::Approx(0.0));
        CHECK(w2["cash_diff_usd"].get<double>() == doctest::Approx(-5000.0));
    }

    TEST_CASE("V-P1-03: TW netted settlements do not double-count local sells in cash_diff or acknowledge_cash_deficit") {
        // 1) parse_tw_balance keeps amount == 0 settlement rows so date is marked posted
        const auto tw_raw = feeds::parse_feed_json(R"({"status":"Fetched","acc_balance":"1000000"})");
        const std::optional<feeds::FeedJson> settle_zero =
            feeds::parse_feed_json(R"([{"date":"2026/12/09","amount":"0","T":1}])");
        const auto parsed0 = broker::parse_tw_balance(tw_raw, settle_zero, tpe("2026-12-08", 11, 0));
        REQUIRE(parsed0.has_value());
        REQUIRE(parsed0->settlement_rows.size() == 1);
        CHECK(parsed0->settlement_rows[0].date == "2026-12-09");
        CHECK(parsed0->settlement_rows[0].amount == money("0"));

        // 2) Mon GridTrader sold 200k (local=1,200k), external App bought 300k; Tue Shioaji posts Wed (T=1) -100k:
        //    true deficit MUST be -300k (not -100k), and ack MUST align local to 900k (not 1,100k)!
        m4a::Env tw(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 11, 0), false);
        tw.set_cash(money("1200000"));
        tw.ledger->record_order_fill(
            make_fill("tw-sell-mon", "ord-mon-s", "2330", "SELL", "2026-12-07T02:00:00Z", 200, px("1000"), money("200000"), money("0")));
        tw.mock->balance = tw_bal(money("1000000"), money("100000"), {{"2026-12-09", money("-100000"), std::int64_t{1}, "TWD"}});

        const auto rep = engine::build_cash_report(*tw.ctx, tw.ctx->settings(), 0, 0);
        CHECK(rep.status == "mismatch");
        REQUIRE(rep.adjusted_diff.has_value());
        CHECK(*rep.adjusted_diff == money("-300000"));

        const auto ack = engine::acknowledge_cash_deficit(*tw.ctx, "外部大戶投買進", true, "idem-vp103-1");
        CHECK(ack["new_broker_cash_usd"].get<double>() == doctest::Approx(900000.0));
        CHECK(tw.ctx->pools().broker_cash_usd == money("900000"));

        // 3) Exact-zero netting case (external App bought 200k, Wed row amount == 0): must detect -200k deficit!
        m4a::Env tw0(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 11, 0), false);
        tw0.set_cash(money("1200000"));
        tw0.ledger->record_order_fill(
            make_fill("tw-sell-mon0", "ord-mon-s0", "2330", "SELL", "2026-12-07T02:00:00Z", 200, px("1000"), money("200000"), money("0")));
        tw0.mock->balance = tw_bal(money("1000000"), money("0"), {{"2026-12-09", money("0"), std::int64_t{1}, "TWD"}});
        const auto rep0 = engine::build_cash_report(*tw0.ctx, tw0.ctx->settings(), 0, 0);
        CHECK(rep0.status == "mismatch");
        REQUIRE(rep0.adjusted_diff.has_value());
        CHECK(*rep0.adjusted_diff == money("-200000"));
    }

    TEST_CASE("V-P1-04 / V-P1-05 / V-P1-06: ETF bot halt cancels non-gap comps, rejects halt cleanly, cash_deferred avoids deadlock") {
        // Setup US sim ETF bot with a fired tranche basket
        m4a::Env e(core::BrokerType::ShioajiSim, m4a::ny("2026-12-08", 11, 0), false);
        e.set_cash(money("50000"));
        e.mock->quotes["NVDA"] = px("100");
        e.mock->quotes["AVGO"] = px("200");

        storage::CustomEtf etf;
        etf.id = "etf-vp1";
        etf.ticker = "AIVP1";
        etf.name = "AI VP1";
        storage::EtfConstituent c1;
        c1.symbol = "NVDA";
        c1.target_weight_pct = ratio("100");
        etf.constituents.push_back(c1);
        e.ledger->save_custom_etf(etf, e.ctx->now_iso());

        storage::BotConfig bot;
        bot.id = "bot-vp1";
        bot.name = "AI VP1 Bot";
        bot.symbol = "AIVP1";
        bot.custom_etf_id = etf.id;
        bot.status = core::BotStatus::Monitoring;
        bot.budget_usd = money("10000");
        bot.slippage_limit_pct = ratio("1");
        bot.cycle_count = 1;
        storage::TrancheState tr;
        tr.index = 1;
        tr.allocated_usd = money("5000");
        tr.etf_basket_id = "bask-vp1";
        tr.etf_fired_date = "2026-12-08";
        tr.etf_fired_nav = px("100");
        storage::EtfBasketLeg leg;
        leg.symbol = "NVDA";
        leg.planned_shares = Shares::of(10);
        leg.est_price = px("100");
        tr.etf_legs.push_back(leg);
        bot.tranches.push_back(tr);
        e.ledger->save_bot(bot, e.ctx->now_iso());

        auto make_comp = [&](const std::string& id, bool gap, std::int64_t qty) {
            storage::QueuedCompensationOrder c;
            c.id = id;
            c.source = storage::CompSource::Bot;
            c.bot_id = bot.id;
            c.bot_name = bot.name;
            c.custom_etf_id = etf.id;
            c.etf_basket_id = "bask-vp1";
            c.leg_type = storage::LegType::Tranche;
            c.leg_index = 1;
            c.cycle_count = 1;
            c.symbol = "NVDA";
            c.action = core::Action::Buy;
            c.quantity = Shares::of(qty);
            c.original_trigger_price = px("100");
            c.max_chase_pct = ratio("5");
            c.status = core::CompStatus::Queued;
            c.is_gap_fill = gap;
            c.created_at = e.ctx->now_iso();
            return e.ledger->save_compensation_order(c, e.ctx->now_iso());
        };

        SUBCASE("V-P1-04: kill switch cancels non-gap opening basket; unlock does NOT auto-fire") {
            const auto c = make_comp("comp-vp104", false, 10);
            (void)engine::engage_kill_switch(*e.ctx, "急停");
            CHECK(e.ledger->get_compensation_order(c.id)->status == core::CompStatus::CancelledUser);
            engine::unlock_kill_switch(*e.ctx);
            // Even if a non-gap row were somehow still Queued while leg.halt_reason is set, process MUST cancel it
            auto c2 = make_comp("comp-vp104-b", false, 10);
            engine::OrderGateway gw(*e.ctx);
            (void)engine::etf::process_etf_bot_compensations(*e.ctx, gw, true);
            CHECK(e.mock->place_calls == 0);
            CHECK(e.ledger->get_compensation_order(c2.id)->status == core::CompStatus::CancelledUser);
        }

        SUBCASE("V-P1-05: counting broker reject halts leg and blocks queue_etf_gaps infinite storm") {
            const auto c = make_comp("comp-vp105", true, 10);
            e.mock->results.push_back(
                m4a::result(broker::OrderOutcome::Rejected, "", "帳號權限不符", broker::BrokerErrorCode::None));
            engine::OrderGateway gw(*e.ctx);
            (void)engine::etf::process_etf_bot_compensations(*e.ctx, gw, true);
            CHECK(e.ledger->get_compensation_order(c.id)->status == core::CompStatus::Failed);
            const auto b_after = e.ledger->get_bot(bot.id);
            REQUIRE(b_after.has_value());
            CHECK_FALSE(b_after->tranches[0].etf_legs[0].halt_reason.empty());
            // queue_etf_gaps MUST NOT spawn another comp row!
            const auto gaps = engine::etf::queue_etf_gaps(*e.ctx, bot.id);
            CHECK(gaps.empty());
            CHECK(e.ledger->list_compensation_orders(std::string("queued")).empty());
        }

        SUBCASE("V-P1-06: InsufficientCash sets cash_deferred=true and non-gap row honours next_retry_at backoff") {
            e.set_cash(money("500"));  // need ~1,010 for 10 NVDA @ 101 -> InsufficientCash
            const auto c = make_comp("comp-vp106", true, 10);
            engine::OrderGateway gw(*e.ctx);
            (void)engine::etf::process_etf_bot_compensations(*e.ctx, gw, true);
            const auto after = e.ledger->get_compensation_order(c.id);
            REQUIRE(after.has_value());
            CHECK(after->status == core::CompStatus::Queued);
            CHECK(after->cash_deferred);
            // Because cash_deferred == true, a smaller affordable manual spot buy (2 NVDA = $200) is NOT deadlocked!
            const auto res = engine::buy_reservations(*e.ctx, e.ctx->settings());
            CHECK(res.all == money("0"));

            // Non-gap row with future next_retry_at is skipped when force == false, while cash_deferred c wakes on deposit!
            e.set_cash(money("50000"));
            auto c_ng = make_comp("comp-vp106-ng", false, 5);
            c_ng.next_retry_at = core::format_iso_utc(e.ctx->now_ms() + 300'000);
            e.ledger->save_compensation_order(c_ng, e.ctx->now_iso());
            (void)engine::etf::process_etf_bot_compensations(*e.ctx, gw, false);
            CHECK(e.mock->place_calls == 1);
            CHECK(e.ledger->get_compensation_order(c.id)->status == core::CompStatus::Executed);
            CHECK(e.ledger->get_compensation_order(c_ng.id)->status == core::CompStatus::Queued);
        }
    }

    TEST_CASE("V-P1-07: -rem and EOD-rolled BUY compensation rows scale budget_cap_usd down to remaining qty") {
        m4a::Env tw(core::BrokerType::ShioajiTwSim, tpe("2026-12-08", 11, 0), false);
        storage::QueuedCompensationOrder c;
        c.id = "comp-vp107";
        c.source = storage::CompSource::Spot;
        c.symbol = "2330";
        c.action = core::Action::Buy;
        c.order_type = storage::OrderKind::Lmt;
        c.quantity = Shares::of(1500);
        c.budget_cap_usd = money("1500428");
        c.original_trigger_price = px("1000");
        c.max_buy_limit_price = px("1000");
        c.status = core::CompStatus::Processing;
        c.created_at = tw.ctx->now_iso();
        tw.ledger->save_compensation_order(c, tw.ctx->now_iso());

        (void)engine::finalize_executed_with_shortfall(*tw.ctx, c, Shares::of(1500), Shares::of(1000), "部分送出", false);
        const auto rem = tw.ledger->get_compensation_order("comp-vp107-rem");
        REQUIRE(rem.has_value());
        CHECK(rem->quantity == Shares::of(500));
        CHECK(rem->budget_cap_usd < money("501000"));
        CHECK(rem->budget_cap_usd > money("499000"));

        // EOD roll on partially filled BUY (900/1000 filled, 100 remaining): rolled cap MUST shrink to ~10%
        storage::QueuedCompensationOrder orig;
        orig.id = "comp-vp107-roll";
        orig.source = storage::CompSource::Spot;
        orig.symbol = "2330";
        orig.action = core::Action::Buy;
        orig.order_type = storage::OrderKind::Lmt;
        orig.quantity = Shares::of(1000);
        orig.budget_cap_usd = money("1000285");
        orig.original_trigger_price = px("1000");
        orig.max_buy_limit_price = px("1000");
        orig.status = core::CompStatus::Executed;
        orig.created_at = tw.ctx->now_iso();
        tw.ledger->save_compensation_order(orig, tw.ctx->now_iso());

        storage::OrderRecord ord;
        ord.id = "ord-vp107-roll";
        ord.broker_type = core::BrokerType::ShioajiTwSim;
        ord.comp_id = orig.id;
        ord.leg_type = storage::LegType::Spot;
        ord.symbol = "2330";
        ord.action = core::Action::Buy;
        ord.order_type = storage::OrderKind::Lmt;
        ord.tif = storage::TifType::Rod;
        ord.quantity = Shares::of(1000);
        ord.filled_quantity = Shares::of(900);
        ord.limit_price = px("1000");
        ord.status = core::OrderStatus::Expired;
        ord.submitted_et_date = "2026-12-08";
        ord.effective_et_date = "2026-12-08";
        ord.created_at = tw.ctx->now_iso();
        tw.ledger->save_order(ord);

        const auto rolled_ev = engine::on_order_session_expired(*tw.ctx, ord);
        REQUIRE(rolled_ev.has_value());
        const auto rolled = tw.ledger->get_compensation_order("comp-vp107-roll-d1");
        REQUIRE(rolled.has_value());
        CHECK(rolled->quantity == Shares::of(100));
        CHECK(rolled->budget_cap_usd < money("101000"));
        CHECK(rolled->budget_cap_usd > money("99000"));
    }

    TEST_CASE("V-P1-08: submit_split_order aborts on Unknown/Rejected and replay_legs blocks multi-leg Rejected resend") {
        m4a::Env tw(core::BrokerType::ShioajiTwSim, tpe("2026-12-08", 10, 0), false);
        tw.set_cash(money("5000000"));
        tw.mock->quotes["2330"] = px("1000");
        tw.mock->limits = {px("900"), px("1100")};

        auto base_ord = [&] {
            storage::OrderRecord b;
            b.leg_type = storage::LegType::Spot;
            b.symbol = "2330";
            b.action = core::Action::Buy;
            b.order_type = storage::OrderKind::Lmt;
            b.tif = storage::TifType::Rod;
            return b;
        };
        const std::vector<engine::LegPlan> legs{{Shares::of(1000), px("1000")}, {Shares::of(500), px("1000")}};

        SUBCASE("Unknown on leg 0 aborts leg 1") {
            tw.mock->results.push_back(
                m4a::result(broker::OrderOutcome::Unknown, "", "timeout", broker::BrokerErrorCode::OutcomeUnknown));
            engine::OrderGateway gw(*tw.ctx);
            const auto res = engine::submit_split_order(*tw.ctx, gw, base_ord(), legs, engine::OrderOrigin::Spot, "k-unk");
            CHECK(tw.mock->place_calls == 1);
            CHECK(res["unknown"] == true);
            CHECK(res["split_legs_count"] == 1);
        }

        SUBCASE("Rejected on leg 0 aborts leg 1 and replay_legs returns Rejected replay instead of nullopt") {
            tw.mock->results.push_back(
                m4a::result(broker::OrderOutcome::Rejected, "", "price invalid", broker::BrokerErrorCode::None));
            engine::OrderGateway gw(*tw.ctx);
            const auto res = engine::submit_split_order(*tw.ctx, gw, base_ord(), legs, engine::OrderOrigin::Spot, "k-rej");
            CHECK(tw.mock->place_calls == 1);
            CHECK(res["sent_quantity"] == 0);
            const auto rep = engine::replay_legs(*tw.ctx, "k-rej", Shares::of(1500));
            REQUIRE(rep.has_value());
            CHECK(rep->value("idempotent_replay", false));
            CHECK((*rep)["split_orders"].size() == 1);
            // Protection crash-recovery opt-in still ignores rejected rows when ignore_rejected=true
            CHECK_FALSE(engine::replay_legs(*tw.ctx, "k-rej", Shares::of(1500), true).has_value());
        }
    }

    TEST_CASE("V-P1-09: unauthenticated X-Session-Token never mints conflicting key file and never 500s emergency kill") {
        const auto tmp = std::filesystem::temp_directory_path() / "gt_vp109_test";
        std::filesystem::remove_all(tmp);
        std::filesystem::create_directories(tmp);

        // Pre-populate .gridtrader_secrets.enc WITHOUT .gridtrader_secret.key (e.g. missing GRIDTRADER_MASTER_KEY env)
        {
            const auto env_with_key = [](std::string_view name) -> std::optional<std::string> {
                if (name == "GRIDTRADER_MASTER_KEY") return std::string("super-secret-master-key-vp109");
                return std::nullopt;
            };
            storage::SecretsStore ss(tmp, env_with_key);
            ss.save_all({{"shioaji_api_key", "dummy-api-key"}}, "paper");
            REQUIRE(std::filesystem::exists(ss.enc_path()));
            REQUIRE_FALSE(std::filesystem::exists(ss.key_path()));
        }

        // Now restart WITHOUT GRIDTRADER_MASTER_KEY: unauthenticated request with X-Session-Token: x
        {
            storage::DataStoreOptions opts;
            opts.data_dir = tmp;
            opts.mode = storage::OpenMode::ReadWrite;
            opts.env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
            storage::DataStore ds(opts);
            storage::AppSettings s = ds.global_settings();
            s.access_pin_hash = core::crypto::hash_pin("654321");
            ds.config().set_kv("settings", nlohmann::json{{"access_pin_hash", s.access_pin_hash}}.dump(),
                               "2026-12-08T00:00:00Z");

            core::ManualClock clk(1'800'000'000'000LL);
            api::AuthService auth(ds, clk, opts.env);

            // 1) Garbage X-Session-Token MUST NOT create .gridtrader_secret.key and MUST fall back to X-Access-Pin
            api::HttpRequest req;
            req.method = "POST";
            req.path = "/api/kill-switch";
            req.peer_ip = "127.0.0.1";
            req.headers.push_back({"x-session-token", "x"});
            req.headers.push_back({"x-access-pin", "654321"});
            const auto g = auth.guard(req);
            CHECK_FALSE(g.reject.has_value());
            CHECK(g.session_invalid);
            CHECK_FALSE(std::filesystem::exists(ds.secrets().key_path()));

            // 2) Even authenticated issue_session() MUST NOT overwrite/create key_path while enc_path exists;
            //    it falls back cleanly to an ephemeral key without throwing!
            const auto tok = auth.issue_session(s);
            REQUIRE(tok.has_value());
            CHECK_FALSE(std::filesystem::exists(ds.secrets().key_path()));
            CHECK(ds.secrets().session_key_ephemeral());
            CHECK(auth.verify_session(s, *tok));
        }
        std::filesystem::remove_all(tmp);
    }

    TEST_CASE("V-P1-10 & V-P1-11: protection alerts formatted, Failed emits alert, sync_broker_orders notifies Telegram") {
        // 1) Formatters exist for blocked / triggered / failed + flat compensation_queued fallback
        const auto h_blk = notify::format_event_telegram_html(
            notify::Json{{"event", "position_protection_blocked"},
                         {"account_id", "shioaji_live"},
                         {"symbol", "NVDA"},
                         {"label", "止損 1"},
                         {"eval_price", 120.5},
                         {"reason", "股數遭圈存"}});
        REQUIRE(h_blk.has_value());
        CHECK(h_blk->find("持倉止盈止損受阻") != std::string::npos);

        const auto h_fail = notify::format_event_telegram_html(
            notify::Json{{"event", "position_protection_failed"},
                         {"account_id", "shioaji_tw_live"},
                         {"symbol", "2330"},
                         {"label", "停損"},
                         {"eval_price", 980.0},
                         {"reason", "連續遭拒"}});
        REQUIRE(h_fail.has_value());
        CHECK(h_fail->find("持倉止盈止損已失效") != std::string::npos);

        const auto h_flat = notify::format_event_telegram_html(
            notify::Json{{"event", "compensation_queued"},
                         {"account_id", "shioaji_tw_live"},
                         {"symbol", "2330"},
                         {"action", "SELL"},
                         {"quantity", 1000},
                         {"scheduled_open_tw", "明日 08:30"},
                         {"reason", "當日鎖倉"}});
        REQUIRE(h_flat.has_value());
        CHECK(h_flat->find("2330 SELL 1000股") != std::string::npos);

        // 2) TelegramNotifier logs Warn on unformatted event kind (never silent drop)
        auto sink = std::make_shared<core::MemoryLogSink>();
        notify::NotifierOptions topts;
        topts.logger = std::make_shared<const core::Logger>(sink, core::LogLevel::Warn);
        auto mock_http = std::make_shared<m3test::MockHttp>();
        notify::TelegramNotifier notifier(mock_http, [] { return notify::TelegramCredentials{}; }, topts);
        const std::vector<engine::EngineEvent> unknown_evs{{"unregistered_event_vp110", engine::Json{{"event", "unregistered_event_vp110"}}}};
        CHECK(notifier.enqueue_events(unknown_evs, core::BrokerType::ShioajiLive, "永豐美股實盤") == 0);
        notifier.stop();
        bool saw_warn = false;
        for (const auto& line : sink->lines()) {
            if (line.find("telegram_event_unformatted") != std::string::npos) saw_warn = true;
        }
        CHECK(saw_warn);

        // 3) V-P1-11: live fill & terminal fractional fill via sync_broker_orders MUST notify Telegram
        auto make_upd = [](const std::string& bid, broker::TradeStatus st, std::int64_t qty, std::int64_t filled, Px avg) {
            broker::BrokerTradeStatus u;
            u.broker_order_id = bid;
            u.symbol = "NVDA";
            u.action = core::Action::Buy;
            u.has_action = true;
            u.order_datetime_ms = m4a::ny("2026-12-08", 11, 0);
            u.status = st;
            u.order_qty = Shares::of(qty);
            u.filled_qty = Shares::of(filled);
            u.avg_fill_price = avg;
            return u;
        };
        m4a::Env e(core::BrokerType::ShioajiLive, m4a::ny("2026-12-08", 11, 0), false);
        e.set_cash(money("50000"));
        e.mock->quotes["NVDA"] = px("100");
        auto s1 = m4a::submit(e, m4a::draft("NVDA", core::Action::Buy, 10, "100"));
        REQUIRE(s1.kind == engine::SubmitKind::Submitted);
        e.notified.clear();
        e.mock->statuses[s1.order.broker_order_id] = make_upd(s1.order.broker_order_id, broker::TradeStatus::Filled, 10, 10, px("100"));
        const auto synced = engine::sync_broker_orders(*e.ctx, true);
        REQUIRE(synced.size() == 1);
        CHECK(synced[0].payload.value("_notified", false));
        CHECK(e.notified_type("order_filled"));

        // Fractional terminal fill -> order_needs_review notified
        auto s2 = m4a::submit(e, m4a::draft("NVDA", core::Action::Buy, 10, "100"));
        REQUIRE(s2.kind == engine::SubmitKind::Submitted);
        e.notified.clear();
        auto frac = make_upd(s2.order.broker_order_id, broker::TradeStatus::Filled, 10, 9, px("100"));
        frac.has_fractional_fill = true;
        frac.exact_filled_qty = ratio("9.5");
        e.mock->statuses[s2.order.broker_order_id] = frac;
        const auto synced_f = engine::sync_broker_orders(*e.ctx, true);
        REQUIRE(synced_f.size() == 1);
        CHECK(e.notified_type("order_needs_review"));
    }
}
