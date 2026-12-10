// M5 eval_mode = event (part 1): QuoteBoard listeners (accepted updates only, no board lock held, drained removal),
// then the coalescing EventDispatcher end to end on a real AccountManager with a 60 s poll interval - instant touch
// BUY + TP1 (paper US, priced by the fresh tape), instant TW trailing exit, a 10,000-tick 4-thread burst (coalesced,
// ONE order, exact fill accounting, zero backlog), unwatched-symbol filtering + custom-ETF constituent fan-in (2330),
// rejected updates never dispatched, and the watcher index following every bot / compensation mutation.
// Part 2 (kill preemption, out-of-order fills, sidecar drill, AppServer + CLI): test_m5_event_live.cpp.
#include "m5_support.hpp"

#include "engine/comp_queue.hpp"
#include "engine/etf/etf_crud.hpp"

#include <atomic>
#include <stdexcept>
#include <thread>

using namespace m5;
namespace etf = gt::engine::etf;

namespace {

bool snapshot_bot(engine::AccountActor& a, const std::string& id, const std::function<bool(const storage::BotConfig&)>& pred) {
    const auto snap = a.snapshot();
    for (const auto& b : snap->bots) {
        if (b.id == id) return pred(b);
    }
    return false;
}

std::vector<broker::BrokerOrderRequest> placed_of(MockBroker* m) {
    const std::lock_guard<std::mutex> lock(m->mu);
    return m->placed;
}

}  // namespace

TEST_SUITE("m5.board") {
    TEST_CASE("listeners fire only for ACCEPTED ticks / books: simtrade, missing simtrade, out-of-order, snapshots never") {
        market::QuoteBoard board;
        std::atomic<int> calls{0};
        std::atomic<int> odd_calls{0};
        const auto id = board.add_listener([&](const core::Symbol&, core::OrderLot lot) {
            calls.fetch_add(1);
            if (lot == core::OrderLot::IntradayOdd) odd_calls.fetch_add(1);
        });
        CHECK(id != 0);
        CHECK(board.listener_count() == 1);
        CHECK(board.add_listener({}) == 0);  // an empty function is ignored
        const std::int64_t ts = 1'000'000;
        CHECK(push_tick(board, "SMH", "100", ts));
        CHECK(calls.load() == 1);
        CHECK_FALSE(push_tick(board, "SMH", "101", ts + 1, true));          // simtrade (pre-open trial match)
        CHECK_FALSE(push_tick(board, "SMH", "101", ts + 1, std::nullopt));  // simtrade flag missing
        CHECK_FALSE(push_tick(board, "SMH", "101", ts - 1));                // older than the slot
        CHECK(board.apply_snapshot(core::Symbol("SMH"), core::OrderLot::Common, px("102"), ts + 5));  // a poll, not a trade
        CHECK(calls.load() == 1);
        CHECK(board.apply_bidask(core::Symbol("SMH"), core::OrderLot::Common, book_update("99.9", "100.1", ts)));
        CHECK(calls.load() == 2);
        CHECK_FALSE(board.apply_bidask(core::Symbol("SMH"), core::OrderLot::Common, book_update("99", "101", ts + 1, true)));
        CHECK_FALSE(board.apply_bidask(core::Symbol("SMH"), core::OrderLot::Common, book_update("99", "101", ts + 1, std::nullopt)));
        CHECK_FALSE(board.apply_bidask(core::Symbol("SMH"), core::OrderLot::Common, book_update("99", "101", ts - 1)));
        CHECK(calls.load() == 2);
        CHECK(push_tick(board, "2330", "1000", ts, false, core::OrderLot::IntradayOdd));
        CHECK(calls.load() == 3);
        CHECK(odd_calls.load() == 1);
        CHECK(board.notifications() == 3);
        CHECK(board.rejected_simtrade() == 2);
        CHECK(board.rejected_missing_simtrade() == 2);
        CHECK(board.rejected_out_of_order() == 2);
        board.remove_listener(id);
        CHECK(board.listener_count() == 0);
        CHECK(push_tick(board, "SMH", "103", ts + 10));
        CHECK(calls.load() == 3);
        board.remove_listener(id);  // unknown / repeated ids are ignored
        board.remove_listener(0);
    }

    TEST_CASE("no board lock is held during callbacks; a throwing listener never breaks the feed; removal drains") {
        market::QuoteBoard board;
        const std::int64_t ts = 2'000'000;
        // re-entrancy: writing the SAME slot from inside the callback deadlocks if Slot::writer / map_mutex_ were held
        std::atomic<int> reentered{0};
        const auto reenter = board.add_listener([&](const core::Symbol& s, core::OrderLot) {
            if (s.value() == "QQQ" && reentered.fetch_add(1) == 0) {
                (void)board.snapshot(s, core::OrderLot::Common);
                (void)push_tick(board, "QQQ", "501", ts + 1);
            }
        });
        const auto thrower = board.add_listener([](const core::Symbol&, core::OrderLot) { throw std::runtime_error("listener bug"); });
        std::atomic<int> after_throw{0};
        const auto counter = board.add_listener([&](const core::Symbol&, core::OrderLot) { after_throw.fetch_add(1); });
        CHECK(push_tick(board, "QQQ", "500", ts));
        CHECK(reentered.load() == 2);    // the nested accepted update notified again: no lock held, no deadlock
        CHECK(after_throw.load() == 2);  // the throwing listener never stopped the next one
        CHECK(board.snapshot(core::Symbol("QQQ"), core::OrderLot::Common)->last == px("501"));
        board.remove_listener(reenter);
        board.remove_listener(thrower);
        board.remove_listener(counter);
        // drain: remove_listener returns only after an invocation running on another thread finished
        std::atomic<bool> entered{false};
        std::atomic<bool> finished{false};
        const auto slow = board.add_listener([&](const core::Symbol& s, core::OrderLot) {
            if (s.value() != "SLOW") return;
            entered = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            finished = true;
        });
        std::thread feed([&] { (void)push_tick(board, "SLOW", "1", ts); });
        REQUIRE(eventually([&] { return entered.load(); }, 5'000));
        board.remove_listener(slow);
        CHECK(finished.load());
        feed.join();
        // self-removal from inside the callback never deadlocks and silences the listener for good
        std::atomic<int> self_calls{0};
        std::atomic<std::uint64_t> self_id{0};
        self_id = board.add_listener([&](const core::Symbol&, core::OrderLot) {
            self_calls.fetch_add(1);
            board.remove_listener(self_id.load());
        });
        CHECK(push_tick(board, "SELF", "1", ts));
        CHECK(push_tick(board, "SELF", "2", ts + 1));
        CHECK(self_calls.load() == 1);
        CHECK(board.listener_count() == 0);
        {
            market::QuoteBoard::ListenerGuard g(board, [](const core::Symbol&, core::OrderLot) {});
            CHECK(board.listener_count() == 1);
            market::QuoteBoard::ListenerGuard moved = std::move(g);
            CHECK(moved.id() != 0);
            CHECK(board.listener_count() == 1);
        }
        CHECK(board.listener_count() == 0);  // the guard removed it
    }
}

TEST_SUITE("m5.event") {
    TEST_CASE("instant touch (paper US, 60 s poll): a tick below T1 buys at once, a tick at TP1 takes profit at once") {
        EventRig rig(ny("2026-12-07", 11), {BrokerType::Paper, BrokerType::ShioajiLive});
        rig.mgr->start();
        REQUIRE(push_tick(rig.board, "SMH", "100", rig.now()));  // the tape before any listener exists
        rig.set_cash(BrokerType::Paper, "10000");
        const auto bot = rig.make_bot(BrokerType::Paper, "SMH", "3000", "120");
        REQUIRE(bot.tranches.size() == 3);
        CHECK(bot.tranches[0].trigger_price == px("95"));
        const auto w = rig.actor(BrokerType::Paper).watchers();
        REQUIRE(w != nullptr);
        CHECK(w->reasons("SMH") == engine::kWatchBot);
        rig.start_monitor(60'000);
        REQUIRE(rig.wait_first_poll(BrokerType::Paper));
        const auto polls = rig.poll_cycles(BrokerType::Paper);
        CHECK(rig.orders(BrokerType::Paper).empty());  // 100 is above T1: the poll did nothing
        auto t0 = SteadyClock::now();
        REQUIRE(push_tick(rig.board, "SMH", "94.9", rig.now()));
        REQUIRE(eventually([&] { return snapshot_bot(rig.actor(BrokerType::Paper), bot.id, [](const auto& b) { return b.total_shares.is_positive(); }); },
                           10'000));
        MESSAGE("tick -> touch BUY filled -> snapshot republished: " << micros_since(t0) << " us");
        CHECK(rig.poll_cycles(BrokerType::Paper) == polls);  // the 60 s poll never ran: the quote push alone traded
        const auto b1 = *rig.bot(BrokerType::Paper, bot.id);
        CHECK(b1.tranches[0].status == core::TrancheStatus::Filled);
        CHECK(b1.tranches[0].fill_price == std::optional<Px>(px("94.9")));  // filled at the fresh tape price
        CHECK(b1.tranches[1].status == core::TrancheStatus::Waiting);
        REQUIRE(b1.tp_tiers[0].target_price.has_value());
        const Px tp1 = *b1.tp_tiers[0].target_price;
        CHECK(tp1 > px("94.9"));
        t0 = SteadyClock::now();
        REQUIRE(push_tick(rig.board, "SMH", tp1, rig.now()));
        REQUIRE(eventually([&] { return snapshot_bot(rig.actor(BrokerType::Paper), bot.id, [](const auto& b) { return b.tp_tiers[0].filled_shares.is_positive(); }); },
                           10'000));
        MESSAGE("tick -> TP1 take-profit SELL filled: " << micros_since(t0) << " us");
        CHECK(rig.poll_cycles(BrokerType::Paper) == polls);
        const auto orders = rig.orders(BrokerType::Paper);
        REQUIRE(orders.size() == 2);
        int buys = 0;
        int sells = 0;
        for (const auto& o : orders) {
            CHECK(o.status == core::OrderStatus::Filled);
            (o.action == core::Action::Buy ? buys : sells) += 1;
        }
        CHECK(buys == 1);
        CHECK(sells == 1);
        const auto st = rig.events().stats(BrokerType::Paper);
        CHECK(st.batches_dispatched >= 2);
        CHECK(st.symbols_evaluated >= 2);
        CHECK(st.evaluation_errors == 0);
        CHECK(rig.events().stats(BrokerType::ShioajiLive).batches_dispatched == 0);  // nothing watched there
    }

    TEST_CASE("instant trailing exit (TW live, 60 s poll): a tick below the stop line starts the protective exit at once") {
        EventRig rig(tpe("2026-12-08", 10), {BrokerType::PaperTw, BrokerType::ShioajiTwLive});
        rig.mgr->start();
        REQUIRE(push_tick(rig.board, "2317", "115", rig.now()));
        const std::string id = rig.on(BrokerType::ShioajiTwLive, [](engine::EngineContext& ctx, engine::OrderGateway&) {
            const auto b = ctx.db().save_bot(holding_bot_config(BrokerType::ShioajiTwLive, "2317", 2000, "100", "120"), ctx.now_iso());
            ctx.touch();  // a bot mutation: the actor republishes the watcher index after this command
            return b.id;
        });
        CHECK(rig.actor(BrokerType::ShioajiTwLive).watchers()->reasons("2317") == engine::kWatchBot);
        rig.start_monitor(60'000);
        REQUIRE(rig.wait_first_poll(BrokerType::ShioajiTwLive));
        const auto polls = rig.poll_cycles(BrokerType::ShioajiTwLive);
        MockBroker* mock = rig.mocks[BrokerType::ShioajiTwLive];
        CHECK(placed_of(mock).empty());  // 115 is above the 109.2 stop line (120 x 0.91)
        const auto t0 = SteadyClock::now();
        REQUIRE(push_tick(rig.board, "2317", "108", rig.now()));
        REQUIRE(eventually([&] { return !placed_of(mock).empty(); }, 10'000));
        MESSAGE("tick -> trailing-exit SELL at the broker: " << micros_since(t0) << " us");
        CHECK(rig.poll_cycles(BrokerType::ShioajiTwLive) == polls);
        const auto p = placed_of(mock);
        REQUIRE(p.size() == 1);
        CHECK(p[0].action == core::Action::Sell);
        CHECK(p[0].quantity == Shares::of(2000));
        CHECK(p[0].limit_or_zero() == px("107"));  // 108 x 0.995 snapped down to the 0.5 tick
        const auto b = *rig.bot(BrokerType::ShioajiTwLive, id);
        CHECK(b.tp_tiers[2].exit_active);
        CHECK(b.tp_tiers[2].status == core::TierStatus::Exiting);
    }

    TEST_CASE("10,000-tick burst from 4 producer threads: coalesced, exactly ONE order, exact fill accounting, zero backlog") {
        EventRig rig(ny("2026-12-07", 11), {BrokerType::Paper, BrokerType::ShioajiLive});
        rig.mgr->start();
        MockBroker* mock = rig.mocks[BrokerType::ShioajiLive];
        REQUIRE(push_tick(rig.board, "SMH", "100", rig.now()));
        rig.set_cash(BrokerType::ShioajiLive, "20000");
        const auto bot = rig.make_bot(BrokerType::ShioajiLive, "SMH", "3000", "120");
        REQUIRE(bot.tranches[0].trigger_price == px("95"));
        const Shares planned = bot.tranches[0].planned_shares;
        REQUIRE(planned.is_positive());
        {
            const std::lock_guard<std::mutex> lock(mock->mu);
            mock->results.push_back(result(broker::OrderOutcome::Filled, "MOCK-BURST-1", "filled", broker::BrokerErrorCode::None, px("94.9")));
        }
        const auto cash = [&rig] {
            return rig.on(BrokerType::ShioajiLive, [](engine::EngineContext& ctx, engine::OrderGateway&) { return ctx.pools().broker_cash_usd; });
        };
        const Money cash0 = cash();
        rig.start_monitor(60'000);
        REQUIRE(rig.wait_first_poll(BrokerType::ShioajiLive));
        const auto polls = rig.poll_cycles(BrokerType::ShioajiLive);
        const auto s0 = rig.events().stats(BrokerType::ShioajiLive);
        const std::int64_t ts = rig.now();
        std::atomic<int> accepted{0};
        std::vector<std::thread> producers;
        const auto t0 = SteadyClock::now();
        for (int p = 0; p < 4; ++p) {
            producers.emplace_back([&rig, &accepted, ts, p] {
                for (int i = 0; i < 2'500; ++i) {
                    // every price is below T1 (95) and above T2 (90): one tranche may fire, once
                    if (push_tick(rig.board, "SMH", (i + p) % 2 == 0 ? "94.5" : "94.9", ts)) accepted.fetch_add(1);
                }
            });
        }
        for (auto& t : producers) t.join();
        const auto burst_us = micros_since(t0);
        rig.flush(BrokerType::ShioajiLive);  // every drain posted by the burst has run
        const auto s1 = rig.events().stats(BrokerType::ShioajiLive);
        const auto received = s1.ticks_received - s0.ticks_received;
        const auto coalesced = s1.ticks_coalesced - s0.ticks_coalesced;
        const auto batches = s1.batches_dispatched - s0.batches_dispatched;
        const auto evaluated = s1.symbols_evaluated - s0.symbols_evaluated;
        MESSAGE("10,000 ticks in " << burst_us << " us: received " << received << ", coalesced " << coalesced << ", drains "
                                   << batches << ", evaluations " << evaluated);
        CHECK(accepted.load() == 10'000);
        CHECK(received == 10'000);
        CHECK(coalesced > 9'000);
        CHECK(batches + coalesced == 10'000);  // each tick either posted the one drain or joined the pending one
        CHECK(s1.ticks_filtered == s0.ticks_filtered);
        CHECK(s1.drains_run - s0.drains_run == batches);  // zero backlog: every posted drain ran
        CHECK(rig.events().backlog() == 0);
        CHECK(evaluated <= batches);
        CHECK(s1.evaluation_errors == 0);
        CHECK(rig.poll_cycles(BrokerType::ShioajiLive) == polls);
        // zero duplicate orders: exactly one BUY reached the broker, settled exactly once
        const auto p = placed_of(mock);
        REQUIRE(p.size() == 1);
        CHECK(p[0].action == core::Action::Buy);
        CHECK(p[0].quantity == planned);
        const auto orders = rig.orders(BrokerType::ShioajiLive);
        REQUIRE(orders.size() == 1);
        const auto& o = orders.front();
        CHECK(o.status == core::OrderStatus::Filled);
        CHECK(o.filled_quantity == planned);
        CHECK(o.fill_price == std::optional<Px>(px("94.9")));
        const auto fills = rig.on(BrokerType::ShioajiLive, [&o](engine::EngineContext& ctx, engine::OrderGateway&) { return ctx.db().list_order_fills(o.id); });
        CHECK(fills.size() == 1);
        const auto b1 = *rig.bot(BrokerType::ShioajiLive, bot.id);
        CHECK(b1.total_shares == planned);
        CHECK(b1.tranches[0].status == core::TrancheStatus::Filled);
        CHECK(b1.tranches[1].status == core::TrancheStatus::Waiting);
        CHECK(cash0 - cash() == o.notional_usd + o.fee_usd);  // exact cash accounting of the single fill
    }

    TEST_CASE("watcher filter: 2,000 unwatched ticks never reach a strand; a 2330 tick wakes the custom-ETF bot (fan-in)") {
        EventRig rig(tpe("2026-12-08", 10), {BrokerType::PaperTw, BrokerType::ShioajiTwLive});
        rig.mgr->start();
        rig.mgr->switch_account(BrokerType::PaperTw, false);  // a paper account trades only in the foreground
        REQUIRE(push_tick(rig.board, "2330", "1000", rig.now()));
        REQUIRE(push_tick(rig.board, "2454", "500", rig.now()));
        rig.set_cash(BrokerType::PaperTw, "5000000");
        const std::string etf_id = rig.on(BrokerType::PaperTw, [](engine::EngineContext& ctx, engine::OrderGateway&) {
            etf::CreateEtfRequest r;
            r.ticker = "TW-AI";
            r.name = "台灣 AI 雙雄";
            r.constituents = {{"2330", ratio("50"), "", ""}, {"2454", ratio("50"), "", ""}};
            return etf::create_custom_etf(ctx, r)["id"].get<std::string>();
        });
        const auto ebot = rig.on(BrokerType::PaperTw, [&etf_id](engine::EngineContext& ctx, engine::OrderGateway& gw) {
            engine::CreateBotRequest r;
            r.custom_etf_id = etf_id;
            r.budget_usd = money("2000000");
            r.reference_high = px("100");
            r.buy_drops_pct = {Ratio::from_units(5), Ratio::from_units(10), Ratio::from_units(20)};
            return engine::create_bot(ctx, gw, r).bot;
        });
        REQUIRE(ebot.tranches.size() == 3);
        const Px t1 = ebot.tranches[0].trigger_price;
        CHECK(t1 < px("100"));  // NAV 100 sits above the first line: nothing fires until a constituent drops
        CHECK(t1 > px("93"));
        const auto w = rig.actor(BrokerType::PaperTw).watchers();
        REQUIRE(w != nullptr);
        CHECK(w->reasons("2330") == engine::kWatchEtfBot);
        CHECK(w->reasons("2454") == engine::kWatchEtfBot);
        REQUIRE(w->bots_of("2330") != nullptr);
        CHECK(w->bots_of("2330")->front() == ebot.id);
        CHECK_FALSE(w->watches("TW-AI"));
        rig.start_monitor(60'000);
        REQUIRE(rig.wait_first_poll(BrokerType::PaperTw));
        const auto polls = rig.poll_cycles(BrokerType::PaperTw);
        CHECK(rig.orders(BrokerType::PaperTw).empty());
        const auto s0 = rig.events().stats();
        const char* unwatched[] = {"2317", "0050", "6488", "2412", "AAPL", "TSLA", "NVDA", "SMH"};
        for (int i = 0; i < 2'000; ++i) REQUIRE(push_tick(rig.board, unwatched[i % 8], "100", rig.now()));
        const auto s1 = rig.events().stats();
        CHECK(s1.ticks_received - s0.ticks_received == 4'000);  // 2,000 ticks x 2 accounts
        CHECK(s1.ticks_filtered - s0.ticks_filtered == 4'000);  // every one dropped on the feed thread
        CHECK(s1.batches_dispatched == s0.batches_dispatched);  // ZERO strand dispatches
        CHECK(s1.symbols_evaluated == s0.symbols_evaluated);
        // a constituent tick: NAV = 100 x (0.5 x 860 / 1000 + 0.5 x 500 / 500) = 93 <= T1 -> the basket fires at once
        const auto t0 = SteadyClock::now();
        REQUIRE(push_tick(rig.board, "2330", "860", rig.now()));
        REQUIRE(eventually([&] {
            return snapshot_bot(rig.actor(BrokerType::PaperTw), ebot.id, [](const auto& b) { return b.tranches[0].etf_basket_id.has_value(); });
        }, 15'000));
        MESSAGE("2330 tick -> custom-ETF basket sent: " << micros_since(t0) << " us");
        CHECK(rig.poll_cycles(BrokerType::PaperTw) == polls);
        const auto s2 = rig.events().stats(BrokerType::PaperTw);
        CHECK(s2.batches_dispatched >= 1);
        CHECK(s2.symbols_evaluated >= 1);
        CHECK(s2.evaluation_errors == 0);
        CHECK(rig.events().stats(BrokerType::ShioajiTwLive).batches_dispatched == 0);
        const auto fired = *rig.bot(BrokerType::PaperTw, ebot.id);
        const auto orders = rig.orders(BrokerType::PaperTw);
        REQUIRE(orders.size() >= 2);  // one leg per constituent
        bool saw_2330 = false;
        bool saw_2454 = false;
        for (const auto& o : orders) {
            CHECK(o.action == core::Action::Buy);
            CHECK(o.bot_id == std::optional<std::string>(ebot.id));
            CHECK(o.etf_basket_id == fired.tranches[0].etf_basket_id);
            saw_2330 = saw_2330 || o.symbol == "2330";
            saw_2454 = saw_2454 || o.symbol == "2454";
        }
        CHECK(saw_2330);
        CHECK(saw_2454);
    }

    TEST_CASE("rejected updates (simtrade / missing simtrade / out-of-order) and polled snapshots never reach the dispatcher") {
        EventRig rig(ny("2026-12-07", 11), {BrokerType::Paper, BrokerType::ShioajiLive});
        rig.mgr->start();
        REQUIRE(push_tick(rig.board, "SMH", "100", rig.now()));
        rig.set_cash(BrokerType::Paper, "10000");
        (void)rig.make_bot(BrokerType::Paper, "SMH", "3000", "120");
        rig.start_monitor(60'000);
        REQUIRE(rig.wait_first_poll(BrokerType::Paper));
        const std::int64_t ts = rig.now();
        const auto n0 = rig.board.notifications();
        const auto s0 = rig.events().stats();
        CHECK_FALSE(push_tick(rig.board, "SMH", "90", ts, true));          // 試撮 below every line: would buy
        CHECK_FALSE(push_tick(rig.board, "SMH", "90", ts, std::nullopt));  // missing simtrade flag
        CHECK_FALSE(push_tick(rig.board, "SMH", "90", ts - 1));            // out of order
        CHECK(rig.board.apply_snapshot(core::Symbol("SMH"), core::OrderLot::Common, px("90"), ts));  // a poll: no event
        CHECK_FALSE(rig.board.apply_bidask(core::Symbol("SMH"), core::OrderLot::Common, book_update("89.9", "90.1", ts, true)));
        CHECK_FALSE(rig.board.apply_bidask(core::Symbol("SMH"), core::OrderLot::Common, book_update("89.9", "90.1", ts, std::nullopt)));
        rig.flush(BrokerType::Paper);
        CHECK(rig.board.notifications() == n0);
        const auto s1 = rig.events().stats();
        CHECK(s1.ticks_received == s0.ticks_received);
        CHECK(s1.batches_dispatched == s0.batches_dispatched);
        CHECK(rig.orders(BrokerType::Paper).empty());  // nothing traded on a rejected / polled price
        // positive control: an accepted book update IS an event (evaluated at the unchanged 100 trade price)
        CHECK(rig.board.apply_bidask(core::Symbol("SMH"), core::OrderLot::Common, book_update("99.9", "100.1", ts)));
        rig.flush(BrokerType::Paper);
        CHECK(rig.board.notifications() == n0 + 1);
        CHECK(rig.events().stats(BrokerType::Paper).batches_dispatched == s0.batches_dispatched + 1);
        CHECK(rig.orders(BrokerType::Paper).empty());
        // a stopped dispatcher ignores direct pushes
        rig.mgr->monitor().stop();
        CHECK_FALSE(rig.events().running());
        const auto s2 = rig.events().stats();
        rig.events().on_quote_update(core::Symbol("SMH"), core::OrderLot::Common);
        CHECK(rig.events().stats().ticks_received == s2.ticks_received);
        CHECK(rig.board.listener_count() == 0);
    }

    TEST_CASE("the watcher index follows every mutation: create / pause / resume / cooldown / delete bot, queue / cancel comp") {
        EventRig rig(ny("2026-12-07", 11), {BrokerType::Paper});
        rig.mgr->start();
        REQUIRE(push_tick(rig.board, "SMH", "100", rig.now()));
        REQUIRE(push_tick(rig.board, "QQQ", "400", rig.now()));
        auto& a = rig.actor(BrokerType::Paper);
        REQUIRE(a.watchers() != nullptr);  // published once by start()
        CHECK(a.watchers()->empty());
        CHECK(a.watchers()->market == core::Market::US);
        rig.set_cash(BrokerType::Paper, "100000");
        const auto bot = rig.make_bot(BrokerType::Paper, "SMH", "3000", "120");
        CHECK(a.watchers()->reasons("SMH") == engine::kWatchBot);  // republished by the create command itself
        CHECK(a.watchers()->total_bots == 1);
        const auto pause = [&](std::optional<bool> paused) {
            rig.on(BrokerType::Paper, [&](engine::EngineContext& ctx, engine::OrderGateway&) { (void)engine::set_bot_paused(ctx, bot.id, paused); });
        };
        pause(true);
        CHECK_FALSE(a.watchers()->watches("SMH"));  // a user-paused bot is never evaluated: not watched
        CHECK(a.watchers()->total_bots == 1);
        pause(false);
        CHECK(a.watchers()->watches("SMH"));
        rig.on(BrokerType::Paper, [&](engine::EngineContext& ctx, engine::OrderGateway&) {
            auto b = *ctx.db().get_bot(bot.id);
            b.is_paused = true;
            b.status = core::BotStatus::Paused;
            b.pause_reason = "auto_reject_cooldown";  // exit-only cooldown: exits + auto recovery stay quote driven
            ctx.db().save_bot(b, ctx.now_iso());
            ctx.touch();
        });
        CHECK(a.watchers()->reasons("SMH") == engine::kWatchBot);
        pause(false);
        const auto comp = rig.on(BrokerType::Paper, [](engine::EngineContext& ctx, engine::OrderGateway&) {
            engine::CompRequest r;
            r.symbol = "QQQ";
            r.action = core::Action::Buy;
            r.order_type = storage::OrderKind::Lmt;
            r.limit_price = px("390");
            r.quantity = Shares::of(5);
            return engine::enqueue_compensation(ctx, r);
        });
        CHECK(a.watchers()->reasons("QQQ") == engine::kWatchComp);
        CHECK(a.watchers()->queued_comps == 1);
        rig.on(BrokerType::Paper, [&comp](engine::EngineContext& ctx, engine::OrderGateway&) { (void)engine::cancel_queued_compensation(ctx, comp.id); });
        CHECK_FALSE(a.watchers()->watches("QQQ"));
        CHECK(a.watchers()->queued_comps == 0);
        CHECK(rig.on(BrokerType::Paper, [&](engine::EngineContext& ctx, engine::OrderGateway&) { return engine::delete_bot(ctx, bot.id, false); }));
        CHECK_FALSE(a.watchers()->watches("SMH"));
        CHECK(a.watchers()->total_bots == 0);
        // normalization + the market pre-filter of the feed thread
        CHECK(engine::normalize_watch_symbol(core::Market::TW, " 2330.tw ") == "2330");
        CHECK(engine::normalize_watch_symbol(core::Market::TW, "6488.TWO") == "6488");
        CHECK(engine::normalize_watch_symbol(core::Market::US, " smh ") == "SMH");
        CHECK(engine::symbol_shape_matches(core::Market::TW, "00679B", core::OrderLot::IntradayOdd));
        CHECK_FALSE(engine::symbol_shape_matches(core::Market::TW, "SMH", core::OrderLot::Common));
        CHECK(engine::symbol_shape_matches(core::Market::US, "SMH", core::OrderLot::Common));
        CHECK_FALSE(engine::symbol_shape_matches(core::Market::US, "SMH", core::OrderLot::IntradayOdd));
        CHECK_FALSE(engine::symbol_shape_matches(core::Market::US, "2330", core::OrderLot::Common));
        CHECK_FALSE(engine::symbol_shape_matches(core::Market::US, "", core::OrderLot::Common));
    }
}
