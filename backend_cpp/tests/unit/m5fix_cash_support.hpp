// M5-Fix group CASH test fixtures (P1-A P2-1 P2-2: event-mode cash-block back-off, forced balance refresh throttle,
// proximity sync throttle).  Everything here is header-only (inline / templates) in namespace m5fix_cash so the group's
// P1 block can be moved verbatim into test_m5_audit_fix.cpp next to the other groups' blocks.
#pragma once

#include "m5_support.hpp"

#include "engine/bot_evaluate.hpp"
#include "engine/cash_gate.hpp"
#include "engine/pools.hpp"
#include "engine/tw_resting.hpp"
#include "engine/us_proximity.hpp"

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace m5fix_cash {

using namespace m5;

// A broker settlement-account balance with verified T+N settlements (total_cash nullopt = the broker reports only the
// available cash).
inline broker::BrokerAccountBalance cash_balance(const char* currency, Money available, std::optional<Money> total) {
    broker::BrokerAccountBalance b;
    b.currency = currency;
    b.available_cash = available;
    b.total_cash = total;
    b.settlement_verified = true;
    return b;
}

// m5::EventRig + the captured WebSocket event stream: the base rig builds its AccountManager without an event sink, so
// the (not yet started) manager is rebuilt here with the very same dependencies plus a thread-safe sink.
struct CashRig : EventRig {
    std::mutex ev_mu;
    std::vector<engine::EngineEvent> evs;  // guarded by ev_mu (emitted on the account strands)

    CashRig(std::int64_t utc_ms, std::vector<BrokerType> accounts) : EventRig(utc_ms, accounts) {
        mgr.reset();
        engine::AccountManagerDeps d;
        d.store = store.get();
        d.brokers = [this](BrokerType t) { return brokers.at(t); };
        d.executor = pool.get_executor();
        d.clock = &clock;
        d.calendar = &cal;
        d.marker_dir = dir.path();
        d.quote_board = &board;
        d.accounts = std::move(accounts);
        d.on_event = [this](const engine::EngineEvent& e) {
            const std::lock_guard<std::mutex> lock(ev_mu);
            evs.push_back(e);
        };
        mgr = std::make_unique<engine::AccountManager>(std::move(d));
    }
    ~CashRig() { mgr.reset(); }  // stop every strand BEFORE the sink's mutex / vector are destroyed
    CashRig(const CashRig&) = delete;
    CashRig& operator=(const CashRig&) = delete;

    std::size_t count(const std::string& type) {
        const std::lock_guard<std::mutex> lock(ev_mu);
        return static_cast<std::size_t>(std::count_if(evs.begin(), evs.end(), [&](const engine::EngineEvent& e) { return e.type == type; }));
    }
    std::string last_block_code() {
        const std::lock_guard<std::mutex> lock(ev_mu);
        for (auto it = evs.rbegin(); it != evs.rend(); ++it) {
            if (it->type == "order_blocked") return it->payload.value("block_code", std::string());
        }
        return {};
    }
    // Broker call counters, read ON the account strand (every broker call of the account runs there): race free.
    std::int64_t balance_calls(BrokerType a) {
        MockBroker* m = mocks.at(a);
        return on(a, [m](engine::EngineContext&, engine::OrderGateway&) { return m->balance_calls; });
    }
    std::int64_t place_calls(BrokerType a) {
        MockBroker* m = mocks.at(a);
        return on(a, [m](engine::EngineContext&, engine::OrderGateway&) {
            const std::lock_guard<std::mutex> lock(m->mu);
            return m->place_calls;
        });
    }
    std::uint64_t evaluated(BrokerType a) { return events().stats(a).symbols_evaluated; }
    // n accepted ticks of `sym` (alternating 1000 / 995, today's open seen), each drained by the account strand before
    // the next one is pushed: one evaluation per tick, nothing coalesced.  Returns the accepted count.
    int ticks(BrokerType a, const std::string& sym, int n) {
        int accepted = 0;
        for (int i = 0; i < n; ++i) {
            accepted += push_tick(board, sym, i % 2 == 0 ? "1000" : "995", now()) ? 1 : 0;
            flush(a);
        }
        return accepted;
    }
};

// A one-account engine (m4a::Env) whose live US broker reports `available` cash only (no total).
inline void live_usd_balance(Env& e, Money available) {
    e.mock->live_balance_check = true;
    e.mock->balance = cash_balance("USD", available, std::nullopt);
}

inline engine::CreateBotRequest bot_request(const std::string& sym, const char* budget, const char* ref_high,
                                            std::vector<std::int64_t> drops = {5, 10, 20}) {
    engine::CreateBotRequest r;
    r.symbol = sym;
    r.budget_usd = money(budget);
    r.reference_high = px(ref_high);
    r.buy_drops_pct.clear();
    for (const auto d : drops) r.buy_drops_pct.push_back(Ratio::from_units(d));
    return r;
}

// A holding wide_grid bot whose TP1 already rests at the broker as a live proximity stage (a SELL LMT at the target,
// note prefix kStageNotePrefix, broker id `broker_id`, working) - the P2-2 take-profit fixture.
inline storage::BotConfig staged_tp1_bot(Env& e, const std::string& sym, const char* target, const std::string& broker_id) {
    storage::BotConfig b;
    b.id = "bot-" + sym + "-tp1";
    b.name = sym + " 預掛停利測試";
    b.symbol = sym;
    b.broker_mode = e.settings.broker_type;
    b.status = core::BotStatus::Holding;
    b.budget_usd = money("10000");
    b.total_shares = Shares::of(30);
    b.avg_cost = px("100");
    b.total_cost_basis = core::notional(px("100"), Shares::of(30));
    b.tranches.clear();
    for (std::int64_t t = 1; t <= 3; ++t) {
        storage::TakeProfitTierState tier;
        tier.tier = t;
        tier.label = "TP" + std::to_string(t);
        tier.sell_ratio_pct = Ratio::from_units(t == 3 ? 34 : 33);
        tier.planned_shares = Shares::of(10);
        tier.status = t == 1 ? core::TierStatus::Submitted : core::TierStatus::Waiting;
        if (t < 3) tier.target_price = px(target);
        b.tp_tiers.push_back(tier);
    }
    storage::OrderRecord o;
    o.id = "ord-" + sym + "-tp1-stage";
    o.bot_id = b.id;
    o.bot_name = b.name;
    o.leg_type = storage::LegType::TpTier;
    o.leg_index = 1;
    o.cycle_count = b.cycle_count;
    o.symbol = sym;
    o.action = core::Action::Sell;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = storage::TifType::Day;
    o.quantity = Shares::of(10);
    o.limit_price = px(target);
    o.status = core::OrderStatus::Submitted;
    o.broker_order_id = broker_id;
    o.broker_type = e.settings.broker_type;
    o.note = std::string(engine::kStageNotePrefix) + "第 1 階停利";
    o.created_at = e.ctx->now_iso();
    o.updated_at = o.created_at;
    b.tp_tiers[0].staged_order_id = o.id;
    e.ledger->save_order(o);
    e.mock->set_status(broker_id, broker::TradeStatus::Submitted, 10, 0, std::nullopt, sym, core::Action::Sell);
    return e.ledger->save_bot(b, e.ctx->now_iso());
}

}  // namespace m5fix_cash
