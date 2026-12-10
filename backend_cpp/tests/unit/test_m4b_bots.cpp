// M4-B grid-bot scenarios against real temp SQLite ledgers + PaperBroker / a fault-injecting broker: lifecycle
// (create / idempotency / edit guards / pause / resume / close-out / delete / archive), US proximity staging + touch
// triggers + the RTH-only guard (never on extended / overnight / stale ticks), TW 08:30 resting ROD orders with the
// 2026/12/07 whole + odd split and target-drift cancel-replace, and the Tier 3 trailing exit (exiting, chase, rebound,
// next-day 08:30 limit-down carryover with the `reference > stop line` check).
#include "m4b_support.hpp"

#include "engine/bot_evaluate.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/order_sync.hpp"
#include "engine/reservations.hpp"
#include "engine/tw_resting.hpp"

using namespace m4b;
using core::Action;
using core::OrderStatus;

namespace {

engine::CreateBotRequest req(const std::string& sym, const char* budget, const char* ref_high, std::vector<std::int64_t> drops = {0, 10, 20}) {
    engine::CreateBotRequest r;
    r.symbol = sym;
    r.budget_usd = money(budget);
    r.reference_high = px(ref_high);
    r.buy_drops_pct.clear();
    for (const auto d : drops) r.buy_drops_pct.push_back(Ratio::from_units(d));
    return r;
}

std::string last_mock_id(const Env& e) { return "MOCK-" + std::to_string(e.mock->place_calls); }

}  // namespace

TEST_SUITE("m4b.bots") {
    TEST_CASE("lifecycle: create (immediate T1) / idempotent replay / edit guards / pause / resume / close-out / delete / archive") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        e.md->set_override("SMH", px("100"));
        e.set_cash(money("10000"));
        auto r = req("SMH", "3000", "120");
        r.immediate_first_tranche = true;
        r.idempotency_key = "create-smh-0001";
        const auto res = engine::create_bot(*e.ctx, *e.gw, r);
        const std::string id = res.bot.id;
        CHECK(res.bot.tranches.size() == 3);
        CHECK(res.bot.tp_tiers.size() == 3);
        CHECK(res.bot.name == "SMH 寬網格 #1");
        CHECK(res.first_tranche.event == "order_filled");  // paper marketable limit (100 x 1.003) filled at the quote
        auto bot = *e.ledger->get_bot(id);
        CHECK(bot.total_shares.is_positive());
        CHECK(bot.tranches[0].status == core::TrancheStatus::Filled);
        CHECK(bot.total_shares == bot.tranches[0].planned_shares);
        const auto orders_before = e.ledger->list_orders(50).size();
        const auto replay = engine::create_bot(*e.ctx, *e.gw, r);
        CHECK(replay.idempotent_replay);
        CHECK(replay.bot.id == id);
        CHECK(e.ledger->list_orders(50).size() == orders_before);  // never a second order
        CHECK(e.ledger->list_bots().size() == 1);
        // edit guards: TP2 must stay above TP1; a holding bot may not be deleted without a share transfer
        engine::UpdateBotRequest bad;
        bad.tp2_pct = Ratio::from_units(10);
        CHECK_THROWS_AS(engine::update_bot(*e.ctx, id, bad), engine::EngineError);
        CHECK_THROWS_AS(engine::delete_bot(*e.ctx, id, false), engine::EngineError);
        engine::UpdateBotRequest grid;
        grid.budget_usd = money("4000");
        grid.name = "SMH 主網格";
        const auto upd = engine::update_bot(*e.ctx, id, grid);
        REQUIRE(upd);
        CHECK(upd->budget_usd == money("4000"));
        CHECK(upd->name == "SMH 主網格");
        // pause / resume
        auto paused = engine::set_bot_paused(*e.ctx, id, true);
        REQUIRE(paused);
        CHECK(paused->is_paused);
        CHECK(paused->pause_reason == std::optional<std::string>("user"));
        CHECK(paused->status == core::BotStatus::Paused);
        CHECK(engine::evaluate_bot(*e.ctx, *e.gw, id).empty());  // a user-paused bot is never evaluated
        auto resumed = engine::set_bot_paused(*e.ctx, id, false);
        CHECK_FALSE(resumed->is_paused);
        CHECK(resumed->status == core::BotStatus::Holding);
        // close-out: cancel everything + protective marketable SELL of every free share (through the gateway)
        engine::CloseBotRequest close;
        close.mode = engine::CloseMode::ProtectiveSell;
        const auto closed = engine::close_bot(*e.ctx, *e.gw, id, close);
        CHECK(closed.sell.event == "order_filled");
        CHECK(closed.sell.orders.front().limit_price == px("99.5"));  // 100 x (1 - 0.5 %), never an unprotected MKT
        bot = *e.ledger->get_bot(id);
        CHECK_FALSE(bot.total_shares.is_positive());
        CHECK(bot.is_paused);
        CHECK(e.saw("bot_closed"));
        // archive = delete + an immutable record
        const auto rec = engine::archive_bot(*e.ctx, id, false);
        CHECK(rec["bot_id"] == id);
        CHECK_FALSE(e.ledger->get_bot(id).has_value());
        CHECK(engine::list_archived_bots(*e.ctx).size() == 1);
        CHECK(wording_violations(event_texts(e.events), core::Market::US).empty());
    }

    TEST_CASE("delete with share transfer keeps the cost basis in the manual position") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        e.md->set_override("SMH", px("100"));
        e.set_cash(money("10000"));
        auto r = req("SMH", "3000", "120");
        r.immediate_first_tranche = true;
        const auto res = engine::create_bot(*e.ctx, *e.gw, r);
        const auto shares = e.ledger->get_bot(res.bot.id)->total_shares;
        REQUIRE(shares.is_positive());
        CHECK(engine::delete_bot(*e.ctx, res.bot.id, true));
        const auto pos = e.ledger->get_manual_position("SMH");
        REQUIRE(pos);
        CHECK(pos->shares == shares);
        CHECK(e.saw("bot_deleted"));
    }

    TEST_CASE("US proximity: software stage inside the band, withdraw when the price runs away, touch fires the buy") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        e.md->set_override("SMH", px("100"));
        e.set_cash(money("10000"));
        const auto bot = engine::create_bot(*e.ctx, *e.gw, req("SMH", "3000", "120", {5, 10, 20})).bot;
        CHECK(bot.tranches[0].trigger_price == px("95"));
        CHECK(engine::evaluate_bot(*e.ctx, *e.gw, bot.id).empty());  // 5.26 % above T1: nothing
        e.md->set_override("SMH", px("95.5"));
        auto evs = engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK(has_event(evs, "order_staged"));
        auto b = *e.ledger->get_bot(bot.id);
        CHECK(b.tranches[0].status == core::TrancheStatus::Staged);
        CHECK(b.tranches[0].staged_order_id.value_or("").rfind("STG-", 0) == 0);
        CHECK(engine::buy_reservations(*e.ctx, e.settings).all.is_positive());  // the stage reserves cash
        CHECK(e.ledger->list_orders(10).empty());                               // ... but sends nothing
        e.md->set_override("SMH", px("98"));
        evs = engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK(has_event(evs, "order_withdrawn"));
        CHECK(e.ledger->get_bot(bot.id)->tranches[0].status == core::TrancheStatus::Waiting);
        e.md->set_override("SMH", px("95.6"));
        engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK(e.ledger->get_bot(bot.id)->tranches[0].status == core::TrancheStatus::Staged);
        e.md->set_override("SMH", px("94.9"));
        evs = engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK(has_event(evs, "order_filled"));
        b = *e.ledger->get_bot(bot.id);
        CHECK(b.tranches[0].status == core::TrancheStatus::Filled);
        CHECK(b.tranches[0].fill_price == std::optional<Px>(px("94.9")));
        CHECK(wording_violations(event_texts(e.events), core::Market::US).empty());
    }

    TEST_CASE("US RTH-only guard: never fires on after-hours, not-yet-open, extended-session or stale ticks") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-07", 18), false);
        e.set_cash(money("20000"));
        set_quote(e, "SMH", "100");
        const auto bot = engine::create_bot(*e.ctx, *e.gw, req("SMH", "3000", "120")).bot;  // T1 trigger = 100
        set_quote(e, "SMH", "99");
        engine::evaluate_bot(*e.ctx, *e.gw, bot.id);  // 18:00 ET after-hours print below the trigger
        CHECK(e.mock->place_calls == 0);
        e.clock.set_utc_ms(ny("2026-12-08", 10));
        set_quote(e, "SMH", "99", false);  // regular session but today's open not seen yet
        engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK(e.mock->place_calls == 0);
        {
            const std::lock_guard<std::mutex> lock(e.mock->mu);
            auto q = live_quote("SMH", "99", core::Market::US);
            q.extended_session = feeds::ExtendedSession::Post;  // an extended-hours print
            e.mock->full_quotes["SMH"] = q;
        }
        engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK(e.mock->place_calls == 0);
        {
            const std::lock_guard<std::mutex> lock(e.mock->mu);
            auto q = live_quote("SMH", "99", core::Market::US);
            q.is_stale = true;
            e.mock->full_quotes["SMH"] = q;
        }
        engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK(e.mock->place_calls == 0);
        set_quote(e, "SMH", "99");  // a fresh regular-session print: the touch trigger fires
        const auto evs = engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK(e.mock->place_calls == 1);
        CHECK(has_event(evs, "order_submitted"));
        CHECK(e.mock->placed.front().limit_or_zero() == px("99.3"));  // 99 x 1.003 snapped up
        CHECK(e.ledger->get_bot(bot.id)->tranches[0].status == core::TrancheStatus::Submitted);
    }

    TEST_CASE("TW 08:30 resting ROD: whole lots + odd remainder together, band-checked, drift cancels and re-places") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 8, 35), false);
        e.set_cash(money("10000000"));
        e.mock->limits = {px("900"), px("1100")};
        set_quote(e, "2330", "1000");
        const auto bot = engine::create_bot(*e.ctx, *e.gw, req("2330", "6000000", "1100", {5, 10, 20})).bot;
        const auto planned = bot.tranches[0].planned_shares;
        REQUIRE(planned.count() > 1000);
        REQUIRE(planned.count() % 1000 != 0);
        CHECK(bot.tranches[0].trigger_price == px("950"));
        engine::evaluate_bot(*e.ctx, *e.gw, bot.id);  // 08:35 pre-open auction
        REQUIRE(e.mock->placed.size() == 2);
        CHECK(e.mock->placed[0].quantity == Shares::of(1000));
        CHECK(e.mock->placed[1].quantity == Shares::of(planned.count() - 1000));  // the odd leg goes out at 08:30 too
        CHECK(e.mock->placed[0].limit_or_zero() == px("950"));
        CHECK(e.mock->placed[1].limit_or_zero() == px("950"));  // resting AT its target (odd-lot book never lifts it)
        CHECK(e.mock->placed[1].tif == storage::TifType::Rod);
        CHECK(e.ledger->get_bot(bot.id)->tranches[0].status == core::TrancheStatus::Submitted);
        engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK(e.mock->placed.size() == 2);  // fully resting: nothing new
        // target drift (re-plan / ex-dividend): the working legs are cancelled and re-placed at the new price
        auto b = *e.ledger->get_bot(bot.id);
        b.tranches[0].trigger_price = px("940");
        e.ledger->save_bot(b, e.ctx->now_iso());
        engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK(e.mock->cancel_calls == 2);
        for (const auto& o : e.ledger->list_open_orders()) CHECK(o.status == OrderStatus::CancelPending);
        // a target below today's limit-down is unreachable: nothing is sent, the tranche waits
        CHECK_FALSE(engine::tw_resting_price(*e.ctx, "2330", px("880"), Action::Buy).has_value());
        CHECK(engine::tw_resting_price(*e.ctx, "2330", px("1150"), Action::Buy) == std::optional<Px>(px("1100")));  // rests at limit-up
        CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
    }

    TEST_CASE("Tier 3 trailing exit: exiting, chase below the lowest limit after the cooldown, rebound, 08:30 limit-down carryover") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.mock->limits = {px("97.5"), px("119")};
        const auto bot = holding_bot(e, "2317", 2000, "100", "120");  // stop line = 120 x 0.91 = 109.2
        set_quote(e, "2317", "108");
        auto evs = engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK(has_event(evs, "trailing_exit_started"));
        REQUIRE(e.mock->placed.size() == 1);
        CHECK(e.mock->placed[0].action == Action::Sell);
        CHECK(e.mock->placed[0].quantity == Shares::of(2000));
        CHECK(e.mock->placed[0].limit_or_zero() == px("107"));  // 108 x 0.995 = 107.46 snapped down to the 0.5 tick
        auto b = *e.ledger->get_bot(bot.id);
        CHECK(b.tp_tiers[2].exit_active);
        CHECK(b.tp_tiers[2].status == core::TierStatus::Exiting);
        // chase: a real trade below our limit, but inside the 45 s cooldown -> wait
        set_quote(e, "2317", "106.5");
        engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK(e.mock->placed.size() == 1);
        e.clock.advance_ms(46'000);
        e.mock->set_status(last_mock_id(e), broker::TradeStatus::Cancelled, 2000, 0, std::nullopt, "2317", Action::Sell);
        evs = engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        REQUIRE(e.mock->placed.size() == 2);
        CHECK(e.mock->placed[1].limit_or_zero() == px("105.5"));
        CHECK(has_event(evs, "trailing_exit_repriced"));
        // rebound above the stop line: exit orders pulled, back to armed
        e.mock->set_status(last_mock_id(e), broker::TradeStatus::Cancelled, 2000, 0, std::nullopt, "2317", Action::Sell);
        set_quote(e, "2317", "110");
        evs = engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK(has_event(evs, "trailing_exit_reverted"));
        b = *e.ledger->get_bot(bot.id);
        CHECK_FALSE(b.tp_tiers[2].exit_active);
        CHECK(b.tp_tiers[2].status == core::TierStatus::Armed);
        // exit again late in the day, the exchange never fills it (locked limit-down) and the ROD dies at the close
        set_quote(e, "2317", "108");
        engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        REQUIRE(e.mock->placed.size() == 3);
        e.mock->set_status(last_mock_id(e), broker::TradeStatus::Cancelled, 2000, 0, std::nullopt, "2317", Action::Sell);
        engine::sync_broker_orders(*e.ctx);
        CHECK(e.ledger->list_open_orders().empty());
        CHECK(e.ledger->get_bot(bot.id)->tp_tiers[2].status == core::TierStatus::Exiting);
        // next day 08:35: today's reference already back ABOVE the stop line -> no blind limit-down dump
        e.clock.set_utc_ms(tpe("2026-12-09", 8, 35));
        e.mock->limits = {px("97.2"), px("118.8")};
        e.mock->refs["2317"] = px("110");
        const auto sess = e.ctx->session();
        REQUIRE(sess.is_preopen_auction);
        engine::place_tw_resting_orders(*e.ctx, *e.gw, bot.id, sess, false);
        CHECK(e.mock->placed.size() == 3);
        // reference still below the stop line -> every remaining share queues at today's limit-down for 09:00
        e.mock->refs["2317"] = px("108");
        engine::place_tw_resting_orders(*e.ctx, *e.gw, bot.id, sess, false);
        REQUIRE(e.mock->placed.size() == 4);
        CHECK(e.mock->placed[3].limit_or_zero() == px("97.2"));
        CHECK(e.mock->placed[3].quantity == Shares::of(2000));
        CHECK(e.mock->placed[3].action == Action::Sell);
        CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
    }
}
