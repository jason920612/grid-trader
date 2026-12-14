// GridTrader route C - M4-A periodic broker order sync (see order_sync.hpp).
#include "engine/order_sync.hpp"

#include "broker/paper_broker.hpp"
#include "core/civil_time.hpp"
#include "engine/close_out.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/intents.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_gateway.hpp"
#include "engine/order_updates.hpp"
#include "engine/unknown_orders.hpp"
#include "market/tick_size.hpp"

namespace gt::engine {
namespace {

void append(std::vector<EngineEvent>& to, const std::vector<EngineEvent>& from) { to.insert(to.end(), from.begin(), from.end()); }

void rehydrate_paper(EngineContext& ctx) {
    auto* paper = dynamic_cast<broker::PaperBroker*>(&ctx.broker());
    if (paper == nullptr) return;
    for (const auto& o : ctx.db().list_open_orders_safe().valid) {
        const std::string& id = o.broker_order_id;
        if (id.rfind("PPR-", 0) != 0 && id.rfind("PTW-", 0) != 0) continue;  // P1-9: US and TW prefixes
        broker::BrokerOrderRequest r;
        r.symbol = core::Symbol(o.symbol);
        r.action = o.action;
        r.quantity = o.quantity;
        r.order_type = to_core_order_type(o.order_type, o.tif);
        r.tif = o.tif;
        if (o.order_type == storage::OrderKind::Lmt) {
            const Px tick = ctx.market() == core::Market::TW ? market::tw_tick_size(o.limit_price, market::is_tw_etf(o.symbol))
                                                             : market::us_tick_size(o.limit_price);
            if (auto px = core::OrderPx::snap(o.limit_price, tick, core::Round::HalfEven)) r.limit_price = *px;
        }
        paper->restore_resting_order(id, r, o.effective_et_date.value_or(o.submitted_et_date.value_or("")));
    }
}

// M5-Fix P1-C: every intent-linked order the broker still lists as working gets its "last seen working" stamp.
void stamp_seen_working(EngineContext& ctx, const std::vector<storage::OrderRecord>& synced,
                        const std::map<std::string, broker::BrokerTradeStatus>& updates) {
    for (const auto& o : synced) {
        const auto it = updates.find(o.broker_order_id);
        if (it == updates.end() || core::is_terminal(o.status) || !intent_seen_tracked(ctx, o)) continue;
        const broker::TradeStatus st = it->second.status;
        if (st == broker::TradeStatus::Submitted || st == broker::TradeStatus::PartiallyFilled) stamp_intent_seen_working(ctx, o);
    }
}

}  // namespace

std::vector<EngineEvent> sync_broker_orders(EngineContext& ctx, bool periodic, bool throw_on_sync_error, bool* out_had_errors,
                                            bool sweep_dup_cancels) {
    if (out_had_errors != nullptr) *out_had_errors = false;
    auto mark_err = [&] {
        if (out_had_errors != nullptr) *out_had_errors = true;
    };
    std::vector<EngineEvent> evs;
    flush_unsent_rollbacks(ctx);
    rehydrate_paper(ctx);
    try {
        append(evs, reconcile_unknown_orders(ctx, true, out_had_errors));
    } catch (const std::exception&) {
        mark_err();
        if (throw_on_sync_error) throw;
        return evs;
    }
    const std::string cutoff = core::format_iso_utc(ctx.now_ms() - 5 * core::kMsPerDay);
    // P1-20: isolate corrupt order rows so one damaged row NEVER freezes broker sync & fill settlement for healthy orders
    const auto to_sync_safe = ctx.db().list_orders_needing_sync_safe(cutoff);
    for (const auto& c : to_sync_safe.corrupt) {
        mark_err();
        log_event(core::LogLevel::Error, "sync_corrupt_order_row",
                  {{"order_id", c.id}, {"symbol", c.label}, {"status", c.status}, {"error", c.error}});
    }
    const auto& to_sync = to_sync_safe.valid;
    const std::string& today = ctx.session().et_date_str;
    std::vector<std::string> ids;
    for (const auto& o : to_sync) {
        const std::string& bid = o.broker_order_id;
        if (bid.empty() || bid.rfind("MANUAL-", 0) == 0 || bid.rfind("REJ-", 0) == 0) continue;
        if (periodic && core::is_terminal(o.status) && !o.tentative_fill_price) {
            const std::string ord_date = o.effective_et_date.value_or(o.submitted_et_date.value_or(""));
            if (!today.empty() && !ord_date.empty() && ord_date < today) continue;
        }
        ids.push_back(bid);
    }
    std::map<std::string, broker::BrokerTradeStatus> updates;
    if (!ids.empty()) {
        try {
            updates = ctx.broker().sync_open_orders(ids, !periodic);
        } catch (const std::exception& e) {
            mark_err();
            bool broker_connected = false;
            try {
                broker_connected = ctx.broker().get_status().connected;
            } catch (const std::exception&) {
                broker_connected = false;
            }
            // P3-2: periodic transient glitches log Warn; when throw_on_sync_error && broker_connected, caller logs
            // the single authoritative Error (avoids double Error log with monitor_stage_failed / startup_sync_failed).
            const auto level = ((periodic || throw_on_sync_error) && broker_connected) ? core::LogLevel::Warn
                                                                                       : core::LogLevel::Error;
            log_event(level, "sync_open_orders_failed",
                      {{"error", std::string(e.what())}, {"periodic", periodic}, {"broker_connected", broker_connected}});
            if (throw_on_sync_error) throw;
            return evs;  // no evidence either way: nothing is expired / reviewed on a failed poll
        }
    }
    for (const auto& id : ids) {
        const auto it = updates.find(id);
        if (it == updates.end()) continue;
        try {
            if (auto ev = process_single_order_update(ctx, it->second)) evs.push_back(*ev);
        } catch (const std::exception& e) {  // isolate one bad row; every healthy order keeps settling
            mark_err();
            log_event(core::LogLevel::Error, "order_settle_failed", {{"broker_order_id", id}, {"error", std::string(e.what())}});
        }
    }
    try {
        append(evs, reconcile_unknown_comps(ctx));
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "reconcile_unknown_comps_failed", {{"error", std::string(e.what())}});
    }
    // M5-Fix P1-C: the periodic cycle (every poll interval, both eval modes) is the heartbeat proving an intent order
    // alive; forced syncs (cancel flows, the event-mode resting-order checks) stay write-free
    if (periodic) stamp_seen_working(ctx, to_sync, updates);
    try {
        append(evs, run_session_closeout(ctx));
    } catch (const std::exception& e) {
        mark_err();
        log_event(core::LogLevel::Error, "session_closeout_failed", {{"error", std::string(e.what())}});
    }
    if (sweep_dup_cancels) append(evs, retry_stuck_cancels(ctx, updates));
    // P1-5: sweep durable dup_cancel:* markers until every duplicate child is terminal (guarded against cancel re-entry).
    thread_local bool in_dup_sweep = false;
    if (sweep_dup_cancels && !in_dup_sweep) {
        struct SweepGuard {
            bool& f;
            ~SweepGuard() { f = false; }
        } guard{in_dup_sweep};
        in_dup_sweep = true;
        try {
            for (const auto& [k, parent_oid] : ctx.db().list_kv_prefix("dup_cancel:")) {
                const std::string cid_oid = k.substr(11);
                const auto co = ctx.db().get_order_by_id(cid_oid);
                if (!co || core::is_terminal(co->status)) {
                    ctx.db().delete_kv(k);
                    continue;
                }
                if (co->status == core::OrderStatus::CancelPending || co->broker_order_id.empty()) continue;
                try {
                    append(evs, request_cancel_order(ctx, cid_oid, "原委託 " + parent_oid + " 已延遲成交，持續補撤隔日重複衍生委託").events);
                } catch (const std::exception& ce) {
                    log_event(core::LogLevel::Error, "dup_cancel_sweep_failed", {{"order_id", cid_oid}, {"error", std::string(ce.what())}});
                }
            }
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Error, "dup_cancel_prefix_failed", {{"error", std::string(e.what())}});
        }
    }
    append(evs, detect_vanished_orders(ctx, updates));
    if (periodic) sweep_intent_seen_working(ctx);  // M5-Fix P1-C: no stamp outlives its working order
    return evs;
}

}  // namespace gt::engine
