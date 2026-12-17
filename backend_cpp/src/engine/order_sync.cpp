// GridTrader route C - M4-A periodic broker order sync (see order_sync.hpp).
#include "engine/order_sync.hpp"
#include "engine/reconcile.hpp"

#include "broker/paper_broker.hpp"
#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/bot_legs.hpp"
#include "engine/close_out.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/intents.hpp"
#include "engine/manual_orders.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_gateway.hpp"
#include "engine/order_updates.hpp"
#include "engine/sync_slices.hpp"
#include "engine/tentative_price.hpp"
#include "engine/working_evidence.hpp"
#include "engine/unknown_orders.hpp"
#include "market/tick_size.hpp"
#include "storage/codec_common.hpp"

#include <algorithm>
#include <set>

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

// M5-Fix P1-C + R10-07 + R12-03: stamp working rollover evidence ONLY when broker affirmatively proves ownership & no quarantine!
void stamp_seen_working(EngineContext& ctx, const std::vector<storage::OrderRecord>& synced,
                        const std::map<std::string, std::vector<broker::BrokerTradeStatus>>& updates_multi) {
    const bool req_day = !ctx.profile().paper;
    for (const auto& o : synced) {
        const auto it = updates_multi.find(o.broker_order_id);
        if (it == updates_multi.end() || core::is_terminal(o.status) || !intent_seen_tracked(ctx, o)) continue;
        if (ctx.db().get_kv("unverified_cancel:" + o.id).has_value() ||
            ctx.db().get_kv("identity_conflict:" + o.id).has_value()) {
            continue;
        }
        for (const auto& st_obj : it->second) {
            if (!is_affirmatively_working_trade(st_obj) || st_obj.filled_qty >= o.quantity ||
                st_obj.filled_qty < o.filled_quantity) continue;
            const auto current = ctx.db().get_order_by_id(o.id);
            if (!current || (current->status != core::OrderStatus::Submitted &&
                             current->status != core::OrderStatus::PartiallyFilled) ||
                current->filled_quantity != st_obj.filled_qty || outstanding_evidence(ctx, *current)) continue;
            if (!broker_trade_affirmatively_owns_order(ctx, o, st_obj, req_day)) continue;
            stamp_intent_seen_working(ctx, *current);
            break;
        }
    }
}

}  // namespace

std::vector<EngineEvent> sync_broker_orders(EngineContext& ctx, bool periodic, bool throw_on_sync_error, bool* out_had_errors,
                                            bool sweep_dup_cancels) {
    bool local_err = false;
    if (out_had_errors != nullptr) *out_had_errors = false;
    auto mark_err = [&] {
        if (!local_err && !ctx.profile().paper)
            invalidate_reconciliation(ctx, "委託同步未完成，庫存尚未核實。請重新同步。");
        local_err = true;
        if (out_had_errors != nullptr) *out_had_errors = true;
    };
    const std::int64_t sync_gen = ctx.broker().session_generation();
    const bool in_resync_window = ctx.broker().session_connected_for_recovery() && !ctx.broker().is_healthy();
    std::vector<EngineEvent> evs;
    bool incomplete_batch = false;
    RecoveredReports recovered;
    flush_unsent_rollbacks(ctx);
    rehydrate_paper(ctx);
    try {
        bool rec_err = false;
        append(evs, reconcile_unknown_orders(ctx, true, &rec_err, &recovered));
        if (rec_err) mark_err();  // R7-25: propagate internal reconcile_unknown_orders errors into local_err!
    } catch (const std::exception&) {
        mark_err();
        // list_all_trades refuses an incomplete list. Still settle independently verified IDs.
        incomplete_batch = ctx.broker().has_incomplete_batch();
        if (!incomplete_batch) {
            if (throw_on_sync_error) throw;
            return evs;
        }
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
    const std::string today = ctx.session().et_date_str;
    std::vector<std::string> ids;
    std::set<std::string> seen_ids;
    if (!ctx.profile().paper && !today.empty()) {
        // A push is only a hint. The ledger validates ownership and trading day, including on forced syncs.
        const auto& state = ctx.runtime();
        ids = ctx.db().filled_broker_ids_on(today, state.filled_watch_cursor, state.pushed_fill_ids);
        seen_ids.insert(ids.begin(), ids.end());
    }
    const auto watched = ids.size();
    for (const auto& o : to_sync) {
        const std::string& bid = o.broker_order_id;
        if (bid.empty() || bid.rfind("MANUAL-", 0) == 0 || bid.rfind("REJ-", 0) == 0) continue;
        if (periodic && core::is_terminal(o.status) && !o.tentative_fill_price) {
            const std::string ord_date = o.effective_et_date.value_or(o.submitted_et_date.value_or(""));
            if (!today.empty() && !ord_date.empty() && ord_date < today) continue;
        }
        if (seen_ids.insert(bid).second) ids.push_back(bid);
    }
    // P1-06 + M11: keep deals_gross_pending:<oid> across trading days, but throttle prior-day orders to 10 min on
    // periodic polls so vanished old orders do not trigger full order.sync storms every 2 s!
    bool refresh = !periodic;
    try {
        const std::int64_t mono_now = ctx.mono_ms();
        auto& dp_polls = ctx.runtime().deals_pending_last_poll_mono;
        for (const auto& [k, _] : ctx.db().list_kv_prefix("deals_gross_pending:")) {
            const std::string oid = k.substr(20);
            const auto o = ctx.db().get_order_by_id(oid);
            if (!o || o->broker_order_id.empty() || o->broker_order_id.rfind("MANUAL-", 0) == 0 ||
                o->broker_order_id.rfind("REJ-", 0) == 0) {
                if (!o || (!o->tentative_fill_price && !o->pricing_requires_deals)) ctx.db().delete_kv(k);
                dp_polls.erase(oid);
                continue;
            }
            const std::string ord_date = o->effective_et_date.value_or(o->submitted_et_date.value_or(""));
            const bool old_day = !today.empty() && !ord_date.empty() && ord_date < today;
            if (periodic && old_day) {
                if (const auto pit = dp_polls.find(oid); pit != dp_polls.end() && mono_now - pit->second < 600'000) {
                    continue;
                }
                dp_polls[oid] = mono_now;
            }
            if (o->status == core::OrderStatus::NeedsReview) refresh = true;
            if (seen_ids.insert(o->broker_order_id).second) ids.push_back(o->broker_order_id);
        }
    } catch (const std::exception& e) {
        mark_err();  // R7-25: never silently ignore deals_gross_pending prefix query errors!
        log_event(core::LogLevel::Error, "deals_gross_pending_list_failed", {{"error", std::string(e.what())}});
    }
    std::map<std::string, std::vector<broker::BrokerTradeStatus>> updates_multi;
    std::set<std::string> queried_bids;
    bool did_broker_order_query = false;
    if (!ids.empty()) {
        try {
            updates_multi = ctx.broker().sync_open_orders_multi(ids, refresh);
            did_broker_order_query = true;
            queried_bids.insert(ids.begin(), ids.end());
        } catch (const std::exception& e) {
            mark_err();
            bool broker_connected = false;
            try {
                broker_connected = ctx.broker().get_status().connected;
            } catch (const std::exception&) {
                broker_connected = false;
            }
            const auto level = ((periodic || throw_on_sync_error) && broker_connected) ? core::LogLevel::Warn
                                                                                       : core::LogLevel::Error;
            log_event(level, "sync_open_orders_failed",
                      {{"error", std::string(e.what())}, {"periodic", periodic}, {"broker_connected", broker_connected}});
            if (throw_on_sync_error) throw;
            return evs;
        }
    } else if (in_resync_window || ctx.broker().capture_report_watermark().has_value()) {
        try {
            (void)ctx.broker().list_all_trades();
            did_broker_order_query = true;
        } catch (const std::exception& e) {
            mark_err();
            log_event(core::LogLevel::Warn, "sync_empty_wm_refresh_failed", {{"error", std::string(e.what())}});
            if (throw_on_sync_error) throw;
            return evs;
        }
    }
    // Advance once, only after the RPC succeeded. A priority ID must not skip the next ordinary page.
    if (!ctx.profile().paper && !today.empty()) {
        auto& state = ctx.runtime();
        for (std::size_t i = 0; i < watched; ++i) {
            if (!state.pushed_fill_ids.contains(ids[i])) state.filled_watch_cursor = ids[i];
        }
        state.pushed_fill_ids.clear();
    }
    // Keep the evidence for this exact batch even if a later per-order refresh succeeds.
    incomplete_batch = incomplete_batch || ctx.broker().has_incomplete_batch();
    if (incomplete_batch) mark_err();
    const auto verified_wm = did_broker_order_query ? ctx.broker().capture_report_watermark() : std::nullopt;
    const bool tw_mkt = ctx.profile().tw();
    // A targeted poll can omit a newly closed order or contain only yesterday's recycled ID.
    // Use the binding evidence once, preferring a fresh equivalent or advancing report.
    for (const auto& [oid, report] : recovered) {
        auto& rows = updates_multi[report.broker_order_id];
        const auto it = std::find_if(rows.begin(), rows.end(), [&](const auto& u) {
            const auto match = match_broker_order(ctx, u);
            return match.order && match.order->id == oid && !match.date_contradiction;
        });
        if (it == rows.end()) rows.push_back(report);
        else if (!it->identity_conflict && !it->deal_conflict && !it->price_conflict &&
                 !it->cancel_evidence_conflict && !it->deal_data_anomaly &&
                 (it->filled_qty < report.filled_qty ||
                  (it->filled_qty == report.filled_qty && it->deals.empty() && !report.deals.empty() &&
                   it->status == report.status))) *it = report;
        if (seen_ids.insert(report.broker_order_id).second) ids.push_back(report.broker_order_id);
    }
    std::vector<const broker::BrokerTradeStatus*> to_apply;
    for (const auto& id : ids) {
        const auto it = updates_multi.find(id);
        if (it == updates_multi.end() || it->second.empty()) continue;
        // R10-07: when multiple distinct-day trades share broker_order_id, settle ONLY rows matching a local order's
        // trading date (unless none match, in which case pass all so genuine date contradictions still quarantine!).
        if (it->second.size() == 1U) {
            to_apply.push_back(&it->second.front());
        } else {
            const auto local_ords = ctx.db().list_orders_by_broker_id(id);
            const auto start = to_apply.size();
            for (const auto& cand : it->second) {
                if (cand.identity_conflict) { to_apply.push_back(&cand); continue; }
                std::string uday;
                if (cand.order_datetime_ms) {
                    uday = core::to_iso(tw_mkt ? core::to_taipei(*cand.order_datetime_ms).local.date
                                               : core::to_new_york(*cand.order_datetime_ms).local.date);
                } else if (cand.trade_date_ymd.size() == 10) {
                    uday = cand.trade_date_ymd;
                }
                bool hits_local = false;
                for (const auto& lo : local_ords) {
                    const std::string eff = lo.effective_et_date.value_or("");
                    const std::string sub = lo.submitted_et_date.value_or("");
                    if (uday.empty() || (eff.empty() && sub.empty()) ||
                        (eff.size() >= 10 && eff.substr(0, 10) == uday) ||
                        (sub.size() >= 10 && sub.substr(0, 10) == uday)) {
                        hits_local = true; break;
                    }
                }
                if (hits_local) to_apply.push_back(&cand);
            }
            if (to_apply.size() == start) {
                for (const auto& cand : it->second) to_apply.push_back(&cand);
            }
        }
    }
    if (!apply_sync_batch(ctx, to_apply, evs)) mark_err();
    bool cancel_failed = false;
    finish_recovered_orders(ctx, recovered, evs, &cancel_failed);
    if (cancel_failed) mark_err();
    try {
        append(evs, reconcile_unknown_comps(ctx));
    } catch (const std::exception& e) {
        mark_err();
        log_event(core::LogLevel::Error, "reconcile_unknown_comps_failed", {{"error", std::string(e.what())}});
    }
    if (periodic) stamp_seen_working(ctx, to_sync, updates_multi);
    try {
        if (!incomplete_batch) append(evs, run_session_closeout(ctx));
    } catch (const std::exception& e) {
        mark_err();
        log_event(core::LogLevel::Error, "session_closeout_failed", {{"error", std::string(e.what())}});
    }
    if (sweep_dup_cancels) {
        try {
            append(evs, retry_stuck_cancels_multi(ctx, updates_multi));
        } catch (const std::exception& e) {
            mark_err();
            log_event(core::LogLevel::Error, "retry_stuck_cancels_failed", {{"error", std::string(e.what())}});
        }
    }
    // P1-5: sweep durable dup_cancel:* markers until every duplicate child is terminal (guarded against cancel re-entry).
    thread_local bool in_dup_sweep = false;
    if (sweep_dup_cancels && !in_dup_sweep) {
        struct SweepGuard {
            bool& f;
            ~SweepGuard() { f = false; }
        } guard{in_dup_sweep};
        in_dup_sweep = true;
        try {
            append(evs, retry_cycle_cancels(ctx));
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
                    mark_err();
                    log_event(core::LogLevel::Error, "dup_cancel_sweep_failed", {{"order_id", cid_oid}, {"error", std::string(ce.what())}});
                }
            }
        } catch (const std::exception& e) {
            mark_err();
            log_event(core::LogLevel::Error, "dup_cancel_prefix_failed", {{"error", std::string(e.what())}});
        }
    }
    const auto has_day_match = [&](const storage::OrderRecord& o) -> bool {
        const auto it = updates_multi.find(o.broker_order_id);
        if (it == updates_multi.end()) return false;
        const std::string eff = o.effective_et_date.value_or("");
        const std::string sub = o.submitted_et_date.value_or("");
        for (const auto& cand : it->second) {
            if (cand.identity_conflict) return true;
            std::string uday;
            if (cand.order_datetime_ms) {
                uday = core::to_iso(tw_mkt ? core::to_taipei(*cand.order_datetime_ms).local.date
                                           : core::to_new_york(*cand.order_datetime_ms).local.date);
            } else if (cand.trade_date_ymd.size() == 10) {
                uday = cand.trade_date_ymd;
            }
            if (uday.empty() || (eff.empty() && sub.empty()) ||
                (eff.size() >= 10 && eff.substr(0, 10) == uday) ||
                (sub.size() >= 10 && sub.substr(0, 10) == uday)) {
                return true;
            }
        }
        return false;
    };
    // H9 + P2-07 + R10-07: require ALL today's active working orders to be accounted for on their session day before
    // acknowledging native SSE report recovery (even on ordinary healthy SSE gaps, not only during reconnect resync!).
    bool missing_active_working = false;
    for (const auto& o : to_sync) {
        const std::string& bid = o.broker_order_id;
        if (bid.empty() || bid.rfind("MANUAL-", 0) == 0 || bid.rfind("REJ-", 0) == 0 || core::is_terminal(o.status)) continue;
        if (o.status == core::OrderStatus::Submitted || o.status == core::OrderStatus::PartiallyFilled ||
            o.status == core::OrderStatus::CancelPending) {
            if (!in_resync_window && order_session_closed(ctx, o)) continue;
            if (!has_day_match(o)) missing_active_working = true;
        }
    }
    if (in_resync_window && missing_active_working) mark_err();
    incomplete_batch = incomplete_batch || ctx.broker().has_incomplete_batch();
    if (incomplete_batch) mark_err();
    else append(evs, detect_vanished_orders_multi(ctx, updates_multi));
    if (periodic) sweep_intent_seen_working(ctx);  // M5-Fix P1-C: no stamp outlives its working order
    // D11/D12 + H20 + R7-26 + AG-P2-2: clear >= 36h prior-day non-tentative deals_gross_pending ONLY when this exact
    // order was ACTUALLY queried in this clean poll (not skipped by 10-min throttle) and confirmed absent from broker!
    if (periodic && !local_err && !in_resync_window && did_broker_order_query) {
        const std::int64_t now_utc = ctx.now_ms();
        for (const auto& [k, ts_val] : ctx.db().list_kv_prefix("deals_gross_pending:")) {
            const auto o = ctx.db().get_order_by_id(k.substr(20));
            if (!o) {
                ctx.db().delete_kv(k);
                continue;
            }
            if (o->tentative_fill_price || o->pricing_requires_deals || !core::is_terminal(o->status) ||
                outstanding_evidence(ctx, *o)) continue;
            const std::string ord_date = o->effective_et_date.value_or(o->submitted_et_date.value_or(""));
            if (today.empty() || ord_date.empty() || !(ord_date < today)) continue;
            if (o->broker_order_id.empty() || queried_bids.count(o->broker_order_id) == 0U) continue;
            if (has_day_match(*o)) continue;
            const auto ts_ms = core::parse_iso8601_utc_ms(ts_val, core::NaiveTz::RejectNaive);
            if (ts_ms && now_utc - *ts_ms >= 36LL * 3600LL * 1000LL) ctx.db().delete_kv(k);
        }
    }
    // H9 + P2-07 + R7-25: acknowledge ONLY a genuinely queried & error-free batch (verified_wm is nullopt on Python/Mock).
    if (!local_err && !missing_active_working && did_broker_order_query) {
        ctx.broker().acknowledge_order_sync_clean_wm(sync_gen, verified_wm);
    }
    // Also recover durable ACKs and fills outside the broker polling window.
    if (!local_err) recover_deferred_t1_plans(ctx);
    return evs;
}

namespace {

std::string norm_match_sym(std::string_view raw, bool tw) {
    std::string s = core::text::ascii_upper(core::text::py_strip(raw));
    if (tw) {
        for (const std::string_view suf : {std::string_view(".TWO"), std::string_view(".TW")}) {
            if (s.size() > suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0) {
                return s.substr(0, s.size() - suf.size());
            }
        }
    }
    return s;
}

}  // namespace

bool broker_order_fields_match(const storage::OrderRecord& o, const broker::BrokerTradeStatus& u, bool tw) {
    return (u.symbol.empty() || norm_match_sym(u.symbol, tw) == norm_match_sym(o.symbol, tw)) &&
           ((!u.has_action && u.symbol.empty()) || u.action == o.action) &&
           (!u.order_qty.is_positive() || u.order_qty == o.quantity);
}

bool broker_trade_affirmatively_owns_order(EngineContext& ctx, const storage::OrderRecord& o,
                                           const broker::BrokerTradeStatus& u, bool require_proven_day) {
    if (u.identity_conflict || u.deal_conflict ||
        (!o.broker_order_id.empty() && u.broker_order_id != o.broker_order_id)) return false;
    const bool tw = ctx.profile().tw();
    if (u.symbol.empty() || norm_match_sym(u.symbol, tw) != norm_match_sym(o.symbol, tw)) return false;
    if (!u.has_action || u.action != o.action) return false;
    if (!u.order_qty.is_positive() || u.order_qty != o.quantity) return false;
    std::string uday;
    if (u.order_datetime_ms) {
        uday = core::to_iso(tw ? core::to_taipei(*u.order_datetime_ms).local.date
                               : core::to_new_york(*u.order_datetime_ms).local.date);
    }
    if (!u.trade_date_ymd.empty()) {
        if (!core::parse_iso_date(u.trade_date_ymd) || (!uday.empty() && uday != u.trade_date_ymd)) return false;
        uday = u.trade_date_ymd;
    }
    if (uday.empty()) return !require_proven_day;
    const std::string eff = o.effective_et_date.value_or("");
    const std::string sub = o.submitted_et_date.value_or("");
    if (eff.size() >= 10 || sub.size() >= 10) {
        return (eff.size() >= 10 && eff.substr(0, 10) == uday) ||
               (sub.size() >= 10 && sub.substr(0, 10) == uday);
    }
    if (const auto sd = order_session_date(ctx, o)) return core::to_iso(*sd) == uday;
    return !require_proven_day;
}

BrokerOrderMatch match_broker_order(EngineContext& ctx, const broker::BrokerTradeStatus& upd) {
    BrokerOrderMatch res;
    auto cands = ctx.db().list_orders_by_broker_id(upd.broker_order_id);
    if (cands.empty()) {
        if (auto by_id = ctx.db().get_order_by_id(upd.broker_order_id)) cands.push_back(std::move(*by_id));
    }
    if (cands.empty()) return res;
    const bool tw = ctx.profile().tw();
    std::string upd_date;
    if (upd.order_datetime_ms) {
        const auto civil = tw ? core::to_taipei(*upd.order_datetime_ms).local.date
                              : core::to_new_york(*upd.order_datetime_ms).local.date;
        upd_date = core::to_iso(civil);
    } else if (upd.trade_date_ymd.size() == 10) {
        upd_date = upd.trade_date_ymd;
    }
    const auto date_matches = [&](const storage::OrderRecord& o) -> bool {
        if (upd_date.empty()) return true;
        const std::string eff = o.effective_et_date.value_or("");
        const std::string sub = o.submitted_et_date.value_or("");
        if (eff.empty() && sub.empty()) return true;
        return (eff.size() >= 10 && eff.substr(0, 10) == upd_date) ||
               (sub.size() >= 10 && sub.substr(0, 10) == upd_date);
    };
    const auto ident_matches = [&](const storage::OrderRecord& o) -> bool {
        return broker_order_fields_match(o, upd, tw);
    };
    if (cands.size() == 1U) {
        if (!date_matches(cands[0])) {
            res.date_contradiction = true;
            if (!core::is_terminal(cands[0].status) || cands[0].tentative_fill_price) res.order = std::move(cands[0]);
            return res;
        }
        res.order = std::move(cands[0]);
        return res;
    }
    std::vector<storage::OrderRecord> date_ok;
    for (auto& o : cands) {
        if (date_matches(o)) date_ok.push_back(std::move(o));
    }
    if (date_ok.empty()) {
        res.date_contradiction = true;
        for (const auto& o : cands) {
            if (!core::is_terminal(o.status)) res.ambiguous_open.push_back(o);
        }
        res.ambiguous = !res.ambiguous_open.empty();
        return res;
    }
    // R7-07: when broker report lacks a parseable date and multiple local candidates (e.g. yesterday terminal +
    // today active) share broker_order_id AND identity, NEVER blindly attach stale fill to today's active order!
    if (upd_date.empty() && date_ok.size() > 1U) {
        std::vector<storage::OrderRecord> all_id_ok;
        for (const auto& o : date_ok) {
            if (ident_matches(o)) all_id_ok.push_back(o);
        }
        if (all_id_ok.size() >= 2U) {
            res.ambiguous = true;
            for (const auto& o : all_id_ok) {
                if (!core::is_terminal(o.status) || o.tentative_fill_price) res.ambiguous_open.push_back(o);
            }
            if (res.ambiguous_open.empty()) {
                for (const auto& o : date_ok) {
                    if (!core::is_terminal(o.status) || o.tentative_fill_price) res.ambiguous_open.push_back(o);
                }
            }
            return res;
        }
    }
    std::vector<storage::OrderRecord> active;
    for (const auto& o : date_ok) {
        if (!core::is_terminal(o.status) || o.tentative_fill_price) active.push_back(o);
    }
    if (active.size() == 1U) {
        res.order = std::move(active[0]);
        return res;
    }
    if (active.size() > 1U) {
        std::vector<storage::OrderRecord> id_ok;
        for (const auto& o : active) {
            if (ident_matches(o)) id_ok.push_back(o);
        }
        if (id_ok.size() == 1U) {
            res.order = std::move(id_ok[0]);
            return res;
        }
        res.ambiguous = true;
        res.ambiguous_open = id_ok.size() >= 2U ? std::move(id_ok) : std::move(active);
        return res;
    }
    std::vector<storage::OrderRecord> term_ok;
    for (const auto& o : date_ok) {
        if (ident_matches(o)) term_ok.push_back(o);
    }
    if (term_ok.size() == 1U) res.order = std::move(term_ok[0]);
    return res;
}

std::vector<std::string> pending_price_finalization_orders(
    EngineContext& ctx, const std::optional<std::string>& bot_id, const std::string& symbol, bool custom_etf_only) {
    std::vector<std::string> out;
    std::set<std::string> seen;
    const std::string sym_up = core::text::ascii_upper(core::text::py_strip(symbol));
    const auto matches_owner = [&](const storage::OrderRecord& o) -> bool {
        if (custom_etf_only) {
            return bot_id && o.bot_id == bot_id && o.leg_type == storage::LegType::CustomEtf;
        }
        if (bot_id && !bot_id->empty()) {
            return o.bot_id == bot_id && o.leg_type != storage::LegType::CustomEtf &&
                   o.leg_type != storage::LegType::Spot;
        }
        const bool is_manual = !o.bot_id || o.bot_id->empty() || o.leg_type == storage::LegType::Spot;
        return is_manual && (sym_up.empty() || core::text::ascii_upper(o.symbol) == sym_up);
    };
    const auto add_if = [&](const storage::OrderRecord& o) {
        if (!matches_owner(o)) return;
        const std::string tag = o.broker_order_id.empty() ? o.id : o.broker_order_id;
        if (seen.insert(o.id).second) out.push_back(tag);
    };
    const std::string cutoff = core::format_iso_utc(ctx.now_ms() - 5 * core::kMsPerDay);
    for (const auto& o : ctx.db().list_orders_needing_sync_safe(cutoff).valid) {
        if (o.tentative_fill_price && o.filled_quantity.is_positive()) add_if(o);
    }
    for (const auto& [k, _] : ctx.db().list_kv_prefix("deals_gross_pending:")) {
        if (const auto o = ctx.db().get_order_by_id(k.substr(20))) add_if(*o);
    }
    return out;
}

void assert_no_pending_price_finalization(EngineContext& ctx, const std::optional<std::string>& bot_id,
                                          const std::string& symbol, bool custom_etf_only, std::string_view owner_zh) {
    const auto pend = pending_price_finalization_orders(ctx, bot_id, symbol, custom_etf_only);
    if (pend.empty()) return;
    std::string ids;
    for (std::size_t i = 0; i < pend.size(); ++i) ids += (i > 0 ? ", " : "") + pend[i];
    throw EngineError(std::string(owner_zh) + "仍有 " + std::to_string(pend.size()) + " 筆已成交委託尚待券商確認最終成交明細均價（" +
                      ids + "），系統將在明細同步完成後自動解除；為避免移轉或刪除造成成本錯位，請稍候再試。");
}

std::optional<EngineEvent> quarantine_ambiguous_broker_orders(
    EngineContext& ctx, const std::string& broker_order_id, const std::vector<storage::OrderRecord>& open_cands,
    std::vector<std::function<void()>>* post_commit) {
    const std::string now = ctx.now_iso();
    std::optional<EngineEvent> last_ev;
    for (auto o : open_cands) {
        if (o.status == core::OrderStatus::NeedsReview) {
            ctx.db().set_kv("identity_conflict:" + o.id, "ambiguous_broker_id", now);
            continue;
        }
        const std::string reason =
            "券商回報無法唯一對應本機委託（編號 " + broker_order_id +
            "），可能涉及跨日重複編號或多筆同號委託。已暫停自動入帳及撤單，請核對交易日期、標的與成交紀錄";
        ctx.db().atomic([&] {
            set_status(o, core::OrderStatus::NeedsReview);
            o.updated_at = now;
            o.note += " | " + reason;
            ctx.db().save_order(o);
            set_bot_leg_status(ctx, o, LegStatus::Unknown);
            ctx.db().set_kv("identity_conflict:" + o.id, "ambiguous_broker_id", now);
        });
        ctx.touch();
        EngineEvent ev = make_event("order_needs_review", Json{{"order", order_json(o)}, {"reason", reason}});
        if (post_commit != nullptr) {
            post_commit->push_back([&ctx, ev] { ctx.emit_and_notify(ev); });
        } else {
            ctx.emit_and_notify(ev);
            ev.payload["_notified"] = true;
        }
        last_ev = std::move(ev);
    }
    return last_ev;
}

bool has_conflicting_broker_id_owner(EngineContext& ctx, const std::string& broker_order_id,
                                     const std::string& self_order_id, const std::string& target_date_iso,
                                     std::string* out_conflict_id) {
    if (broker_order_id.empty()) return false;
    const auto owners = ctx.db().list_orders_by_broker_id(broker_order_id);
    for (const auto& sib : owners) {
        if (sib.id == self_order_id) continue;
        if (!core::is_terminal(sib.status)) {
            if (out_conflict_id != nullptr) *out_conflict_id = sib.id;
            return true;
        }
        std::set<std::string> sib_dates;
        if (sib.effective_et_date && sib.effective_et_date->size() >= 10) sib_dates.insert(sib.effective_et_date->substr(0, 10));
        if (sib.submitted_et_date && sib.submitted_et_date->size() >= 10) sib_dates.insert(sib.submitted_et_date->substr(0, 10));
        if (sib_dates.empty()) {
            if (const auto d = order_session_date(ctx, sib)) sib_dates.insert(core::to_iso(*d));
        }
        if (target_date_iso.size() < 10 || sib_dates.empty() || sib_dates.count(target_date_iso.substr(0, 10)) != 0) {
            if (out_conflict_id != nullptr) *out_conflict_id = sib.id;
            return true;
        }
    }
    return false;
}

void handle_broker_order_callback(EngineContext& ctx, const broker::BrokerTradeStatus& upd) {
    try {
        // Hints are consumed only by the owning actor. The next sync validates the ID against the session ledger.
        auto& hints = ctx.runtime().pushed_fill_ids;
        if (!ctx.profile().paper && !upd.broker_order_id.empty() && hints.size() < 128U) hints.insert(upd.broker_order_id);
        std::vector<EngineEvent> events;
        (void)apply_sync_batch(ctx, {&upd}, events);
        for (const auto& ev : events) if (!ev.payload.value("_notified", false)) ctx.notify({ev});
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "order_callback_failed", {{"broker_order_id", upd.broker_order_id}, {"error", std::string(e.what())}});
    }
}

}  // namespace gt::engine
