// M5 (eval_mode = event) test support on top of m4b_support.hpp: a running shifted clock, QuoteBoard tick helpers and
// the event-mode manager rig - a real read-write DataStore (7 ledgers), paper brokers priced by the board
// (PaperOptions::board, exactly what `gridtrader_cpp --eval-mode event` wires), fault-injecting brokers whose quotes
// come from the board tape (what ShioajiTW / ShioajiUS get_quote serve from their stream cache), and a Monitor in
// EvalMode::Event (EventDispatcher on the board + the periodic safety-net cycle).
#pragma once

#include "m4b_support.hpp"

#include "engine/account_manager.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/event_dispatcher.hpp"
#include "engine/monitor.hpp"
#include "engine/watcher_index.hpp"
#include "market/quote_board.hpp"
#include "storage/data_store.hpp"

#include <asio/thread_pool.hpp>

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace m5 {

using namespace m4b;
using core::BrokerType;
using SteadyClock = std::chrono::steady_clock;

inline std::int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now().time_since_epoch()).count();
}

inline std::int64_t micros_since(SteadyClock::time_point t0) {
    return std::chrono::duration_cast<std::chrono::microseconds>(SteadyClock::now() - t0).count();
}

// UTC = a chosen trading-session instant + the REAL elapsed time; monotonic = the real steady clock.  The engine sees
// an open market while sidecar watchdogs, stream ages and timeouts keep running in real time.
class ShiftedClock final : public core::IClock {
public:
    explicit ShiftedClock(std::int64_t utc_at_start) : base_(utc_at_start), start_(steady_ms()) {}
    [[nodiscard]] std::int64_t now_utc_ms() const override { return base_ + (steady_ms() - start_); }
    [[nodiscard]] std::int64_t now_mono_ms() const override { return steady_ms(); }

private:
    std::int64_t base_;
    std::int64_t start_;
};

inline market::TickUpdate tick_update(Px price, std::int64_t ts, std::optional<bool> simtrade = false) {
    market::TickUpdate t;
    t.close = price;
    t.open = price;  // today's open seen: rth_session_ready
    t.high = price;
    t.low = price;
    t.volume = 1;
    t.ts_utc_ms = ts;
    t.simtrade = simtrade;
    return t;
}

inline bool push_tick(market::QuoteBoard& b, const std::string& sym, Px price, std::int64_t ts,
                      std::optional<bool> simtrade = false, core::OrderLot lot = core::OrderLot::Common) {
    return b.apply_tick(core::Symbol(sym), lot, tick_update(price, ts, simtrade));
}

inline bool push_tick(market::QuoteBoard& b, const std::string& sym, const char* price, std::int64_t ts,
                      std::optional<bool> simtrade = false, core::OrderLot lot = core::OrderLot::Common) {
    return push_tick(b, sym, px(price), ts, simtrade, lot);
}

// A holding wide_grid bot (TP1 / TP2 filled, Tier 3 armed at `high`): the trailing-exit fixture of m4b, any account.
inline storage::BotConfig holding_bot_config(BrokerType account, const std::string& sym, std::int64_t shares, const char* avg,
                                             const char* high) {
    storage::BotConfig b;
    b.id = "bot-" + sym + "-m5";
    b.name = sym + " 事件測試機器人";
    b.symbol = sym;
    b.broker_mode = account;
    b.status = core::BotStatus::Trailing;
    b.budget_usd = money("1000000");
    b.total_shares = Shares::of(shares);
    b.avg_cost = px(avg);
    b.total_cost_basis = core::notional(px(avg), Shares::of(shares));
    b.trailing_high_price = px(high);
    b.trailing_armed = true;
    b.tranches.clear();
    for (std::int64_t t = 1; t <= 3; ++t) {
        storage::TakeProfitTierState tier;
        tier.tier = t;
        tier.label = "TP" + std::to_string(t);
        tier.sell_ratio_pct = Ratio::from_units(t == 3 ? 34 : 33);
        if (t < 3) {
            tier.planned_shares = Shares::of(100);
            tier.filled_shares = Shares::of(100);
            tier.status = core::TierStatus::Filled;
        } else {
            tier.planned_shares = Shares::of(shares);
            tier.status = core::TierStatus::Armed;
        }
        b.tp_tiers.push_back(tier);
    }
    return b;
}

inline market::BidAskUpdate book_update(const char* bid, const char* ask, std::int64_t ts, std::optional<bool> simtrade = false) {
    market::BidAskUpdate u;
    u.bids[0] = market::BookLevel{px(bid), 10};
    u.asks[0] = market::BookLevel{px(ask), 10};
    u.ts_utc_ms = ts;
    u.simtrade = simtrade;
    return u;
}

// A stream-grade quote of the board's last accepted trade (nullopt without one).
inline std::optional<feeds::Quote> board_quote(const market::QuoteBoard& b, const std::string& sym, core::Market m) {
    const auto s = b.snapshot(core::Symbol(sym), core::OrderLot::Common);
    if (!s || !s->has_trade) return std::nullopt;
    feeds::Quote q;
    q.symbol = sym;
    q.price = s->last;
    q.prev_close = s->last;
    q.high_52w = s->last.times(2);
    q.low_52w = s->last;
    q.ts_utc_ms = s->trade_ts_ms;
    q.source = m == core::Market::TW ? feeds::QuoteSource::ShioajiTw : feeds::QuoteSource::ShioajiUs;
    q.rth_session_ready = s->open.is_positive();
    q.origin = feeds::QuoteOrigin::StreamTick;
    return q;
}

inline bool eventually(const std::function<bool()>& pred, int timeout_ms = 15'000) {
    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(timeout_ms);
    while (SteadyClock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}

inline std::vector<BrokerType> all_accounts() { return {storage::kAccountIds.begin(), storage::kAccountIds.end()}; }

struct EventRig {
    TempDir dir;
    core::ManualClock clock;
    market::TwseCalendarRegistry cal;
    m3test::MockHttp http;
    market::QuoteBoard board;
    std::unique_ptr<storage::DataStore> store;
    std::unique_ptr<feeds::MarketDataProvider> md_us;
    std::unique_ptr<feeds::MarketDataProvider> md_tw;
    std::map<BrokerType, std::shared_ptr<broker::IBroker>> brokers;
    std::map<BrokerType, MockBroker*> mocks;
    asio::thread_pool pool{4};
    std::unique_ptr<engine::AccountManager> mgr;

    explicit EventRig(std::int64_t utc_ms, std::vector<BrokerType> accounts = all_accounts()) : clock(utc_ms, 1'000'000) {
        storage::DataStoreOptions o;
        o.data_dir = dir.path();
        o.mode = storage::OpenMode::ReadWrite;
        store = std::make_unique<storage::DataStore>(o);
        md_us = std::make_unique<feeds::MarketDataProvider>(feeds::MdpOptions{core::Market::US, 60'000, false, true}, http, clock, cal);
        md_tw = std::make_unique<feeds::MarketDataProvider>(feeds::MdpOptions{core::Market::TW, 60'000, false, true}, http, clock, cal);
        broker::PaperOptions us{core::Market::US, Ratio::from_raw(80'000), {}, &board, 60'000};
        broker::PaperOptions tw{core::Market::TW, Ratio::from_raw(80'000), {}, &board, 60'000};
        brokers[BrokerType::Paper] = std::make_shared<broker::PaperBroker>(us, *md_us, clock, cal);
        brokers[BrokerType::PaperTw] = std::make_shared<broker::PaperBroker>(tw, *md_tw, clock, cal);
        for (const auto t : {BrokerType::ShioajiSim, BrokerType::ShioajiLive, BrokerType::Ibkr, BrokerType::ShioajiTwSim, BrokerType::ShioajiTwLive}) {
            auto m = std::make_shared<MockBroker>(t);
            const core::Market mk = core::market_of(t);
            m->quote_hook = [this, mk](const std::string& s) { return board_quote(board, s, mk); };
            if (mk == core::Market::TW) {
                m->limits = {px("1"), px("99999")};
                m->evidence = broker::MarketOpenEvidence{"", true, true};  // today's open confirmed (typhoon guard)
            }
            mocks[t] = m.get();
            brokers[t] = m;
        }
        engine::AccountManagerDeps d;
        d.store = store.get();
        d.brokers = [this](BrokerType t) { return brokers.at(t); };
        d.executor = pool.get_executor();
        d.clock = &clock;
        d.calendar = &cal;
        d.marker_dir = dir.path();
        d.quote_board = &board;
        d.accounts = std::move(accounts);
        mgr = std::make_unique<engine::AccountManager>(std::move(d));
    }
    ~EventRig() {
        mgr.reset();
        pool.join();
    }
    EventRig(const EventRig&) = delete;
    EventRig& operator=(const EventRig&) = delete;

    [[nodiscard]] std::int64_t now() const { return clock.now_utc_ms(); }
    // eval_mode = Event with a long poll interval: only the quote push can explain a sub-second reaction.
    void start_monitor(std::int64_t poll_ms = 60'000) {
        engine::MonitorOptions mo;
        mo.eval_mode = core::EvalMode::Event;
        mo.interval_ms = poll_ms;
        mo.subscriptions = false;
        mo.broker_health = false;
        mgr->start_monitor(mo);
    }
    engine::EventDispatcher& events() { return *mgr->monitor().event_dispatcher(); }
    engine::AccountActor& actor(BrokerType a) { return mgr->actor(a); }
    template <class F>
    auto on(BrokerType a, F&& f) {
        return mgr->actor(a).post_sync(std::forward<F>(f));
    }
    void flush(BrokerType a) {
        mgr->actor(a).post_sync([](engine::EngineContext&, engine::OrderGateway&) {});
    }
    void flush_all() {
        for (const auto a : mgr->accounts()) flush(a);
    }
    [[nodiscard]] std::uint64_t poll_cycles(BrokerType a) const {
        return mgr->monitor().account_ticks()[static_cast<std::size_t>(a)].cycles_done;
    }
    bool wait_first_poll(BrokerType a) {
        return eventually([&] { return poll_cycles(a) >= 1 && !mgr->monitor().account_ticks()[static_cast<std::size_t>(a)].in_flight; }, 60'000);
    }
    void set_cash(BrokerType a, const char* cash) {
        on(a, [cash](engine::EngineContext& ctx, engine::OrderGateway&) {
            auto p = ctx.pools();
            p.broker_cash_usd = money(cash);
            p.emergency_cash_usd = Money{};
            p.skimmed_cash_pool_usd = Money{};
            p.sgov_parked_usd = Money{};
            ctx.save_pools(p, true);
            ctx.touch();
        });
    }
    storage::BotConfig make_bot(BrokerType a, const std::string& sym, const char* budget, const char* ref_high,
                                std::vector<std::int64_t> drops = {5, 10, 20}) {
        return on(a, [&](engine::EngineContext& ctx, engine::OrderGateway& gw) {
            engine::CreateBotRequest r;
            r.symbol = sym;
            r.budget_usd = money(budget);
            r.reference_high = px(ref_high);
            r.buy_drops_pct.clear();
            for (const auto d : drops) r.buy_drops_pct.push_back(Ratio::from_units(d));
            return engine::create_bot(ctx, gw, r).bot;
        });
    }
    std::optional<storage::BotConfig> bot(BrokerType a, const std::string& id) {
        return on(a, [&id](engine::EngineContext& ctx, engine::OrderGateway&) { return ctx.db().get_bot(id); });
    }
    std::vector<storage::OrderRecord> orders(BrokerType a) {
        return on(a, [](engine::EngineContext& ctx, engine::OrderGateway&) { return ctx.db().list_orders(500); });
    }
};

}  // namespace m5
