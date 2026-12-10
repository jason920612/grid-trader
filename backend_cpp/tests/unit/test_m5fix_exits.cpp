// M5-Fix group EXITS regressions (P1-B P1-D P2-15: prior-day Tier-3 carry-over, ex-dividend exit freeze, atomic
// corporate-action dedup).
#include "m5fix_exits_support.hpp"

// >>> M5-Fix P1-B
namespace m5fix_p1b {
using namespace m5fix_exits;
TEST_CASE("M5-Fix P1-B: a vanished prior-day Tier-3 exit ROD stays needs_review while Tier 3 keeps exiting (yd-verified carry-over)") {
    Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
    const auto exit_order = start_tw_exit(e, "2317");
    const std::string bot_id = exit_order.bot_id.value_or("");
    REQUIRE(e.ledger->get_bot(bot_id)->tp_tiers[2].status == core::TierStatus::Exiting);
    REQUIRE(e.ledger->get_bot(bot_id)->tp_tiers[2].staged_order_id.has_value());
    // locked limit-down: the ROD is unfilled at 13:30, the PC is off until the next morning, the broker no longer lists
    // it.  The broker's yd still shows all 2000 shares (the ROD never filled).
    next_morning(e, "2317", 8, 35, 2000);
    (void)engine::sync_broker_orders(*e.ctx);
    CHECK(e.ledger->get_order_by_id(exit_order.id)->status == core::OrderStatus::NeedsReview);  // kept for the audit
    auto b = *e.ledger->get_bot(bot_id);
    CHECK(b.tp_tiers[2].status == core::TierStatus::Exiting);  // pre-fix: Unknown -> no carry-over, no stop exit
    CHECK(b.tp_tiers[2].exit_active);
    CHECK_FALSE(b.tp_tiers[2].staged_order_id.has_value());
    CHECK_FALSE(b.tp_tiers[2].staged_at.has_value());
    CHECK(e.notified_type("order_needs_review"));  // the operator is told on Telegram
    // 08:35: the carry-over queues every broker-verified share at today's limit-down for the 09:00 opening auction
    (void)preopen_pass(e, bot_id);
    REQUIRE(e.mock->placed.size() == 2);
    CHECK(e.mock->placed[1].action == core::Action::Sell);
    CHECK(e.mock->placed[1].quantity == Shares::of(2000));
    CHECK(e.mock->placed[1].limit_or_zero() == px("97.2"));
    (void)preopen_pass(e, bot_id);  // the new order reserves its shares: never a second copy
    CHECK(e.mock->placed.size() == 2);
    CHECK(e.ledger->get_order_by_id(exit_order.id)->status == core::OrderStatus::NeedsReview);  // never touched
    CHECK(e.mock->cancel_calls == 0);
    // 09:01 a print still below the stop line: the live exit is driven (no freeze), the stale row never blocks it
    e.clock.set_utc_ms(tpe("2026-12-09", 9, 1));
    set_quote(e, "2317", "100");
    (void)engine::evaluate_bot(*e.ctx, *e.gw, bot_id);
    CHECK(e.ledger->get_bot(bot_id)->tp_tiers[2].status == core::TierStatus::Exiting);
    CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
}
TEST_CASE("M5-Fix P1-B: the carry-over never re-sells a share the vanished ROD may already have sold") {
    Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
    const auto exit_order = start_tw_exit(e, "2317");
    const std::string bot_id = exit_order.bot_id.value_or("");
    SUBCASE("1500 filled before it died: yd 500 -> exactly 500 more") {
        next_morning(e, "2317", 8, 35, 500);
        (void)engine::sync_broker_orders(*e.ctx);
        (void)preopen_pass(e, bot_id);
        REQUIRE(e.mock->placed.size() == 2);
        CHECK(e.mock->placed[1].quantity == Shares::of(500));
    }
    SUBCASE("all 2000 filled; the broker's 1000 are the manual position's -> nothing sold for the bot") {
        manual_position(e, "2317", 1000, "90");
        next_morning(e, "2317", 8, 35, 1000);
        (void)engine::sync_broker_orders(*e.ctx);
        (void)preopen_pass(e, bot_id);
        CHECK(e.mock->placed.size() == 1);
    }
    SUBCASE("no verified broker yd: fail closed, one alert a day") {
        next_morning(e, "2317", 8, 35, std::nullopt);
        (void)engine::sync_broker_orders(*e.ctx);
        const std::size_t vanish_alerts = notified_count(e, "order_needs_review");
        CHECK(vanish_alerts == 1);
        (void)preopen_pass(e, bot_id);
        (void)preopen_pass(e, bot_id);
        CHECK(e.mock->placed.size() == 1);
        CHECK(notified_count(e, "order_needs_review") == vanish_alerts + 1);
        CHECK(e.ledger->get_bot(bot_id)->tp_tiers[2].status == core::TierStatus::Exiting);
    }
    CHECK(e.ledger->get_order_by_id(exit_order.id)->status == core::OrderStatus::NeedsReview);
    CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
}
}  // namespace m5fix_p1b
// <<< M5-Fix P1-B

namespace m5fix_p1b_us {
using namespace m5fix_exits;
TEST_CASE("M5-Fix P1-B: US - the vanished DAY exit keeps Tier 3 exiting + alerts, but nothing is re-sold without broker proof") {
    Env e(core::BrokerType::ShioajiLive, ny("2026-12-07", 11), false);
    const auto bot = holding_bot(e, "SMH", 100, "100", "120");  // stop line 109.2
    set_quote(e, "SMH", "108");
    (void)engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
    REQUIRE(e.mock->place_calls == 1);
    const auto exit_order = e.ledger->list_open_orders().front();
    e.clock.set_utc_ms(ny("2026-12-08", 10));  // the broker no longer lists yesterday's DAY order
    (void)engine::sync_broker_orders(*e.ctx);
    CHECK(e.ledger->get_order_by_id(exit_order.id)->status == core::OrderStatus::NeedsReview);
    auto b = *e.ledger->get_bot(bot.id);
    CHECK(b.tp_tiers[2].status == core::TierStatus::Exiting);
    CHECK_FALSE(b.tp_tiers[2].staged_order_id.has_value());
    CHECK(e.notified_type("order_needs_review"));
    set_quote(e, "SMH", "105");  // still below the stop: no yd exists in the US, so no unverified re-sell
    (void)engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
    CHECK(e.mock->place_calls == 1);
    set_quote(e, "SMH", "115");  // a rebound never touches the row under review and keeps the exit mode
    (void)engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
    CHECK(e.mock->cancel_calls == 0);
    CHECK(e.ledger->get_bot(bot.id)->tp_tiers[2].status == core::TierStatus::Exiting);
    CHECK(wording_violations(event_texts(e.events), core::Market::US).empty());
}
}  // namespace m5fix_p1b_us

// >>> M5-Fix P1-D
namespace m5fix_p1d {
using namespace m5fix_exits;
TEST_CASE("M5-Fix P1-D: an ex-dividend gap with no recorded close and a failed schedule freezes the Tier-3 trailing trigger") {
    Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 8, 30), false);
    KbarBroker* kb = install_kbar_broker(e);
    // the backend was down after 13:35 yesterday: no tw_close row, only the daily K-bars know 2330 closed at 100
    kb->bars["2330"] = {daily_bar("2026-12-04", "101"), daily_bar("2026-12-07", "100")};
    auto bot = holding_bot(e, "2330", 1000, "80", "100");
    bot.trailing_stop_pct = Ratio::from_units(3);  // stop line 97
    bot = e.ledger->save_bot(bot, e.ctx->now_iso());
    REQUIRE_FALSE(engine::recorded_tw_close(*e.ctx, "2330", "2026-12-07").has_value());
    e.mock->refs["2330"] = px("95");  // ex-dividend 5 today ...
    int fetches = 0;
    set_schedule(e, std::nullopt, &fetches);  // ... while the TWT48U / TPEx fetch fails
    auto evs = engine::check_tw_corporate_actions(*e.ctx);
    CHECK(has_event(evs, "corporate_action_buy_paused"));  // pre-fix: no close -> nothing at all
    CHECK(has_event(evs, "corporate_action_paused"));      // the exit-freeze warning ...
    CHECK(e.notified_type("corporate_action_paused"));     // ... on Telegram
    CHECK(e.ledger->get_bot(bot.id)->buy_paused);
    CHECK(e.ledger->get_kv("corp_action_exit_freeze:2330") == std::optional<std::string>("2026-12-08"));
    CHECK_FALSE(checked_today(e, "2330", "2026-12-08"));  // NOT marked checked while the schedule failed
    // the next cycles retry the classification (schedule retried after 10 minutes) but never repeat the warnings
    e.clock.advance_ms(11 * 60'000);
    evs = engine::check_tw_corporate_actions(*e.ctx);
    CHECK(evs.empty());
    CHECK(fetches == 2);
    CHECK_FALSE(checked_today(e, "2330", "2026-12-08"));
    // 09:00 print 95.5 is below the UNSCALED stop line 97: Tier 3 must not flip Armed -> Exiting nor sell
    e.clock.set_utc_ms(tpe("2026-12-08", 9, 0));
    set_quote(e, "2330", "95.5");
    evs = engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
    CHECK_FALSE(has_event(evs, "trailing_exit_started"));
    CHECK(e.mock->place_calls == 0);
    CHECK(e.ledger->get_bot(bot.id)->tp_tiers[2].status == core::TierStatus::Armed);
    // the user confirms the price basis (buy resume): the freeze is lifted and the stop protects again
    engine::UpdateBotRequest resume;
    resume.buy_paused = false;
    REQUIRE(engine::update_bot(*e.ctx, bot.id, resume));
    CHECK_FALSE(e.ledger->get_kv("corp_action_exit_freeze:2330").has_value());
    evs = engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
    CHECK(has_event(evs, "trailing_exit_started"));
    CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
}
}  // namespace m5fix_p1d
// <<< M5-Fix P1-D

namespace m5fix_p1d_more {
using namespace m5fix_exits;
TEST_CASE("M5-Fix P1-D: the K-bar fallback is date-exact; a schedule that answers later scales once and lifts the freeze") {
    Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 8, 30), false);
    KbarBroker* kb = install_kbar_broker(e);
    kb->bars["2330"] = {daily_bar("2026-12-04", "100"), daily_bar("2026-12-08", "95")};  // no 12-07 bar, a today bar
    auto bot = holding_bot(e, "2330", 1000, "80", "100");
    e.mock->refs["2330"] = px("95");
    int fetches = 0;
    set_schedule(e, std::nullopt, &fetches);
    CHECK(engine::check_tw_corporate_actions(*e.ctx).empty());  // never guessed off another day's bar
    CHECK(fetches == 0);
    CHECK_FALSE(checked_today(e, "2330", "2026-12-08"));  // retried: the close may still show up
    kb->bars["2330"] = {daily_bar("2026-12-04", "101"), daily_bar("2026-12-07", "100"), daily_bar("2026-12-08", "95")};
    CHECK(has_event(engine::check_tw_corporate_actions(*e.ctx), "corporate_action_paused"));
    REQUIRE(e.ledger->get_kv("corp_action_exit_freeze:2330").has_value());
    e.clock.advance_ms(11 * 60'000);
    set_schedule(e, market::ExRightsSchedule{{"2330", {"2026-12-08", "息"}}}, &fetches);
    CHECK(has_event(engine::check_tw_corporate_actions(*e.ctx), "ex_dividend_adjusted"));
    CHECK(e.ledger->get_bot(bot.id)->trailing_high_price == px("95"));  // 100 x 95 / 100
    CHECK_FALSE(e.ledger->get_kv("corp_action_exit_freeze:2330").has_value());  // the high is scaled: no freeze needed
    CHECK(checked_today(e, "2330", "2026-12-08"));
    CHECK(engine::check_tw_corporate_actions(*e.ctx).empty());
    CHECK(e.ledger->get_bot(bot.id)->trailing_high_price == px("95"));  // once
    CHECK(wording_violations(event_texts(e.events), core::Market::TW).empty());
}
}  // namespace m5fix_p1d_more

namespace m5fix_p2_15 {
using namespace m5fix_exits;
TEST_CASE("M5-Fix P2-15: a failure on the second symbol never re-scales the first on the next cycle") {
    Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 8, 30), false);
    const auto a = holding_bot(e, "2317", 1000, "90", "120");
    const auto b = holding_bot(e, "2330", 1000, "900", "1100");
    record_close(e, "2317", "2026-12-07", "100");
    record_close(e, "2330", "2026-12-07", "1000");
    e.mock->refs["2317"] = px("95");
    e.mock->refs["2330"] = px("950");
    set_schedule(e, market::ExRightsSchedule{{"2317", {"2026-12-08", "息"}}, {"2330", {"2026-12-08", "息"}}});
    fail_bot_saves(e, "NEW.symbol = '2330'");
    (void)corp_check_tolerant(e);
    CHECK(e.ledger->get_bot(a.id)->trailing_high_price == px("114"));   // 120 x 0.95
    CHECK(e.ledger->get_bot(b.id)->trailing_high_price == px("1100"));  // rolled back
    CHECK(checked_today(e, "2317", "2026-12-08"));                      // committed WITH its scaling
    CHECK_FALSE(checked_today(e, "2330", "2026-12-08"));
    heal_bot_saves(e);
    e.events.clear();
    (void)corp_check_tolerant(e);
    CHECK(e.ledger->get_bot(a.id)->trailing_high_price == px("114"));   // pre-fix: 108.5 (scaled twice)
    CHECK(e.ledger->get_bot(b.id)->trailing_high_price == px("1045"));  // 1100 x 0.95, once
    CHECK(std::count_if(e.events.begin(), e.events.end(), [](const auto& ev) { return ev.type == "ex_dividend_adjusted"; }) == 1);
    CHECK(engine::check_tw_corporate_actions(*e.ctx).empty());
}
TEST_CASE("M5-Fix P2-15: an ETF bot failing after the symbol's plain bot was scaled never re-scales the plain bot") {
    Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
    const std::string etf_id = make_tw_etf(e, "2330", "1000", "2317", "200");
    const auto etf_bot = make_etf_bot(e, etf_id);
    REQUIRE(e.ledger->get_bot(etf_bot.id)->reference_high == px("100"));
    const auto plain = holding_bot(e, "2330", 1000, "900", "1100");
    record_close(e, "2330", "2026-12-07", "1000");
    record_close(e, "2317", "2026-12-07", "200");
    e.mock->refs["2330"] = px("990");
    e.mock->refs["2317"] = px("200");
    set_schedule(e, market::ExRightsSchedule{{"2330", {"2026-12-08", "息"}}});
    fail_bot_saves(e, "NEW.id = '" + etf_bot.id + "'");
    (void)corp_check_tolerant(e);
    CHECK(e.ledger->get_bot(plain.id)->trailing_high_price == px("1090"));  // 1100 x 0.99 = 1089 -> the 5 tick
    CHECK(e.ledger->get_bot(etf_bot.id)->reference_high == px("100"));     // rolled back
    CHECK_FALSE(checked_today(e, "2330", "2026-12-08"));
    heal_bot_saves(e);
    (void)corp_check_tolerant(e);
    CHECK(e.ledger->get_bot(plain.id)->trailing_high_price == px("1090"));  // pre-fix: 1080 (scaled twice)
    CHECK(e.ledger->get_bot(etf_bot.id)->reference_high == px("99.5"));    // (50 x 0.99 + 50) / 100, once
    CHECK(checked_today(e, "2330", "2026-12-08"));
    CHECK(engine::check_tw_corporate_actions(*e.ctx).empty());
}
}  // namespace m5fix_p2_15
