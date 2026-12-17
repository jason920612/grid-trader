// GridTrader route C - M4-A unknown-order probing & resolution (see unknown_orders.hpp).
#include "engine/unknown_orders.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/bot_legs.hpp"
#include "engine/close_out.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/sync_slices.hpp"
#include "engine/tentative_price.hpp"
#include "market/tick_size.hpp"

#include <algorithm>
#include <map>

namespace gt::engine {
namespace {

using core::OrderStatus;

constexpr const char* kFreezeKv = "manual_unknown_freeze_keys";

Px abs_px(Px p) { return p.is_negative() ? -p : p; }

struct Pair {
    bool exact_tag{false};
    Px diff;
    std::size_t order_idx;
    std::size_t trade_idx;
};

std::vector<std::string> load_freeze_keys_ordered(EngineContext& ctx) {
    std::vector<std::string> out;
    const auto raw = ctx.db().get_kv(kFreezeKv);
    if (!raw) return out;
    const Json j = Json::parse(*raw, nullptr, false);
    if (j.is_discarded() || !j.is_array()) {
        log_event(core::LogLevel::Error, "corrupt_kv_row", {{"key", kFreezeKv}});
        return out;
    }
    std::set<std::string> seen;
    for (const auto& v : j) {
        if (v.is_string()) {
            const std::string k = v.get<std::string>();
            if (seen.insert(k).second) out.push_back(k);
        }
    }
    return out;
}

}  // namespace

std::string unknown_group_key(const storage::OrderRecord& o) {
    const std::string et = o.submitted_et_date.value_or(o.created_at.size() >= 10 ? o.created_at.substr(0, 10) : o.created_at);
    return core::text::ascii_upper(o.symbol) + ":" + std::string(core::to_string(o.action)) + ":" +
           std::to_string(o.quantity.count()) + ":" + et;
}

std::set<std::string> manual_unknown_freeze_keys(EngineContext& ctx) {
    const auto ordered = load_freeze_keys_ordered(ctx);
    return std::set<std::string>(ordered.begin(), ordered.end());
}

void record_manual_unknown_freeze_key(EngineContext& ctx, const storage::OrderRecord& o) {
    // P1-03: maintain insertion-order FIFO (never alphabetical eviction that deletes 0050/2330/AAPL keys first).
    auto v = load_freeze_keys_ordered(ctx);
    const std::string key = unknown_group_key(o);
    v.erase(std::remove(v.begin(), v.end(), key), v.end());
    v.push_back(key);
    if (v.size() > 200) v.erase(v.begin(), v.end() - 200);
    Json arr = Json::array();
    for (const auto& k : v) arr.push_back(k);
    ctx.db().set_kv(kFreezeKv, storage::codec::python_json_dumps(arr), ctx.now_iso());
}

std::vector<EngineEvent> reconcile_unknown_orders(EngineContext& ctx, bool throw_on_trade_error,
                                                  bool* out_had_errors, RecoveredReports* deferred) {
    // V-P0-02: strand re-entrancy guard — never re-enter while an outer pairing loop is active!
    if (ctx.runtime().in_reconcile_unknown) return {};
    struct ReentryGuard {
        bool& flag;
        explicit ReentryGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~ReentryGuard() { flag = false; }
    } guard(ctx.runtime().in_reconcile_unknown);
    std::vector<EngineEvent> evs;
    const auto freeze = manual_unknown_freeze_keys(ctx);
    std::vector<storage::OrderRecord> unlinked;
    std::set<std::string> seen_ids;
    auto consider = [&](storage::OrderRecord o) {
        const bool st = o.status == OrderStatus::PendingSubmit || o.status == OrderStatus::Unknown || o.status == OrderStatus::NeedsReview;
        if (st && o.broker_order_id.empty() && !o.manual_fill_reversed &&
            freeze.count(unknown_group_key(o)) == 0 && seen_ids.insert(o.id).second) {
            unlinked.push_back(std::move(o));
        }
    };
    for (auto& o : ctx.db().list_open_orders_safe().valid) consider(std::move(o));
    for (auto& o : ctx.db().list_needs_review_orders_safe().valid) consider(std::move(o));
    if (unlinked.empty()) return evs;
    std::vector<broker::BrokerTradeStatus> trades;
    try {
        trades = ctx.broker().list_all_trades();
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "list_all_trades_failed", {{"error", std::string(e.what())}});
        if (throw_on_trade_error) throw;
        return evs;
    }
    if (ctx.broker().has_incomplete_batch()) {
        if (out_had_errors) *out_had_errors = true;
        return evs;  // uniqueness of an unbound candidate depends on the whole list
    }
    if (trades.empty()) return evs;
    // P1-03 + R9-07: allow cross-day recycled broker_order_id ONLY when every prior owner is terminal on a proven
    // different trading day (never blindly blocked by yesterday's settled row, and never double-bound on same day!).
    const bool is_tw = ctx.market() == core::Market::TW;
    const auto trade_date_iso = [&](const broker::BrokerTradeStatus& tr) -> std::string {
        if (tr.order_datetime_ms) {
            const auto civil = is_tw ? core::to_taipei(*tr.order_datetime_ms).local.date
                                     : core::to_new_york(*tr.order_datetime_ms).local.date;
            return core::to_iso(civil);
        }
        // NEW-R12-P3-3: align trade_date_ymd fallback with R11-04 when order_datetime_ms is absent!
        if (tr.trade_date_ymd.size() == 10 && tr.trade_date_ymd[4] == '-' && tr.trade_date_ymd[7] == '-') {
            return tr.trade_date_ymd;
        }
        return {};
    };
    std::vector<broker::BrokerTradeStatus> free_trades;
    for (auto& t : trades) {
        if (t.broker_order_id.empty() || t.identity_conflict || t.deal_conflict) continue;
        bool known_conflict = false;
        try {
            known_conflict = has_conflicting_broker_id_owner(ctx, t.broker_order_id, {}, trade_date_iso(t));
        } catch (const std::exception&) {
            known_conflict = true;  // corrupt existing row with this broker_order_id -> fail-closed, never double-bind
            // R8-20: propagate DB read error so outer sync_broker_orders NEVER acks a clean recovery watermark!
            if (out_had_errors != nullptr) *out_had_errors = true;
            if (throw_on_trade_error) throw;
        }
        if (!known_conflict) free_trades.push_back(std::move(t));
    }
    const std::string today = ctx.session().et_date_str;
    std::vector<Pair> pairs;
    std::map<std::size_t, std::vector<std::pair<Px, std::size_t>>> by_order, by_trade;
    for (std::size_t oi = 0; oi < unlinked.size(); ++oi) {
        const auto& o = unlinked[oi];
        const auto o_date = order_session_date(ctx, o);
        const bool same_day_order = !today.empty() && o_date && core::to_iso(*o_date) == today;
        // V-P1-07: tighten non-tagged LMT matching tolerance to 1 exchange tick (never ±1%).
        const Px tol = is_tw ? market::tw_tick_size(o.limit_price, market::is_tw_etf(o.symbol))
                             : market::us_tick_size(o.limit_price);
        const std::string want_tag = is_tw ? broker::tw_order_custom_field(o.id) : std::string();
        const auto created_ms = core::parse_iso8601_utc_ms(o.created_at, core::NaiveTz::Utc);
        for (std::size_t ti = 0; ti < free_trades.size(); ++ti) {
            const auto& t = free_trades[ti];
            if (t.symbol != o.symbol || t.action != o.action || t.order_qty != o.quantity) continue;
            if (!ctx.profile().paper && !broker_trade_affirmatively_owns_order(ctx, o, t)) continue;
            // P1-03: enforce order_type & tif compatibility when broker reports them
            if (t.order_type && *t.order_type != o.order_type) continue;
            if (t.tif) {
                storage::TifType o_tif = o.tif;
                try {
                    o_tif = normalize_tif_for_market(ctx.market(), o.tif);
                } catch (const std::exception&) {
                    o_tif = o.tif;
                }
                if (*t.tif != o_tif && *t.tif != o.tif) continue;
            }
            // P1-03: enforce custom_field correlation tag on TW when broker carries one
            const bool exact_tag = is_tw && !want_tag.empty() && !t.custom_field.empty() && t.custom_field == want_tag;
            if (is_tw && !t.custom_field.empty() && !exact_tag) continue;
            // V-P1-07: Fail-Closed for non-tagged matching: require same trading session date (blocks stale cross-day
            // ETF NeedsReview hijacking), refuse untagged TW broker-app orders (V-P1-16 guarantees TW custom_field),
            // and require BOTH order/trade timestamps present within [-15s, +180s].
            if (!exact_tag) {
                if (!same_day_order) continue;
                if (is_tw && !want_tag.empty()) continue;
                if (!t.order_datetime_ms || !created_ms) continue;
                const std::int64_t dt_ms = *t.order_datetime_ms - *created_ms;
                if (dt_ms < -15'000 || dt_ms > 180'000) continue;
            }
            Px diff;
            if (exact_tag) {
                diff = Px{};
            } else if (o.order_type == storage::OrderKind::Lmt) {
                // P1-03: NEVER wildcard-match a missing-limit (market) broker trade onto a limit order
                if (!t.limit_price || !t.limit_price->is_positive()) continue;
                diff = abs_px(*t.limit_price - o.limit_price);
                if (diff > tol) continue;
            } else {
                // V-P1-07: MKT fuzzy matching requires the broker trade to explicitly report OrderKind::Mkt
                if (!t.order_type || *t.order_type != storage::OrderKind::Mkt) continue;
                diff = t.limit_price ? abs_px(*t.limit_price - o.limit_price) : Px{};
            }
            pairs.push_back({exact_tag, diff, oi, ti});
            by_order[oi].emplace_back(diff, ti);
            by_trade[ti].emplace_back(diff, oi);
        }
    }
    std::stable_sort(pairs.begin(), pairs.end(), [](const Pair& a, const Pair& b) {
        if (a.exact_tag != b.exact_tag) return a.exact_tag > b.exact_tag;
        return a.diff < b.diff;
    });
    std::set<std::size_t> used_o, used_t;
    RecoveredReports local;
    auto& bound = deferred ? *deferred : local;
    const Px cent = Px::from_raw(100);
    for (const Pair& p : pairs) {
        if (used_o.count(p.order_idx) != 0 || used_t.count(p.trade_idx) != 0) continue;
        if (!p.exact_tag) {
            const bool tie_o = std::any_of(by_trade[p.trade_idx].begin(), by_trade[p.trade_idx].end(), [&](const auto& c) {
                return c.second != p.order_idx && used_o.count(c.second) == 0 && abs_px(c.first - p.diff) <= cent;
            });
            const bool tie_t = std::any_of(by_order[p.order_idx].begin(), by_order[p.order_idx].end(), [&](const auto& c) {
                return c.second != p.trade_idx && used_t.count(c.second) == 0 && abs_px(c.first - p.diff) <= cent;
            });
            if (tie_o || tie_t) continue;  // ambiguous: left for manual review
        }
        used_o.insert(p.order_idx);
        used_t.insert(p.trade_idx);
        const std::string oid = unlinked[p.order_idx].id;
        const auto& t = free_trades[p.trade_idx];
        // V-P0-02: reload fresh DB row inside atomic() so stale snapshots can NEVER overwrite settled fills!
        std::optional<storage::OrderRecord> bound_row;
        const std::string t_date = trade_date_iso(t);
        ctx.db().atomic([&] {
            auto cur = ctx.db().get_order_by_id(oid);
            if (!cur || !cur->broker_order_id.empty()) return;
            const bool ok_st = cur->status == OrderStatus::PendingSubmit || cur->status == OrderStatus::Unknown ||
                               cur->status == OrderStatus::NeedsReview;
            if (!ok_st) return;
            if (has_conflicting_broker_id_owner(ctx, t.broker_order_id, cur->id, t_date)) return;
            cur->broker_order_id = t.broker_order_id;
            cur->updated_at = ctx.now_iso();
            cur->note += " | 自動對帳綁定券商單號 " + t.broker_order_id;
            ctx.db().save_order(*cur);
            // Binding establishes identity only. The status update below must prove acceptance.
            set_bot_leg_status(ctx, *cur, LegStatus::Unknown, t.broker_order_id);
            bound_row = std::move(*cur);
        });
        if (!bound_row) continue;
        ctx.touch();
        Json bp = Json::object();
        bp["order"] = order_json(*bound_row);
        bp["broker_order_id"] = t.broker_order_id;
        bp["order_id"] = bound_row->id;
        bp["symbol"] = bound_row->symbol;
        bp["message"] = "已綁定券商單號 " + t.broker_order_id + "，正在核對委託狀態。";
        evs.push_back(make_event("unknown_order_bound", std::move(bp)));
        ctx.emit(evs.back());
        // Already dispatched cleanly by ctx.emit (critical recovery kind -> Telegram); prevent caller ctx.notify(evs) duplicate.
        evs.back().payload["_notified"] = true;
        bound.emplace(oid, t);
    }
    if (!deferred) {
        std::vector<const broker::BrokerTradeStatus*> batch;
        for (const auto& [id, update] : bound) batch.push_back(&update);
        if (!apply_sync_batch(ctx, batch, evs) && out_had_errors) *out_had_errors = true;
        finish_recovered_orders(ctx, bound, evs, out_had_errors);
    }
    return evs;
}

void finish_recovered_orders(EngineContext& ctx, const RecoveredReports& bound, std::vector<EngineEvent>& evs,
                             bool* out_had_errors) {
    // Keep one notification for working orders. Never suppress fill or review events.
    if (bound.empty()) return;
    for (const auto& [cid, report] : bound) {
        auto binding = std::find_if(evs.begin(), evs.end(), [&](const auto& ev) {
            return ev.type == "unknown_order_bound" && ev.payload.at("order_id") == cid;
        });
        if (binding != evs.end()) {
            const auto reconciled = std::find_if(binding + 1, evs.end(), [&](const auto& ev) {
                return ev.type == "order_reconciled" && ev.payload.at("order").at("id") == cid;
            });
            if (reconciled != evs.end()) {
                binding->payload["order"] = reconciled->payload.at("order");
                evs.erase(reconciled);
            }
        }
        // Kill/user cancel sweeps may poll recursively. Run them only after settlement.
        auto fresh = ctx.db().get_order_by_id(cid);
        if (!fresh || core::is_terminal(fresh->status) || fresh->broker_order_id.empty()) continue;
        bool kill_active = ctx.kill().latched();
        if (!kill_active) {
            try {
                kill_active = ctx.kill().is_active();
            } catch (const std::exception&) {
                kill_active = true;  // fail closed
            }
        }
        if (kill_active || fresh->user_cancel_requested) {
            if (!fresh->user_cancel_requested) {
                fresh->user_cancel_requested = true;
                fresh->updated_at = ctx.now_iso();
                ctx.db().save_order(*fresh);
            }
            const std::string why = kill_active ? "急停期間自動補撤延遲綁定之在途委託"
                                                : "自動補撤使用者先前已請求撤銷之延遲綁定委託";
            try {
                auto c = request_cancel_order(ctx, fresh->id, why);
                for (auto& ce : c.events) evs.push_back(std::move(ce));
            } catch (const std::exception& e) {
                if (out_had_errors != nullptr) *out_had_errors = true;
                log_event(core::LogLevel::Error, "late_bound_cancel_failed",
                          {{"order_id", fresh->id}, {"broker_order_id", fresh->broker_order_id}, {"error", std::string(e.what())}});
            }
        }
    }
}

}  // namespace gt::engine
