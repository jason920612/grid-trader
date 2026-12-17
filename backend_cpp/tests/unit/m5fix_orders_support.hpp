// M5-Fix group ORDERS test fixtures (P1-C P2-11 + the ETF queue guard: broker-app cancel roll guard, kill-sweep
// isolation).  Everything here is header-only (inline / templates) in namespace m5fix_orders so the group's P1 block can
// be moved verbatim into test_m5_audit_fix.cpp next to the other groups' blocks.
#pragma once

#include "m5_support.hpp"

#include "engine/bot_evaluate.hpp"
#include "engine/comp_exec.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_bot_plan.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/intents.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/spot_orders.hpp"

#include <algorithm>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>

namespace m5fix_orders {

using namespace m5;

// ------------------------------------------------------------------------------------------------------------ P1-C
// A manual (spot) LMT ROD BUY 2330 1,000 @ NT$950 placed through the gateway at the Env clock: an intent order.
inline storage::OrderRecord place_intent_buy(Env& e) {
    e.set_cash(money("10000000"));
    e.mock->limits = {px("900"), px("1100")};
    set_quote(e, "2330", "1000");
    engine::ManualOrderRequest r;
    r.symbol = "2330";
    r.action = core::Action::Buy;
    r.quantity = Shares::of(1000);
    r.limit_price = px("950");
    r.tif = storage::TifType::Rod;
    (void)engine::place_spot_order(*e.ctx, *e.gw, r);
    const auto open = e.ledger->list_open_orders();
    REQUIRE(open.size() == 1);
    return open.front();
}

// The broker lists the order with `st` (`filled` shares at its limit); the monitor's periodic sync runs at `utc_ms`.
inline void broker_sync_at(Env& e, const storage::OrderRecord& o, broker::TradeStatus st, std::int64_t utc_ms,
                           std::int64_t filled = 0) {
    e.mock->set_status(o.broker_order_id, st, o.quantity.count(), filled,
                       filled > 0 ? std::optional<Px>(o.limit_price) : std::nullopt, o.symbol, o.action);
    e.clock.set_utc_ms(utc_ms);
    (void)engine::sync_broker_orders(*e.ctx, true);
}

inline std::optional<std::string> seen_stamp(Env& e, const std::string& order_id) {
    return e.ledger->get_kv(std::string(engine::kIntentSeenWorkingPrefix) + order_id);
}

// A Telegram-pushed event of `type` whose reason contains `needle`.
inline bool notified_with(const Env& e, const std::string& type, const std::string& needle) {
    for (const auto& ev : e.notified) {
        if (ev.type == type && ev.payload.is_object() && ev.payload.value("reason", std::string()).find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

inline std::optional<storage::QueuedCompensationOrder> day1_row(Env& e, const storage::OrderRecord& o) {
    return e.ledger->get_compensation_order("intent-" + o.id + "-d1");
}

inline constexpr const char* kUnprovenNeedle = "最後確認有效時間距收盤超過 60 秒";

// ----------------------------------------------------------------------------------------------------------- P2-11
// A working (submitted) TW LMT ROD order of 2330 x 1,000 @ 950 saved directly, broker id "B-" + id.
inline storage::OrderRecord working_order(Env& e, const std::string& id, std::int64_t created_ms,
                                          core::Action a = core::Action::Buy, const std::optional<std::string>& bot_id = std::nullopt,
                                          storage::LegType leg = storage::LegType::Spot) {
    storage::OrderRecord o;
    o.id = id;
    o.broker_order_id = "B-" + id;
    o.broker_type = e.settings.broker_type;
    o.leg_type = leg;
    o.bot_id = bot_id;
    o.symbol = "2330";
    o.action = a;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = storage::TifType::Rod;
    o.quantity = Shares::of(1000);
    o.limit_price = px("950");
    o.status = core::OrderStatus::Submitted;
    o.submitted_et_date = "2026-12-08";
    o.created_at = core::format_iso_utc(created_ms);
    o.updated_at = o.created_at;
    return e.ledger->save_order(o);
}

// Every later write of ONE order row aborts inside SQLite (a "throwing DB step" for exactly that order).
inline void fail_order_writes(Env& e, const std::string& order_id) {
    e.ledger->db().exec("CREATE TRIGGER \"m5fix_fail_" + order_id + "\" BEFORE UPDATE ON orders WHEN OLD.id = '" + order_id +
                        "' BEGIN SELECT RAISE(ABORT, 'simulated ledger write failure'); END");
}

// The same account rebuilt on another handle of its ledger file (e.g. one with a 50 ms busy timeout).
inline void attach_ledger(Env& e, storage::LedgerDb& db) {
    engine::EngineDeps d;
    d.account = e.settings.broker_type;
    d.ledger = &db;
    d.broker = e.broker;
    d.clock = &e.clock;
    d.calendar = &e.cal;
    d.calendar_rw = &e.cal;
    d.settings = [&e] { return e.settings; };
    d.marker_dir = e.dir.path();
    d.on_event = [&e](const engine::EngineEvent& ev) { e.events.push_back(ev); };
    d.on_notify = [&e](const std::vector<engine::EngineEvent>& v) { e.notified.insert(e.notified.end(), v.begin(), v.end()); };
    e.gw.reset();
    e.ctx = std::make_unique<engine::EngineContext>(std::move(d));
    e.ctx->set_recovery_complete(true);
    e.gw = std::make_unique<engine::OrderGateway>(*e.ctx);
}

// The Env's account on a second handle of its ledger file with a 50 ms busy timeout (a locked ledger fails fast);
// detaches the context again before the handle dies.
struct QuickLedger {
    Env& e;
    storage::LedgerDb db;
    explicit QuickLedger(Env& env) : e(env), db(env.ledger->path(), env.settings.broker_type, storage::OpenMode::ReadWrite, 50) {
        attach_ledger(e, db);
    }
    ~QuickLedger() {
        e.gw.reset();
        e.ctx.reset();
    }
    QuickLedger(const QuickLedger&) = delete;
    QuickLedger& operator=(const QuickLedger&) = delete;
};

inline std::string failed_error_of(const engine::Json& sweep, const std::string& label) {
    for (const auto& f : sweep["failed_details"]) {
        if (f.value("order_id", std::string()) == label) return f.value("error", std::string());
    }
    return {};
}

// ------------------------------------------------------------------------------------------- ETF queue guard
// A 50 / 50 custom ETF of NVDA @ 100 + AVGO @ 200 and its grid bot whose T1 fires at NAV 100 (drop 0 %).
inline storage::BotConfig etf_bot_firing_now(Env& e) {
    set_quote(e, "NVDA", "100");
    set_quote(e, "AVGO", "200");
    e.set_cash(money("5000000"));
    engine::etf::CreateEtfRequest r;
    r.ticker = "AI-DUO";
    r.name = "雙成分測試籃子";
    r.constituents = {{"NVDA", ratio("50"), "", ""}, {"AVGO", ratio("50"), "", ""}};
    engine::CreateBotRequest req;
    req.custom_etf_id = engine::etf::create_custom_etf(*e.ctx, r)["id"].get<std::string>();
    req.budget_usd = money("20000");
    req.reference_high = px("100");
    req.buy_drops_pct = {ratio("0"), ratio("10"), ratio("20")};
    return engine::create_bot(*e.ctx, *e.gw, req).bot;
}

inline void etf_tick(Env& e, const std::string& bot_id) {
    (void)engine::evaluate_bot(*e.ctx, *e.gw, bot_id);
    (void)engine::process_compensation_queue(*e.ctx, *e.gw);
}

inline std::optional<storage::OrderRecord> open_order_of(Env& e, const std::string& sym) {
    for (auto& o : e.ledger->list_open_orders()) {
        if (o.symbol == sym) return o;
    }
    return std::nullopt;
}

// The broker reports `o` with `st` (nothing filled) - e.g. a cancel made in the broker app.
inline void report_status(Env& e, const storage::OrderRecord& o, broker::TradeStatus st) {
    broker::BrokerTradeStatus u;
    u.broker_order_id = o.broker_order_id;
    u.symbol = o.symbol;
    u.action = o.action;
    u.has_action = true;
    u.order_datetime_ms = e.clock.now_utc_ms();
    u.status = st;
    u.order_qty = o.quantity;
    e.mock->set_status(o.broker_order_id, st, o.quantity.count(), 0, std::nullopt, o.symbol, o.action);
    (void)engine::process_single_order_update(*e.ctx, u);
}

inline std::optional<storage::QueuedCompensationOrder> queued_gap_row(Env& e, const std::string& sym) {
    for (const auto& c : e.ledger->list_compensation_orders(std::string("queued"))) {
        if (c.symbol == sym && c.is_gap_fill) return c;
    }
    return std::nullopt;
}

inline std::int64_t placed_count(Env& e, const std::string& sym) {
    const std::lock_guard<std::mutex> lock(e.mock->mu);
    return std::count_if(e.mock->placed.begin(), e.mock->placed.end(), [&](const auto& r) { return r.symbol.value() == sym; });
}

inline const storage::EtfBasketLeg& t1_leg(const storage::BotConfig& b, const std::string& sym) {
    for (const auto& l : b.tranches.at(0).etf_legs) {
        if (l.symbol == sym) return l;
    }
    throw std::runtime_error("no leg " + sym);
}

}  // namespace m5fix_orders
