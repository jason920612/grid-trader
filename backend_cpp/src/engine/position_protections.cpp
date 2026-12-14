// GridTrader route C - Manual position TP / SL / Trailing trigger evaluator
// (see position_protections.hpp and position_protections_reconcile.cpp).
#include "engine/position_protections_internal.hpp"

#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/disposition.hpp"
#include "engine/manual_orders.hpp"
#include "engine/order_guards.hpp"
#include "engine/reservations.hpp"
#include "engine/spot_orders.hpp"
#include "market/reject_classifier.hpp"
#include "storage/codec_comp.hpp"

#include <algorithm>

namespace gt::engine {
namespace pprot_detail {

// Compute remaining desired sell shares for `rule` (before capping by live free_manual_sell_shares).
Shares desired_sell_shares(const PositionProtectionPlan& plan, const PositionProtectionRule& rule, Shares held_shares) {
    // Audit P1-2: cap desired sell shares strictly by actual `held_shares` so partial manual sells never leave
    // phantom residual targets that liquidate newly bought shares or inflate next-day T+0 comp rows.
    if (rule.target_shares.is_positive()) {
        return min_shares(max_shares(rule.target_shares - rule.prior_filled_shares, Shares{}), held_shares);
    }
    if (rule.qty_mode == ProtectionQtyMode::Shares) {
        return min_shares(max_shares(rule.qty_shares - rule.prior_filled_shares, Shares{}), held_shares);
    }
    const Ratio k100 = Ratio::from_units(100);
    if (rule.qty_pct >= k100) return held_shares;  // 100% targets the full remaining manual position

    const Shares base = plan.base_shares.is_positive() ? plan.base_shares : held_shares;
    const std::int64_t raw_floor =
        core::mul_div_or_throw(base.count(), rule.qty_pct.raw(), 100 * Ratio::kScale, core::Round::Floor);
    Shares want = Shares::of(std::max<std::int64_t>(raw_floor, 1));

    // P1-1: only aggregate same-generation rules (never cross-round historical Filled rules!) and bound rounding-dust
    // absorption strictly to exact 100% same-generation percentage tiers (<= same_gen_pct_rules shares).
    const bool side = is_tp_side(rule.kind);
    Ratio side_pct_sum;
    int other_active = 0;
    std::int64_t pct_rule_count = 0;
    Shares same_side_committed;
    for (const auto& other : plan.rules) {
        if (other.plan_generation != rule.plan_generation) continue;
        if (is_tp_side(other.kind) != side) continue;
        if (other.status == ProtectionStatus::Cancelled || other.status == ProtectionStatus::Failed) continue;
        if (other.qty_mode == ProtectionQtyMode::Percent) {
            side_pct_sum += other.qty_pct;
            ++pct_rule_count;
        }
        if (other.id == rule.id) continue;
        if (other.status == ProtectionStatus::Active) ++other_active;
        if (other.status == ProtectionStatus::Filled) {
            same_side_committed = same_side_committed + other.filled_shares;
        } else if (other.status == ProtectionStatus::Triggered) {
            const Shares est = other.target_shares.is_positive()
                                   ? other.target_shares
                                   : (other.qty_mode == ProtectionQtyMode::Shares
                                          ? other.qty_shares
                                          : Shares::of(core::mul_div_or_throw(base.count(), other.qty_pct.raw(),
                                                                              100 * Ratio::kScale, core::Round::Floor)));
            same_side_committed = same_side_committed + max_shares(est, other.filled_shares);
        }
    }
    if (other_active == 0 && side_pct_sum == k100) {
        const Shares remainder = max_shares(base - same_side_committed, Shares{});
        const Shares max_dust_boost = want + Shares::of(std::max<std::int64_t>(pct_rule_count, 1));
        if (remainder.is_positive()) want = max_shares(want, min_shares(remainder, max_dust_boost));
    }
    return min_shares(max_shares(want - rule.prior_filled_shares, Shares{}), held_shares);
}

}  // namespace pprot_detail

namespace {

using core::OrderStatus;
using storage::OrderKind;
using namespace pprot_detail;

bool rule_triggers(const PositionProtectionRule& r, Px eval_price) noexcept {
    if (r.status != ProtectionStatus::Active || !eval_price.is_positive()) return false;
    switch (r.kind) {
        case ProtectionKind::TakeProfit: return r.trigger_price.is_positive() && eval_price >= r.trigger_price;
        case ProtectionKind::StopLoss: return r.trigger_price.is_positive() && eval_price <= r.trigger_price;
        case ProtectionKind::TrailingStop: return r.trigger_price.is_positive() && eval_price <= r.trigger_price;
        case ProtectionKind::TrailingProfit:
            return r.trailing_armed && r.trigger_price.is_positive() && eval_price <= r.trigger_price;
    }
    return false;
}

// Crash-recovery dedup (Audit P2-1 & P2-2): relink non-rejected broker orders or deterministic TW comp row for this attempt.
bool relink_existing_attempt(EngineContext& ctx, const std::string& sym, PositionProtectionRule& r, Shares remaining_want,
                             const std::string& now) {
    bool found_any = false;
    r.linked_order_ids.clear();
    if (const auto replay = replay_legs(ctx, rule_idem_key(r), remaining_want, true);
        replay && replay->contains("split_orders") && (*replay)["split_orders"].is_array()) {
        for (const auto& o : (*replay)["split_orders"]) {
            const std::string oid = o.value("id", std::string());
            if (oid.empty()) continue;
            const auto rec = ctx.db().get_order_by_id(oid);
            if (rec && rec->status == OrderStatus::Rejected) continue;  // Audit P2-1: ignore rejected single-leg rows
            r.linked_order_ids.push_back(oid);
            found_any = true;
        }
    }
    std::string cid = rule_comp_id(r);
    if (const auto comp = ctx.db().get_compensation_order(cid)) {
        // Follow any -rem chain so a crash after partial comp execution relinks the active tail.
        for (int hop = 0; hop < 16; ++hop) {
            const std::string rem_id = cid + "-rem";
            if (!ctx.db().get_compensation_order(rem_id).has_value()) break;
            cid = rem_id;
        }
        r.linked_comp_id = cid;
        found_any = true;
    }
    if (!found_any) return false;
    if (!r.target_shares.is_positive()) {
        const auto p = ctx.db().get_manual_position(sym);
        const Shares held = p ? p->shares : Shares{};
        r.target_shares = r.prior_filled_shares + (held.is_positive() ? min_shares(remaining_want, held) : remaining_want);
    }
    r.status = ProtectionStatus::Triggered;
    if (!r.triggered_at) r.triggered_at = now;
    r.updated_at = now;
    (void)reconcile_triggered_rule(ctx, sym, r, now);
    return true;
}

// V-P0-03: merge defer_qty into an already-open Queued next-day comp row instead of creating a second row and
// orphaning the prior linked_comp_id (prevents 150%-200% TW mixed T+0/T+1 oversell). Returns {comp, is_newly_created}.
std::pair<storage::QueuedCompensationOrder, bool> prepare_tw_t1_comp(EngineContext& ctx, PositionProtectionRule& rp,
                                                                     const std::string& sym, Shares defer_qty,
                                                                     Px eval_price,
                                                                     const market::MarketSessionInfo& session,
                                                                     const std::string& now) {
    if (rp.linked_comp_id && !rp.linked_comp_id->empty()) {
        if (auto existing = ctx.db().get_compensation_order(*rp.linked_comp_id);
            existing && existing->status == core::CompStatus::Queued) {
            existing->quantity = existing->quantity + defer_qty;
            existing->original_trigger_price = r2(eval_price);
            existing->reason += "（當日剩餘鎖倉股數合併累加 +" + std::to_string(defer_qty.count()) + " 股）";
            existing->note = existing->reason;
            return {std::move(*existing), false};
        }
    }
    const std::string cid = rule_comp_id(rp);
    if (auto existing = ctx.db().get_compensation_order(cid)) {
        rp.linked_comp_id = existing->id;
        return {std::move(*existing), false};
    }
    auto c = build_tw_t1_comp(ctx, rp, sym, defer_qty, eval_price, session, now);
    rp.linked_comp_id = c.id;
    return {std::move(c), true};
}

void notify_rule_blocked(EngineContext& ctx, const std::string& sym, const PositionProtectionRule& r, Px eval_price,
                         std::vector<EngineEvent>& events) {
    Json bp = Json::object();
    bp["symbol"] = sym;
    bp["rule_id"] = r.id;
    bp["label"] = r.label;
    bp["kind"] = std::string(to_string(r.kind));
    bp["eval_price"] = px_json(eval_price);
    bp["reason"] = r.last_error;
    if (auto ev = emit_throttled(ctx, "pprot_blocked:" + sym + ":" + r.id,
                                 make_event("position_protection_blocked", std::move(bp)), kBlockedNotifyThrottleMs, true)) {
        events.push_back(std::move(*ev));
    }
}

}  // namespace

std::vector<EngineEvent> evaluate_position_protections(EngineContext& ctx, OrderGateway& gw, const std::string& only_symbol) {
    // V-P1-16: defense-in-depth — never mutate protection HWM, OCO-cancel TP orders, or queue T+0 comps before startup recovery finishes.
    if (!ctx.recovery_complete()) return {};
    std::vector<EngineEvent> events = reconcile_position_protections(ctx, only_symbol);
    const storage::AppSettings s = ctx.settings();
    if (ctx.kill().latched() || ctx.kill().is_active(s.kill_switch)) return events;

    const std::string filter = std::string(core::text::py_strip(core::text::ascii_upper(only_symbol)));
    std::vector<PositionProtectionPlan> plans;
    if (!filter.empty()) {
        if (auto p = get_position_protection(ctx, filter)) plans.push_back(std::move(*p));
    } else {
        plans = list_position_protections(ctx);
    }
    if (plans.empty()) return events;

    const AccountProfile& prof = ctx.profile();
    const bool tw = ctx.market() == core::Market::TW;
    const market::MarketSessionInfo session = ctx.session(&s);
    const bool can_eval_now = prof.paper ? !ctx.must_queue_for_rth(session, s)
                                         : (session.is_rth && !ctx.must_queue_for_rth(session, s));
    if (!can_eval_now) return events;

    const std::string now = ctx.now_iso();
    const std::string cur(prof.cur());

    for (auto& plan : plans) {
        if (ctx.kill().latched()) return events;  // P1-06: re-check latch before each symbol plan
        const bool needs_eval = std::any_of(plan.rules.begin(), plan.rules.end(), [](const PositionProtectionRule& r) {
            if (r.status == ProtectionStatus::Active) return true;
            return r.status == ProtectionStatus::Triggered && !is_tp_side(r.kind) && !r.linked_order_ids.empty() &&
                   !r.chase_reprice_pending && r.chase_reprice_count < kMaxSlChaseReprices;
        });
        if (!needs_eval) continue;

        const auto pos = ctx.db().get_manual_position(plan.symbol);
        if (!pos || !pos->shares.is_positive()) continue;
        // P1-12 + V-P1-08: freeze manual position protections on owner-scoped TW corporate-action exit-freeze
        if (tw && corp_action_exit_frozen(ctx, prot_exit_freeze_key(plan.symbol))) continue;

        const auto quote = safe_quote(ctx, plan.symbol);
        if (!quote) continue;
        const bool strict_tradable = quote_tradable(ctx, *quote, session.is_rth);
        bool ok = strict_tradable;
        if (!ok && quote_exit_tradable(ctx, *quote, session)) ok = true;
        if (!ok) continue;
        if (!tw && !prof.paper && !us_exit_trigger_ok(ctx, *quote, session)) continue;

        const Px eval_price = quote->price;
        if (!eval_price.is_positive()) continue;

        // 0. Audit P2-5: chase-reprice stale resting stop-side protective-LMT orders before evaluating active rules.
        chase_stale_sl_limits(ctx, plan, eval_price, events, now);

        bool plan_dirty = false;
        bool plan_rev_changed = false;  // Audit R3 P2-1: only bump plan.updated_at on status/structure changes, not HWM/error ticks.
        // 1. Update trailing state (arming & high-water mark ratcheting) ONLY on strictly tradable quotes (V-P1-11).
        if (strict_tradable) {
            for (auto& r : plan.rules) {
                if (r.status != ProtectionStatus::Active) continue;
                if (r.kind == ProtectionKind::TrailingProfit) {
                    if (!r.trailing_armed && (!r.activation_price.is_positive() || eval_price >= r.activation_price)) {
                        r.trailing_armed = true;
                        r.high_water_mark = r2(eval_price);
                        r.trigger_price = round_market_price(ctx, scale_pct(r.high_water_mark, r.trailing_pct, false, core::Round::Floor),
                                                             plan.symbol, core::Round::Floor, false, std::nullopt);
                        r.updated_at = now;
                        plan_dirty = true;
                        Json ap = Json::object();
                        ap["symbol"] = plan.symbol;
                        ap["rule_id"] = r.id;
                        ap["label"] = r.label;
                        ap["eval_price"] = px_json(eval_price);
                        ap["trigger_price"] = px_json(r.trigger_price);
                        events.push_back(make_event("position_protection_armed", std::move(ap)));
                        ctx.emit(events.back());
                    } else if (r.trailing_armed && eval_price > r.high_water_mark) {
                        r.high_water_mark = r2(eval_price);
                        r.trigger_price = round_market_price(ctx, scale_pct(r.high_water_mark, r.trailing_pct, false, core::Round::Floor),
                                                             plan.symbol, core::Round::Floor, false, std::nullopt);
                        r.updated_at = now;
                        plan_dirty = true;
                    }
                } else if (r.kind == ProtectionKind::TrailingStop) {
                    if (!r.trailing_armed || eval_price > r.high_water_mark) {
                        r.trailing_armed = true;
                        r.high_water_mark = r2(eval_price);
                        r.trigger_price = round_market_price(ctx, scale_pct(r.high_water_mark, r.trailing_pct, false, core::Round::Floor),
                                                             plan.symbol, core::Round::Floor, false, std::nullopt);
                        r.updated_at = now;
                        plan_dirty = true;
                    }
                }
            }
        }

        // 2. Determine deterministic trigger evaluation order by rule_id: Stop-Loss side first, then Take-Profit side.
        std::vector<std::string> eval_order;
        eval_order.reserve(plan.rules.size());
        for (const auto& r : plan.rules) {
            if (r.status == ProtectionStatus::Active) eval_order.push_back(r.id);
        }
        std::stable_sort(eval_order.begin(), eval_order.end(), [&](const std::string& a_id, const std::string& b_id) {
            const auto* a = find_rule_mut(plan, a_id);
            const auto* b = find_rule_mut(plan, b_id);
            if (!a || !b) return false;
            const bool a_tp = is_tp_side(a->kind);
            const bool b_tp = is_tp_side(b->kind);
            if (a_tp != b_tp) return !a_tp;
            return a_tp ? (a->trigger_price < b->trigger_price) : (a->trigger_price > b->trigger_price);
        });

        for (const std::string& rule_id : eval_order) {
            auto* rp = find_rule_mut(plan, rule_id);
            if (!rp || !rule_triggers(*rp, eval_price)) continue;
            // V-P1-11: take-profit rules require strictly tradable quotes (never fire TP on exit-only fallback quotes).
            if (!strict_tradable && is_tp_side(rp->kind)) continue;
            if (iso_in_future(ctx, rp->next_retry_at)) continue;

            const auto fresh_pos = ctx.db().get_manual_position(plan.symbol);
            const Shares held = fresh_pos ? fresh_pos->shares : Shares{};
            if (!held.is_positive()) {
                // D03-P2-3: cancel any lingering linked next-day T+0 comp before closing an Active rule on zero position.
                if (rp->linked_comp_id && !rp->linked_comp_id->empty()) {
                    try {
                        (void)cancel_compensation_order(ctx, *rp->linked_comp_id);
                    } catch (const std::exception&) {
                    }
                    rp->linked_comp_id.reset();
                }
                rp->status = ProtectionStatus::Cancelled;
                rp->completed_at = now;
                rp->updated_at = now;
                rp->last_error = "手動持倉已歸零，自動結案";
                plan_dirty = true;
                plan_rev_changed = true;
                continue;
            }

            Shares remaining_want = desired_sell_shares(plan, *rp, held);
            // P1-10 Path A + V-P1-09 + V-P0-03 + V-P0-01: reconcile ANY terminal linked comp (Executed/Failed/Expired/Cancelled)
            // via relink_active_rule_orphans so Unknown/Filled child orders are NEVER dropped before double-selling!
            bool has_open_t0_comp = false;
            if (rp->linked_comp_id && !rp->linked_comp_id->empty()) {
                if (const auto qc = ctx.db().get_compensation_order(*rp->linked_comp_id)) {
                    if (qc->status == core::CompStatus::Queued || qc->status == core::CompStatus::Processing ||
                        qc->status == core::CompStatus::RestingLimit) {
                        has_open_t0_comp = true;
                        remaining_want = max_shares(remaining_want - qc->quantity, Shares{});
                    } else {
                        if (relink_active_rule_orphans(ctx, plan, *rp, now)) {
                            plan_dirty = true;
                            plan_rev_changed = true;
                        }
                        if (rp->status != ProtectionStatus::Active) continue;
                    }
                }
            }
            if (!remaining_want.is_positive()) {
                if (has_open_t0_comp) {
                    rp->status = ProtectionStatus::Triggered;
                    rp->completed_at.reset();
                    rp->last_error = "當日可賣股數已處理完成，持續追蹤次一交易日 T+0 鎖倉預約單";
                } else {
                    rp->status = ProtectionStatus::Filled;
                    rp->completed_at = now;
                }
                rp->updated_at = now;
                plan_dirty = true;
                plan_rev_changed = true;
                continue;
            }

            if (relink_existing_attempt(ctx, plan.symbol, *rp, remaining_want, now)) {
                plan_dirty = true;
                plan_rev_changed = true;
                continue;
            }

            Shares free = free_manual_sell_shares(ctx, plan.symbol);
            // Audit P1-3 + D03-P2-5: persist any pending HWM/plan updates BEFORE OCO reload so HWM is never discarded!
            if (!is_tp_side(rp->kind) && free < remaining_want) {
                if (plan_dirty) {
                    ctx.db().atomic([&] { save_plan_now(ctx, plan, plan_rev_changed); });
                    ctx.touch();
                    plan_dirty = false;
                    plan_rev_changed = false;
                }
                const bool oco_attempted = release_tp_shares_for_sl(ctx, plan, events, now);
                if (oco_attempted) {
                    rp = find_rule_mut(plan, rule_id);
                    if (!rp || rp->status != ProtectionStatus::Active) continue;
                    free = free_manual_sell_shares(ctx, plan.symbol);
                    if (!free.is_positive()) {
                        const std::string wait_msg = "已自動撤銷止盈掛單，待券商確認釋放股數後立即送出止損";
                        if (rp->last_error != wait_msg) {
                            rp->last_error = wait_msg;
                            rp->updated_at = now;
                            plan_dirty = true;
                        }
                        notify_rule_blocked(ctx, plan.symbol, *rp, eval_price, events);
                        continue;
                    }
                }
            }

            if (!free.is_positive()) {
                if (tw) {
                    // V-05: cap next-day deferral strictly to unreserved T+0-locked shares (never swallow yesterday's free shares!)
                    const Shares locked = t0_locked(ctx, T0Owner{std::nullopt, true, std::nullopt, plan.symbol});
                    const ManualSellReservations msr = reserved_manual_sell_split(ctx, plan.symbol);
                    const Shares unreserved = max_shares(held - msr.total, Shares{});
                    const Shares t0_unres = max_shares(locked - msr.future, Shares{});
                    const Shares defer_qty = min_shares(remaining_want, min_shares(unreserved, t0_unres));
                    if (defer_qty.is_positive()) {
                        if (ctx.kill().latched()) return events;  // P1-06: never enqueue T+0 comp after late kill latch
                        auto [c, is_new] = prepare_tw_t1_comp(ctx, *rp, plan.symbol, defer_qty, eval_price, session, now);
                        if (!rp->target_shares.is_positive()) rp->target_shares = rp->prior_filled_shares + remaining_want;
                        rp->status = ProtectionStatus::Triggered;
                        rp->triggered_price = r2(eval_price);
                        rp->triggered_at = now;
                        rp->updated_at = now;
                        rp->last_error = "當日買進股數次一交易日 08:30 起可賣，已排入預約出場佇列";
                        // Audit P2-2 + V-P0-03: save/merge comp row and protection plan atomically in one transaction.
                        ctx.db().atomic([&] {
                            ctx.db().save_compensation_order(c, now);
                            save_plan_now(ctx, plan, true);
                        });
                        ctx.touch();
                        plan_dirty = false;
                        plan_rev_changed = false;
                        if (is_new) {
                            Json qp = Json::object();
                            qp["compensation"] = storage::codec::encode_comp(c);
                            EngineEvent qev = make_event("compensation_queued", std::move(qp));
                            ctx.emit(qev);
                            events.push_back(std::move(qev));
                        }
                        continue;
                    }
                }
                // Audit P2-7: surface share-starvation error and emit throttled blocked alert (without bumping revision).
                const std::string starved_msg =
                    "觸發" + kind_zh(rp->kind) + "但無可賣手動股數（可能由其他委託圈存中），待釋放後重試";
                if (rp->last_error != starved_msg) {
                    rp->last_error = starved_msg;
                    rp->updated_at = now;
                    plan_dirty = true;
                }
                notify_rule_blocked(ctx, plan.symbol, *rp, eval_price, events);
                continue;
            }

            const Shares exec_qty = min_shares(remaining_want, free);
            if (!exec_qty.is_positive()) continue;

            if (ctx.kill().latched()) return events;  // P1-06: re-check latch before disposition reserve or submit
            if (tw) {
                const ReserveResult rr = ensure_disposition_sell_reserve(ctx, plan.symbol, exec_qty);
                if (!rr.ok) {
                    rp->next_retry_at = core::format_iso_utc(ctx.now_ms() + kDispositionRetryDelayMs);
                    rp->last_error = disposition_reserve_failed_text(plan.symbol, rr.message);
                    rp->updated_at = now;
                    plan_dirty = true;
                    continue;
                }
            }

            if (plan_dirty) {
                ctx.db().atomic([&] { save_plan_now(ctx, plan, plan_rev_changed); });
                ctx.touch();
                plan_dirty = false;
                plan_rev_changed = false;
            }

            const bool use_raw_mkt = (rp->exec_type == ProtectionExecType::Market) && !tw;
            const OrderKind okind = use_raw_mkt ? OrderKind::Mkt : OrderKind::Lmt;
            Px limit;
            if (!use_raw_mkt) {
                const Ratio slip = (rp->exec_type == ProtectionExecType::Market)
                                       ? core::max_of(rp->slippage_pct, kTwMarketFloorSlipPct)
                                       : rp->slippage_pct;
                limit = round_market_price(ctx, scale_pct(eval_price, slip, false, core::Round::Floor), plan.symbol,
                                           core::Round::Ceil, true, core::Action::Sell);
                if (!limit.is_positive()) {
                    rp->next_retry_at = core::format_iso_utc(ctx.now_ms() + kTransientRetryDelayMs);
                    rp->last_error = "無法計算有效賣出限價，稍後重試";
                    rp->updated_at = now;
                    plan_dirty = true;
                    continue;
                }
            }

            storage::OrderRecord base;
            base.leg_type = storage::LegType::Spot;
            base.bot_name = "持倉止盈止損";
            base.symbol = plan.symbol;
            base.action = core::Action::Sell;
            base.order_type = okind;
            base.tif = default_tif(ctx);
            base.note = "[自動" + kind_zh(rp->kind) + " " + rp->label + "] 觸發價 " + cur + fmt2(rp->trigger_price) +
                        " · 市價 " + cur + fmt2(eval_price);

            // V-P1-12: durably lock target_shares BEFORE submit_split_order() so a mid-split crash never truncates target_shares.
            const bool pre_locked_target = !rp->target_shares.is_positive();
            if (pre_locked_target) {
                rp->target_shares = rp->prior_filled_shares + remaining_want;
                ctx.db().atomic([&] { save_plan_now(ctx, plan, false); });
                ctx.touch();
            }

            const auto legs = plan_legs(ctx, core::Action::Sell, exec_qty, plan.symbol, limit, eval_price, true);
            const Json res = submit_split_order(ctx, gw, base, legs, OrderOrigin::Spot, rule_idem_key(*rp));
            const std::int64_t sent_q = res.value("sent_quantity", std::int64_t{0});
            const bool is_unk = res.value("unknown", false);

            rp->linked_order_ids.clear();
            if (res.contains("split_orders") && res["split_orders"].is_array()) {
                for (const auto& o : res["split_orders"]) {
                    const std::string oid = o.value("id", std::string());
                    if (!oid.empty()) rp->linked_order_ids.push_back(oid);
                }
            }

            if (sent_q > 0 || is_unk) {
                if (!rp->target_shares.is_positive()) rp->target_shares = rp->prior_filled_shares + remaining_want;
                rp->status = ProtectionStatus::Triggered;
                rp->triggered_price = r2(eval_price);
                rp->triggered_at = now;
                rp->last_error.clear();
                rp->updated_at = now;

                // Audit P2-3 + V-P1-12: on TW mixed free + T+0-locked holdings, atomically queue the T+0-locked remainder
                // (if kill latched, skip ONLY queuing extra_comp — NEVER skip persisting Triggered + linked_order_ids!).
                std::optional<storage::QueuedCompensationOrder> extra_comp;
                bool extra_comp_new = false;
                if (tw && remaining_want > Shares::of(sent_q)) {
                    const auto post_sub_pos = ctx.db().get_manual_position(plan.symbol);
                    const Shares post_held = post_sub_pos ? post_sub_pos->shares : Shares{};
                    const ManualSellReservations post_msr = reserved_manual_sell_split(ctx, plan.symbol);
                    const Shares post_locked = t0_locked(ctx, T0Owner{std::nullopt, true, std::nullopt, plan.symbol});
                    const Shares unres = max_shares(post_held - post_msr.total, Shares{});
                    const Shares locked_unres = min_shares(unres, max_shares(post_locked - post_msr.future, Shares{}));
                    const Shares defer_qty = min_shares(remaining_want - Shares::of(sent_q), locked_unres);
                    if (defer_qty.is_positive() && !ctx.kill().latched()) {
                        auto [c, is_new] = prepare_tw_t1_comp(ctx, *rp, plan.symbol, defer_qty, eval_price, session, now);
                        extra_comp_new = is_new;
                        extra_comp = std::move(c);
                        rp->last_error = "可賣股數已送單，當日買進股數已排入次一交易日 08:30 起出場";
                    } else if (defer_qty.is_positive() && ctx.kill().latched()) {
                        rp->last_error = "可賣股數已送單；緊急停止已鎖定，未再排入次日 T+0 預約單";
                    }
                }

                // Persist comp (new or merged), reconcile against committed state, and save plan in ONE atomic transaction!
                ctx.db().atomic([&] {
                    if (extra_comp) ctx.db().save_compensation_order(*extra_comp, now);
                    (void)reconcile_triggered_rule(ctx, plan.symbol, *rp, now);
                    save_plan_now(ctx, plan);
                });
                ctx.touch();
                plan_dirty = false;

                if (extra_comp && extra_comp_new) {
                    Json qp = Json::object();
                    qp["compensation"] = storage::codec::encode_comp(*extra_comp);
                    EngineEvent qev = make_event("compensation_queued", std::move(qp));
                    ctx.emit(qev);
                    events.push_back(std::move(qev));
                }
                Json tp = Json::object();
                tp["symbol"] = plan.symbol;
                tp["rule"] = encode_protection_rule(*rp);
                tp["eval_price"] = px_json(eval_price);
                tp["sent_quantity"] = sent_q;
                events.push_back(make_event("position_protection_triggered", std::move(tp)));
                ctx.emit_and_notify(events.back());
            } else {
                if (pre_locked_target && !rp->prior_filled_shares.is_positive() && (!rp->linked_comp_id || rp->linked_comp_id->empty())) {
                    rp->target_shares = Shares{};
                }
                const auto& cats = res.contains("rejected_categories") ? res["rejected_categories"] : Json::array();
                const bool counting = !cats.empty() && market::is_counting_rejection(
                                                           core::parse_enum<core::RejectCategory>(cats.front().get<std::string>())
                                                               .value_or(core::RejectCategory::Other));
                rp->linked_order_ids.clear();
                rp->trigger_attempt += 1;
                rp->last_error = res.value("message", std::string("委託未送出或遭拒單"));
                rp->updated_at = now;
                bool became_failed = false;
                if (counting) {
                    rp->consecutive_rejects += 1;
                    if (rp->consecutive_rejects >= kMaxConsecutiveRejects) {
                        // V-P1-11: if a next-day T+0 comp is still open on this rule, keep tracking it as Triggered
                        // instead of detaching into Failed (prevents silent orphan execution next trading morning).
                        bool has_open_comp = false;
                        if (rp->linked_comp_id && !rp->linked_comp_id->empty()) {
                            if (const auto qc = ctx.db().get_compensation_order(*rp->linked_comp_id);
                                qc && (qc->status == core::CompStatus::Queued || qc->status == core::CompStatus::Processing ||
                                       qc->status == core::CompStatus::RestingLimit)) {
                                has_open_comp = true;
                            }
                        }
                        if (has_open_comp) {
                            rp->status = ProtectionStatus::Triggered;
                            rp->next_retry_at.reset();
                            rp->last_error = "當日股數連續遭拒達上限，改維持追蹤已排隊之次日 T+0 預約賣單：" + rp->last_error;
                        } else {
                            rp->status = ProtectionStatus::Failed;
                            rp->completed_at = now;
                            became_failed = true;
                        }
                    } else {
                        rp->next_retry_at = core::format_iso_utc(ctx.now_ms() + kTransientRetryDelayMs);
                    }
                } else {
                    rp->next_retry_at = core::format_iso_utc(ctx.now_ms() + kTransientRetryDelayMs);
                }
                ctx.db().atomic([&] { save_plan_now(ctx, plan); });
                ctx.touch();
                plan_dirty = false;
                if (became_failed) {
                    Json fp = Json::object();
                    fp["symbol"] = plan.symbol;
                    fp["rule_id"] = rp->id;
                    fp["label"] = rp->label;
                    fp["kind"] = std::string(to_string(rp->kind));
                    fp["eval_price"] = px_json(eval_price);
                    fp["reason"] = "連續遭拒達 " + std::to_string(rp->consecutive_rejects) + " 次，規則已失效：" + rp->last_error;
                    EngineEvent fev = make_event("position_protection_failed", std::move(fp));
                    ctx.emit_and_notify(fev);
                    events.push_back(std::move(fev));
                }
            }
        }

        // If position is now 0 after synchronous paper fills, close any remaining Active rules cleanly.
        const auto post_pos = ctx.db().get_manual_position(plan.symbol);
        if (!post_pos || !post_pos->shares.is_positive()) {
            for (auto& r : plan.rules) {
                if (r.status == ProtectionStatus::Active) {
                    if (r.linked_comp_id && !r.linked_comp_id->empty()) {
                        try {
                            (void)cancel_compensation_order(ctx, *r.linked_comp_id);
                        } catch (const std::exception&) {
                        }
                        r.linked_comp_id.reset();
                    }
                    r.status = ProtectionStatus::Cancelled;
                    r.completed_at = now;
                    r.updated_at = now;
                    r.last_error = "手動持倉已歸零，自動結案";
                    plan_dirty = true;
                    plan_rev_changed = true;
                }
            }
        }
        if (plan_dirty) {
            ctx.db().atomic([&] { save_plan_now(ctx, plan, plan_rev_changed); });
            ctx.touch();
        }
    }
    return events;
}

Json delete_position_protection_plan(EngineContext& ctx, const std::string& symbol, bool clear_history) {
    const std::string sym = validate_symbol_for_market(ctx.market(), symbol);
    (void)reconcile_position_protections(ctx, sym);
    const std::string key = pprot_detail::kv_key_for(sym);
    const auto raw_existing = ctx.db().get_kv(key);
    const auto existing = get_position_protection(ctx, sym);
    if (!existing) {
        if (raw_existing) {
            // D06 P1-2 / Rule 6: damaged pos_prot:<sym> rows MUST be deletable (plus orphaned comp-pprot-* rows)
            // so operators are never locked out of re-arming stop-loss protection.
            pprot_detail::cancel_unowned_comps(ctx, sym, {});
            ctx.db().atomic([&] { ctx.db().delete_kv(key); });
            clear_corp_action_exit_freeze(ctx, prot_exit_freeze_key(sym));
            ctx.touch();
            Json ev = Json::object();
            ev["symbol"] = sym;
            ev["action"] = "delete_corrupt";
            ctx.emit(make_event("position_protections_updated", std::move(ev)));
            Json out = Json::object();
            out["ok"] = true;
            out["symbol"] = sym;
            out["removed_active"] = 0;
            out["removed_corrupt"] = true;
            return out;
        }
        Json out = Json::object();
        out["ok"] = true;
        out["symbol"] = sym;
        out["removed_active"] = 0;
        return out;
    }
    PositionProtectionPlan next = *existing;
    next.rules.clear();
    next.updated_at = ctx.now_iso();
    std::int64_t removed = 0;
    std::int64_t kept_inflight = 0;
    for (const auto& r : existing->rules) {
        if (r.status == ProtectionStatus::Active) {
            ++removed;
            continue;
        }
        if (r.status == ProtectionStatus::Triggered) {
            ++kept_inflight;
            next.rules.push_back(r);
            continue;
        }
        if (!clear_history) next.rules.push_back(r);
    }
    // Audit R2 P2-1 + V-P1-11: cancel any open comp-pprot-* rows not owned by kept Triggered rules.
    pprot_detail::cancel_unowned_comps(ctx, sym, next.rules);
    ctx.db().atomic([&] { pprot_detail::save_plan_now(ctx, next, true); });
    clear_corp_action_exit_freeze(ctx, prot_exit_freeze_key(sym));  // V-P1-08: lift manual protection freeze on delete
    ctx.touch();
    Json ev = encode_protection_plan(next);
    ev["action"] = "delete";
    ctx.emit(make_event("position_protections_updated", std::move(ev)));
    Json out = Json::object();
    out["ok"] = true;
    out["symbol"] = sym;
    out["removed_active"] = removed;
    out["kept_inflight"] = kept_inflight;
    out["plan"] = encode_protection_plan(next);
    return out;
}

}  // namespace gt::engine
