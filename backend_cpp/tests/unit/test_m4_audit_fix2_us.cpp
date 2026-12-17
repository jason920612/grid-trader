// M4-Fix-2 red-team audit wave 2 regressions, group US TRIGGER GRADE:
//   P1-13 US trailing-exit / proximity state transitions ran on pre / post / overnight and stale prints: a live / sim US
//         quote that is not trigger-grade (rth_session_ready && !is_stale && !is_halted && !simtrade, a stream tick or a
//         fresh verified snapshot) now never moves Armed -> Exiting, never reverts Exiting -> Armed, never cancels the
//         working exit order and never moves / withdraws a staged proximity order by price.
//   P1-14 snapshot-poll quotes were trigger-grade and `Quote` defaults failed open: explicit QuoteOrigin on every
//         producer, rth_session_ready defaults false (Unknown origin never trigger-grade), the US snapshot parser honours
//         `session`, needs open > 0 for RTH-ready, a valid ts, and <= 60 s freshness (also re-checked on a cache hit).
#include "m4b_support.hpp"
#include "m3_env.hpp"

#include "broker/shioaji_us.hpp"
#include "engine/bot_evaluate.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/bot_rules.hpp"
#include "engine/trailing_exit.hpp"
#include "engine/us_proximity.hpp"
#include "market/feeds/feed_json_parse.hpp"

#include <functional>
#include <utility>

using namespace m4b;
using core::Action;
using core::TierStatus;
using feeds::FeedJson;

namespace {

constexpr std::int64_t kNs = 1'000'000;  // ms -> ns

engine::CreateBotRequest req(const std::string& sym, const char* budget, const char* ref_high, std::vector<std::int64_t> drops) {
    engine::CreateBotRequest r;
    r.symbol = sym;
    r.budget_usd = money(budget);
    r.reference_high = px(ref_high);
    r.buy_drops_pct.clear();
    for (const auto d : drops) r.buy_drops_pct.push_back(Ratio::from_units(d));
    return r;
}

// Every non-trigger-grade variant of an otherwise RTH-ready US stream print.
std::vector<std::pair<std::string, feeds::Quote>> untrusted_variants(const std::string& sym, const char* price) {
    std::vector<std::pair<std::string, feeds::Quote>> out;
    auto pre = live_quote(sym, price, core::Market::US, false);
    pre.extended_session = feeds::ExtendedSession::Pre;  // pre-market print
    out.emplace_back("pre-market", pre);
    auto post = live_quote(sym, price, core::Market::US, false);
    post.extended_session = feeds::ExtendedSession::Post;  // after-hours / overnight print
    out.emplace_back("post / overnight", post);
    auto not_open = live_quote(sym, price, core::Market::US, false);  // RTH clock, today's open not seen
    out.emplace_back("rth_session_ready=false", not_open);
    auto stale = live_quote(sym, price, core::Market::US);
    stale.is_stale = true;
    out.emplace_back("stale", stale);
    auto halted = live_quote(sym, price, core::Market::US);
    halted.is_halted = true;
    out.emplace_back("halted", halted);
    auto sim = live_quote(sym, price, core::Market::US);
    sim.is_simtrade = true;
    out.emplace_back("simtrade", sim);
    auto unknown = live_quote(sym, price, core::Market::US);
    unknown.origin = feeds::QuoteOrigin::Unknown;  // an unverified producer
    out.emplace_back("unknown origin", unknown);
    auto synth = live_quote(sym, price, core::Market::US);
    synth.origin = feeds::QuoteOrigin::Synthetic;
    out.emplace_back("synthetic origin", synth);
    return out;
}

FeedJson snap(std::initializer_list<std::pair<const char*, FeedJson>> kv) {
    FeedJson j = FeedJson::object();
    for (const auto& [k, v] : kv) j[k] = v;
    return j;
}

}  // namespace

TEST_SUITE("m4_audit_fix2.us") {
    TEST_CASE("P1-14: a default-constructed Quote fails safe and only real exchange origins are trigger-grade") {
        const feeds::Quote d{};
        CHECK(d.origin == feeds::QuoteOrigin::Unknown);
        CHECK_FALSE(d.rth_session_ready);
        CHECK_FALSE(d.is_simtrade);
        CHECK_FALSE(feeds::quote_trigger_grade(d));
        feeds::Quote priced{};
        priced.price = px("100");
        priced.source = feeds::QuoteSource::ShioajiUs;
        priced.rth_session_ready = true;
        CHECK_FALSE(feeds::quote_trigger_grade(priced));  // Unknown origin: never
        CHECK(feeds::origin_trigger_grade(feeds::QuoteOrigin::StreamTick));
        CHECK(feeds::origin_trigger_grade(feeds::QuoteOrigin::Snapshot));
        CHECK_FALSE(feeds::origin_trigger_grade(feeds::QuoteOrigin::Unknown));
        CHECK_FALSE(feeds::origin_trigger_grade(feeds::QuoteOrigin::PaperSim));
        CHECK_FALSE(feeds::origin_trigger_grade(feeds::QuoteOrigin::Synthetic));
        CHECK(feeds::to_string(feeds::QuoteOrigin::Snapshot) == "snapshot");

        Env e(core::BrokerType::ShioajiLive, ny("2026-12-08", 11), false);
        const auto sess = e.ctx->session();
        REQUIRE(sess.is_rth);
        CHECK_FALSE(engine::us_rth_trigger_ok(*e.ctx, priced, sess));  // a default-origin quote never triggers a live bot
        CHECK_FALSE(engine::us_trigger_grade(*e.ctx, priced, sess));
        auto good = live_quote("SMH", "100", core::Market::US);
        good.ts_utc_ms = e.clock.now_utc_ms();
        CHECK(feeds::quote_trigger_grade(good));
        CHECK(engine::us_trigger_grade(*e.ctx, good, sess));
        auto snap_q = good;
        snap_q.origin = feeds::QuoteOrigin::Snapshot;  // a fresh verified RTH snapshot stays trigger-grade
        CHECK(engine::us_trigger_grade(*e.ctx, snap_q, sess));
        for (const auto& [name, q] : untrusted_variants("SMH", "100")) {
            INFO(name);
            CHECK_FALSE(engine::us_rth_trigger_ok(*e.ctx, q, sess));
            CHECK_FALSE(engine::us_trigger_grade(*e.ctx, q, sess));
        }
        // the market-data producers set their flags explicitly (paper parity: placeholder / override stay RTH-ready)
        const auto fb = feeds::fallback_quote(core::Market::US, "SMH", ny("2026-12-08", 11));
        CHECK(fb.origin == feeds::QuoteOrigin::Synthetic);
        CHECK(fb.rth_session_ready);
        CHECK_FALSE(feeds::quote_trigger_grade(fb));
        Env paper(core::BrokerType::Paper, ny("2026-12-08", 11), true);
        paper.md->set_override("SMH", px("101"));
        const auto pq = paper.broker->get_quote("SMH");
        CHECK(pq.origin == feeds::QuoteOrigin::PaperSim);
        CHECK(pq.rth_session_ready);
        CHECK(engine::us_trigger_grade(*paper.ctx, pq, paper.ctx->session()));  // paper: unchanged (not gated)
    }

    TEST_CASE("P1-13: untrusted US prints never move Armed -> Exiting (direct drive + a pre-market evaluate)") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-08", 8), false);
        const auto bot = holding_bot(e, "SMH", 30, "100", "120");  // stop line = 120 x 0.91 = 109.2
        // 08:00 ET pre-market: evaluate_bot's broad gate passes a non-RTH print, the exit machine must still hold
        {
            const std::lock_guard<std::mutex> lock(e.mock->mu);
            auto q = live_quote("SMH", "108", core::Market::US, false);
            q.extended_session = feeds::ExtendedSession::Pre;
            e.mock->full_quotes["SMH"] = q;
        }
        auto evs = engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK_FALSE(has_event(evs, "trailing_exit_started"));
        CHECK(e.ledger->get_bot(bot.id)->tp_tiers[2].status == TierStatus::Armed);
        CHECK(e.mock->place_calls == 0);
        e.clock.set_utc_ms(ny("2026-12-08", 11));
        for (const auto& [name, q] : untrusted_variants("SMH", "108")) {
            INFO(name);
            // even a caller that (wrongly) passes rth_ready = true cannot move the state machine
            CHECK(engine::drive_trailing_exit(*e.ctx, *e.gw, bot.id, q, e.ctx->session(), q.price, true).empty());
            const auto armed = *e.ledger->get_bot(bot.id);
            CHECK(armed.tp_tiers[2].status == TierStatus::Armed);
            CHECK_FALSE(armed.tp_tiers[2].exit_active);
            CHECK(e.mock->place_calls == 0);
        }
        // the regular session with a real RTH stream print still triggers the exit
        set_quote(e, "SMH", "108");
        evs = engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        CHECK(has_event(evs, "trailing_exit_started"));
        const auto b = *e.ledger->get_bot(bot.id);
        CHECK(b.tp_tiers[2].status == TierStatus::Exiting);
        CHECK(b.tp_tiers[2].exit_active);
        REQUIRE(e.mock->placed.size() == 1);
        CHECK(e.mock->placed[0].action == Action::Sell);
    }

    TEST_CASE("P1-13: untrusted US prints never revert Exiting -> Armed nor cancel the working exit order") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-08", 11), false);
        const auto bot = holding_bot(e, "SMH", 30, "100", "120");
        set_quote(e, "SMH", "108");
        REQUIRE(has_event(engine::evaluate_bot(*e.ctx, *e.gw, bot.id), "trailing_exit_started"));
        REQUIRE(e.mock->placed.size() == 1);
        const std::string exit_id = "MOCK-" + std::to_string(e.mock->place_calls);
        // the broker would confirm a cancel at once: only the trigger gate can keep the exit order alive
        e.mock->set_status(exit_id, broker::TradeStatus::Cancelled, 30, 0, std::nullopt, "SMH", Action::Sell);
        for (const auto& [name, q] : untrusted_variants("SMH", "115")) {  // 115 > stop 109.2: a "rebound"
            INFO(name);
            const auto evs = engine::drive_trailing_exit(*e.ctx, *e.gw, bot.id, q, e.ctx->session(), q.price, true);
            CHECK(evs.empty());
            CHECK(e.mock->cancel_calls == 0);
            const auto b = *e.ledger->get_bot(bot.id);
            CHECK(b.tp_tiers[2].status == TierStatus::Exiting);
            CHECK(b.tp_tiers[2].exit_active);
            const auto open = e.ledger->list_open_orders();
            REQUIRE(open.size() == 1);
            CHECK(open[0].status == core::OrderStatus::Submitted);
            CHECK(e.mock->placed.size() == 1);  // nor a chase
        }
        // 16:30 ET: an after-hours rebound print through evaluate_bot (its broad non-RTH gate passes): still exiting
        e.clock.set_utc_ms(ny("2026-12-08", 16, 30));
        {
            const std::lock_guard<std::mutex> lock(e.mock->mu);
            auto q = live_quote("SMH", "115", core::Market::US, false);
            q.extended_session = feeds::ExtendedSession::Post;
            e.mock->full_quotes["SMH"] = q;
        }
        CHECK_FALSE(has_event(engine::evaluate_bot(*e.ctx, *e.gw, bot.id), "trailing_exit_reverted"));
        CHECK(e.ledger->get_bot(bot.id)->tp_tiers[2].status == TierStatus::Exiting);
        CHECK(e.mock->cancel_calls == 0);
        // the next regular session: a real RTH rebound reverts as before
        e.clock.set_utc_ms(ny("2026-12-09", 11));
        set_quote(e, "SMH", "115");
        const auto evs = engine::drive_trailing_exit(*e.ctx, *e.gw, bot.id,
                                                     live_quote("SMH", "115", core::Market::US, true, e.clock.now_utc_ms()),
                                                     e.ctx->session(), px("115"), true);
        CHECK(has_event(evs, "trailing_exit_reverted"));
        const auto b = *e.ledger->get_bot(bot.id);
        CHECK(b.tp_tiers[2].status == TierStatus::Armed);
        CHECK_FALSE(b.tp_tiers[2].exit_active);
        CHECK(e.ledger->list_open_orders().empty());
    }

    TEST_CASE("P1-13: paper accounts keep the pre-fix trailing behaviour (not gated)") {
        Env e(core::BrokerType::Paper, ny("2026-12-08", 11), true);
        e.md->set_override("SMH", px("108"));
        const auto bot = holding_bot(e, "SMH", 30, "100", "120");
        feeds::Quote q{};  // Unknown origin, rth_session_ready false: the paper path ignores both (parity)
        q.symbol = "SMH";
        q.price = px("108");
        const auto evs = engine::drive_trailing_exit(*e.ctx, *e.gw, bot.id, q, e.ctx->session(), q.price, true);
        CHECK(has_event(evs, "trailing_exit_started"));
    }

    TEST_CASE("P1-13: an untrusted print never withdraws / moves a live staged proximity buy; a trusted one still does") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-08", 11), false);
        e.set_cash(money("20000"));
        set_quote(e, "SMH", "100");
        const auto bot = engine::create_bot(*e.ctx, *e.gw, req("SMH", "3000", "120", {5, 10, 20})).bot;
        REQUIRE(bot.tranches[0].trigger_price == px("95"));
        set_quote(e, "SMH", "95.5");
        auto evs = engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
        REQUIRE(has_event(evs, "order_staged"));
        REQUIRE(e.mock->place_calls == 1);
        const auto staged = engine::live_stage_orders(*e.ctx, *e.ledger->get_bot(bot.id), storage::LegType::Tranche, 1);
        REQUIRE(staged.size() == 1);
        const auto sync0 = e.mock->sync_calls;
        for (const auto& price : {"99", "94"}) {  // far above the withdraw band / below the trigger
            for (const auto& [name, q] : untrusted_variants("SMH", price)) {
                INFO(name << " @ " << price);
                evs = engine::evaluate_us_buys(*e.ctx, *e.gw, bot.id, q, e.ctx->session(), q.price, false);
                CHECK_FALSE(has_event(evs, "order_withdrawn"));
                CHECK(e.mock->cancel_calls == 0);
                CHECK(e.mock->sync_calls == sync0);
                CHECK(e.mock->place_calls == 1);
                CHECK(engine::live_stage_orders(*e.ctx, *e.ledger->get_bot(bot.id), storage::LegType::Tranche, 1).size() == 1);
            }
        }
        // a trusted RTH print 3.68 % above the trigger: the staged order is cancelled as before (withdrawn once the broker
        // confirms the cancel)
        (void)engine::evaluate_us_buys(*e.ctx, *e.gw, bot.id,
                                       live_quote("SMH", "98.5", core::Market::US, true, e.clock.now_utc_ms()),
                                       e.ctx->session(), px("98.5"), false);
        CHECK(e.mock->cancel_calls == 1);
        const auto open = e.ledger->list_open_orders();
        REQUIRE(open.size() == 1);
        CHECK(open[0].status == core::OrderStatus::CancelPending);
    }

    TEST_CASE("P1-14: US snapshot flags - session, open > 0, valid ts, <= 60 s freshness, halt") {
        const std::int64_t now = ny("2026-12-08", 11);
        const auto fresh = [&](std::int64_t age_ms) { return FeedJson((now - age_ms) * kNs); };
        // fresh regular-session snapshot: RTH-ready, not stale
        auto f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "99"}, {"session", "Regular"}, {"ts", fresh(5'000)}}), now);
        CHECK(f.ts_valid);
        CHECK(f.ts_utc_ms == now - 5'000);
        CHECK_FALSE(f.is_stale);
        CHECK(f.rth_session_ready);
        CHECK_FALSE(f.is_halted);
        // missing session (UsTradingSession.Unknown / absent): rely on open > 0
        f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "99"}, {"ts", fresh(0)}}), now);
        CHECK(f.rth_session_ready);
        // extended sessions are never RTH-ready (raw SDK enum values, any case, or the object form)
        for (const char* s : {"PreMarket", "AfterHours", "Overnight", "post", "PRE"}) {
            INFO(s);
            f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "99"}, {"session", s}, {"ts", fresh(0)}}), now);
            CHECK(f.extended);
            CHECK_FALSE(f.rth_session_ready);
        }
        f = broker::us_snapshot_flags(
            snap({{"close", "100"}, {"open", "99"}, {"session", snap({{"value", "Regular"}, {"is_extended_hours", true}})}, {"ts", fresh(0)}}), now);
        CHECK_FALSE(f.rth_session_ready);
        f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "99"}, {"is_extended_hours", true}, {"ts", fresh(0)}}), now);
        CHECK_FALSE(f.rth_session_ready);
        // open <= 0 or missing: no verified regular open
        f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "0"}, {"session", "Regular"}, {"ts", fresh(0)}}), now);
        CHECK_FALSE(f.rth_session_ready);
        f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "-1"}, {"ts", fresh(0)}}), now);
        CHECK_FALSE(f.rth_session_ready);
        f = broker::us_snapshot_flags(snap({{"close", "100"}, {"session", "Regular"}, {"ts", fresh(0)}}), now);
        CHECK_FALSE(f.rth_session_ready);
        // ts: missing / unparseable / zero -> stale AND ts_utc_ms == 0 (never fabricated now!) + not RTH-ready
        f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "99"}}), now);
        CHECK_FALSE(f.ts_valid);
        CHECK(f.is_stale);
        CHECK(f.ts_utc_ms == 0);
        CHECK_FALSE(f.rth_session_ready);
        f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "99"}, {"ts", "garbage"}}), now);
        CHECK(f.is_stale);
        f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "99"}, {"ts", 0}}), now);
        CHECK(f.is_stale);
        f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "99"}, {"ts", fresh(61'000)}}), now);
        CHECK(f.ts_valid);
        CHECK(f.is_stale);
        f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "99"}, {"ts", fresh(60'000)}}), now);
        CHECK_FALSE(f.is_stale);
        f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "99"}, {"ts", fresh(-61'000)}}), now);
        CHECK(f.is_stale);  // > 60 s in the future (clock skew): not trusted either
        f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "99"}, {"ts", FeedJson(now - 3'000)}}), now);
        CHECK(f.ts_utc_ms == now - 3'000);  // ms epoch
        CHECK_FALSE(f.is_stale);
        f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "99"}, {"ts", FeedJson((now - 2'000) / 1000)}}), now);
        CHECK(f.ts_utc_ms == now - 2'000);  // s epoch
        CHECK_FALSE(f.is_stale);
        f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "99"}, {"ts", core::format_iso_utc(now - 1'000)}}), now);
        CHECK(f.ts_valid);
        CHECK_FALSE(f.is_stale);
        // tradable_status 2 / 3 -> halted
        f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "99"}, {"ts", fresh(0)}, {"tradable_status", 2}}), now);
        CHECK(f.is_halted);
        f = broker::us_snapshot_flags(snap({{"close", "100"}, {"open", "99"}, {"ts", fresh(0)}, {"tradable_status", 3}}), now);
        CHECK(f.is_halted);
    }

    TEST_CASE("P1-14: ShioajiUSBroker snapshots (real fake sidecar): Snapshot origin, 61 s old is stale, cache hits age") {
        m3test::MockHttp http;
        core::SystemClock sys;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        broker::SessionPool pool;
        auto sup = std::make_shared<broker::SidecarSupervisor>(m3test::sim_supervisor(300), sys);
        const auto hello = sup->start();
        REQUIRE_MESSAGE(hello.has_value(), (hello ? std::string() : hello.error()));
        const auto configure = [&](std::int64_t ts_ns) {
            FeedJson cfg = FeedJson::object();
            cfg["us_snapshot_ts_ns"] = ts_ns;
            REQUIRE(sup->call("fake.configure", std::move(cfg)).has_value());
        };
        const std::int64_t t0 = ny("2026-12-08", 11);  // Tuesday, regular session
        core::ManualClock mclock(t0, 5'000'000);
        feeds::MarketDataProvider md{feeds::MdpOptions{core::Market::US, 60'000, true, false}, http, mclock, cal};
        broker::ShioajiCredentials creds{"FAKE-KEY", "FAKE-SECRET", "", "", "", true};
        broker::ShioajiUSBroker us(broker::ShioajiDeps{sup, md, board, mclock, cal, pool}, creds);
        REQUIRE(us.connect().connected);
        // 61 s old snapshot: served for display, stale -> never trigger-grade
        configure((t0 - 61'000) * kNs);
        auto q = us.get_quote("AAPL");
        CHECK(q.origin == feeds::QuoteOrigin::Snapshot);
        CHECK(q.is_stale);
        CHECK(q.rth_session_ready);  // open > 0 and no extended session
        CHECK_FALSE(feeds::quote_trigger_grade(q));
        // a fresh RTH snapshot (50 s old) is trigger-grade ...
        mclock.advance_ms(20'000);  // past the 15 s unsubscribed TTL: a new snapshot call
        configure((mclock.now_utc_ms() - 50'000) * kNs);
        q = us.get_quote("AAPL");
        CHECK_FALSE(q.is_stale);
        CHECK(feeds::quote_trigger_grade(q));
        const auto calls = us.quota_stats().snapshot_requests;
        // ... but the same cached snapshot served 11 s later is 61 s old: stale on the cache hit (no new call)
        mclock.advance_ms(11'000);
        q = us.get_quote("AAPL");
        CHECK(us.quota_stats().snapshot_requests == calls);
        CHECK(q.is_stale);
        CHECK_FALSE(feeds::quote_trigger_grade(q));
    }
}
