// GridTrader route C - Manual position protection reconciliation, OCO cancel-replace, SL chase-reprice, and TW T+0 deferral
// (see position_protections.hpp and position_protections_internal.hpp).
#include "engine/tw_schedule.hpp"
#include "engine/position_protections_internal.hpp"
#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/close_out.hpp"
#include "engine/disposition.hpp"
#include "engine/intents.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/spot_orders.hpp"
#include "engine/reject_backoff.hpp"
#include "market/reject_classifier.hpp"
#include "engine/typhoon.hpp"
#include "storage/codec_common.hpp"

#include <algorithm>

namespace gt::engine {
namespace pprot_detail {

using core::OrderStatus;
using storage::OrderKind;
namespace codec = storage::codec;

std::string kv_key_for(const std::string& symbol) { return std::string(kPositionProtectionKvPrefix) + symbol; }
std::string rule_idem_key(const PositionProtectionRule& r) { return "pprot:" + r.id + ":" + std::to_string(r.trigger_attempt); }
std::string rule_comp_id(const PositionProtectionRule& r) { return "comp-pprot-" + r.id + "-" + std::to_string(r.trigger_attempt); }
std::string kind_zh(ProtectionKind k) {
    switch (k) {
        case ProtectionKind::TakeProfit: return "止盈";
        case ProtectionKind::StopLoss: return "止損";
        case ProtectionKind::TrailingProfit: return "移動止盈";
        case ProtectionKind::TrailingStop: return "移動止損";
    }
    return "出場";
}
bool is_terminal_order(OrderStatus s) noexcept {
    return s == OrderStatus::Filled || s == OrderStatus::Cancelled || s == OrderStatus::Rejected || s == OrderStatus::Expired;
}
void save_plan_now(EngineContext& ctx, PositionProtectionPlan& plan, bool bump_rev) {
    const std::string now = ctx.now_iso();
    if (bump_rev || plan.updated_at.empty()) plan.updated_at = now;
    if (plan.rules.empty()) ctx.db().delete_kv(kv_key_for(plan.symbol));
    else ctx.db().set_kv(kv_key_for(plan.symbol), codec::dump_json(encode_protection_plan(plan)), now);
}
PositionProtectionRule* find_rule_mut(PositionProtectionPlan& plan, const std::string& rule_id) {
    for (auto& r : plan.rules) if (r.id == rule_id) return &r;
    return nullptr;
}

void attach_comp_orders(EngineContext& ctx, PositionProtectionRule& r, const std::string& cid, bool non_rejected_only) {
    for (const auto& o : ctx.db().find_orders_by_comp_id(cid)) {
        if (non_rejected_only && o.status == OrderStatus::Rejected) continue;
        if (std::find(r.linked_order_ids.begin(), r.linked_order_ids.end(), o.id) == r.linked_order_ids.end()) {
            r.linked_order_ids.push_back(o.id);
        }
    }
}

// Reconcile one Triggered rule against both its linked compensation row (if any) and all linked broker orders.
bool reconcile_triggered_rule(EngineContext& ctx, const std::string& sym, PositionProtectionRule& r, const std::string& now) {
    if (r.status != ProtectionStatus::Triggered) return false;
    bool changed = false;
    bool comp_still_open = false;
    bool comp_is_future_queued = false;
    Shares future_comp_qty;
    bool comp_executed = false;
    bool comp_expired = false;
    bool comp_user_cancel = false;
    bool comp_failed = false;
    std::string comp_note;
    const std::string today_str =
        ctx.market() == core::Market::TW ? core::to_iso(core::to_taipei(ctx.now_ms()).local.date)
                                         : core::to_iso(core::to_new_york(ctx.now_ms()).local.date);

    // Audit R2 P2-1 & P3-2: follow any {comp-pprot-...}-rem chain until open or terminal, linking every spawned order leg.
    for (int hop = 0; hop < 16 && r.linked_comp_id && !r.linked_comp_id->empty(); ++hop) {
        const auto c = ctx.db().get_compensation_order(*r.linked_comp_id);
        if (!c) {
            r.linked_comp_id.reset();
            comp_user_cancel = true;
            comp_note = "關聯預約委託已不存在";
            changed = true;
            break;
        }
        if (c->status == core::CompStatus::Queued || c->status == core::CompStatus::Processing ||
            c->status == core::CompStatus::RestingLimit) {
            comp_still_open = true;
            if (c->status == core::CompStatus::Queued && c->target_et_date && *c->target_et_date > today_str) {
                comp_is_future_queued = true;
                future_comp_qty = c->quantity;
            }
            break;
        }
        if (c->status == core::CompStatus::Executed) {
            attach_comp_orders(ctx, r, c->id, false);
            comp_executed = true;
            const std::string rem_id = c->id + "-rem";
            if (ctx.db().get_compensation_order(rem_id).has_value()) {
                r.linked_comp_id = rem_id;
                r.updated_at = now;
                changed = true;
                continue;
            }
            r.linked_comp_id.reset();
            r.updated_at = now;
            changed = true;
            break;
        }
        // V-P0-01: link any non-Rejected child order (Unknown/NeedsReview/Submitted/Filled) before clearing linked_comp_id!
        attach_comp_orders(ctx, r, c->id, c->status != core::CompStatus::Failed);
        if (c->status == core::CompStatus::ExpiredUnfilled) {
            r.linked_comp_id.reset();
            comp_expired = true;
            comp_note = c->resolution_note;
            changed = true;
            break;
        }
        if (c->status == core::CompStatus::CancelledUser || c->status == core::CompStatus::CancelledGapChase ||
            c->status == core::CompStatus::CancelledGapDrop) {
            r.linked_comp_id.reset();
            comp_user_cancel = true;
            comp_note = c->resolution_note;
            changed = true;
            break;
        }
        r.linked_comp_id.reset();
        comp_failed = true;
        comp_note = c->resolution_note;
        changed = true;
        break;
    }

    bool orders_all_terminal = true;
    bool any_rejected = false, permanent = false;
    bool any_natural_expiry = false;
    bool any_user_or_external_cancel = false;
    Shares cur_filled;
    Money cur_val;
    std::string last_note;

    for (const auto& oid : r.linked_order_ids) {
        const auto o = ctx.db().get_order_by_id(oid);
        if (!o) continue;
        if (!is_terminal_order(o->status)) orders_all_terminal = false;
        if (o->filled_quantity.is_positive()) {
            cur_filled = cur_filled + o->filled_quantity;
            if (o->cum_filled_value_usd.is_positive()) {
                cur_val += o->cum_filled_value_usd;
            } else {
                const Px px = (o->fill_price && o->fill_price->is_positive()) ? *o->fill_price : o->limit_price;
                cur_val += notional_4dp(px, o->filled_quantity);
            }
        }
        if (o->status == OrderStatus::Rejected) {
            any_rejected = true;
            permanent |= market::is_counting_rejection(classify_order_rejection(o->note));
            last_note = o->note;
        } else if (o->status == OrderStatus::Expired) {
            // V-04: an Expired order marked user_cancel_requested (post-close cancel or Kill Switch) MUST terminate rule!
            if (o->user_cancel_requested) any_user_or_external_cancel = true;
            else any_natural_expiry = true;
            last_note = o->note;
        } else if (o->status == OrderStatus::Cancelled) {
            // Audit R2 P2-3 & P2-4 + P1-11: require !user_cancel_requested even during pending chase, treat internal
            // typhoon closure / mkt_open_reprice cancels as natural expiry (never kill the stop-loss rule), and require
            // alive-at-close evidence on live accounts for EOD cancels.
            const bool oco_cancel = !o->user_cancel_requested && o->note.find(kOcoCancelTag) != std::string::npos;
            const bool chase_cancel = !o->user_cancel_requested && r.chase_reprice_pending;
            const bool closure_or_reprice = !o->user_cancel_requested &&
                                            (o->closure_cancel_date.has_value() || o->mkt_reprice_requested);
            // V-P1-20: consult atomic pprot_eod_proven stamp written inside order_updates alongside Cancelled status.
            const bool eod_proven = !o->user_cancel_requested && ctx.db().get_kv("pprot_eod_proven:" + o->id).has_value();
            const bool close_cancel = !o->user_cancel_requested &&
                                      (eod_proven || (order_session_closed(ctx, *o) &&
                                                      (ctx.profile().paper || intent_alive_at_close(ctx, *o, std::nullopt))));
            if (chase_cancel || oco_cancel || closure_or_reprice || close_cancel) {
                any_natural_expiry = true;
            } else {
                any_user_or_external_cancel = true;
            }
            last_note = o->note;
        }
    }

    const Shares total_filled = r.prior_filled_shares + cur_filled;
    const Money total_val = r.prior_filled_value + cur_val;
    if (total_filled != r.filled_shares) {
        r.filled_shares = total_filled;
        if (total_filled.is_positive() && total_val.is_positive()) {
            r.avg_fill_price = per_share_4dp(total_val, total_filled.count());
        }
        r.updated_at = now;
        changed = true;
    }

    // P1-10 Path A + V-P1-09: on TW mixed yesterday+today holdings, whenever today's immediate order legs ALL reach
    // terminal state while the next-day T+0 comp stays Queued for tomorrow, handle EVERY terminal outcome cleanly
    // instead of swallowing it behind comp_still_open and leaving today's free shares unprotected all day.
    if (comp_still_open && comp_is_future_queued && orders_all_terminal && !r.linked_order_ids.empty()) {
        const Shares prev_prior = r.prior_filled_shares;
        r.prior_filled_shares = total_filled;
        r.prior_filled_value = total_val;
        r.linked_order_ids.clear();
        const bool was_chase = r.chase_reprice_pending;
        r.chase_reprice_pending = false;
        r.updated_at = now;
        if (any_user_or_external_cancel) {
            // Operator/external cancel of today's leg -> also cancel the paired next-day T+0 comp cleanly.
            if (r.linked_comp_id && !r.linked_comp_id->empty()) {
                try {
                    (void)cancel_compensation_order(ctx, *r.linked_comp_id);
                } catch (const std::exception&) {
                }
            }
            r.linked_comp_id.reset();
            r.completed_at = now;
            if (total_filled.is_positive()) {
                r.status = ProtectionStatus::Filled;
                r.last_error = "部分成交後當日委託已撤銷，同步取消次日 T+0 預約單";
            } else {
                r.status = ProtectionStatus::Cancelled;
                r.last_error = !last_note.empty() ? last_note : "當日委託已撤銷，同步取消次日 T+0 預約單";
            }
            return true;
        }
        // V-P1-09 & P1-2: keep Triggered tracking open next-day comp when target is met OR all currently held shares
        // are already covered by future_comp_qty (prevents phantom re-arm after partial manual sell).
        const auto pos_fut = ctx.db().get_manual_position(sym);
        const Shares held_fut = pos_fut ? pos_fut->shares : Shares{};
        if ((r.target_shares.is_positive() && total_filled + future_comp_qty >= r.target_shares) ||
            (future_comp_qty.is_positive() && future_comp_qty >= held_fut)) {
            if (r.target_shares.is_positive() && total_filled + held_fut < r.target_shares) {
                r.target_shares = total_filled + held_fut;
            }
            r.last_error = "當日可賣股數已成交完成，持續追蹤次一交易日 T+0 鎖倉預約單";
            return true;
        }
        r.trigger_attempt += 1;
        if (was_chase && !any_rejected && !comp_failed) {
            r.triggered_at.reset();
            r.triggered_price.reset();
            r.status = ProtectionStatus::Active;
            r.next_retry_at.reset();
            r.last_error = "止損保護限價追價撤單完成，立即依最新市價重掛（已保留次日 T+0 鎖倉預約單）";
            return true;
        }
        if (any_rejected) {
            if (permanent) r.consecutive_rejects += 1;
            r.last_error = !last_note.empty() ? last_note : "當日委託遭券商拒單";
            if (permanent && r.consecutive_rejects >= kMaxConsecutiveRejects) {
                // Keep Triggered tracking the open next-day comp (V-P1-11: never orphan into Failed)
                r.last_error = "當日委託連續遭拒達上限，持續追蹤已排隊之次日 T+0 預約單：" + r.last_error;
                return true;
            }
            r.triggered_at.reset();
            r.triggered_price.reset();
            r.status = ProtectionStatus::Active;
            r.next_retry_at = core::format_iso_utc(ctx.now_ms() + kTransientRetryDelayMs);
            r.last_error = "當日委託遭拒，保留次日 T+0 預約並自動重試當日剩餘股數：" + r.last_error;
            return true;
        }
        // Natural expiry or residual unfilled without user cancel -> re-arm today's portion keeping linked_comp_id
        r.triggered_at.reset();
        r.triggered_price.reset();
        r.status = ProtectionStatus::Active;
        const bool immediate_sl = !is_tp_side(r.kind) && total_filled > prev_prior;
        r.next_retry_at = (any_natural_expiry || immediate_sl)
                              ? std::nullopt
                              : std::optional<std::string>(core::format_iso_utc(ctx.now_ms() + kTransientRetryDelayMs));
        r.last_error = any_natural_expiry ? "當日委託失效或釋放未成交，保留次日 T+0 預約並自動重新待命"
                                          : "當日僅送出部分股數，保留次日 T+0 預約並自動待命補賣剩餘股數";
        return true;
    }
    if (comp_still_open || !orders_all_terminal) return changed;
    if (r.linked_order_ids.empty() && !comp_executed && !comp_expired && !comp_user_cancel && !comp_failed) {
        return changed;
    }

    const auto pos = ctx.db().get_manual_position(sym);
    const Shares held = pos ? pos->shares : Shares{};

    // Audit R2 P3-1: fail closed if an Executed comp has zero linked order records while shares are still held.
    if (r.linked_order_ids.empty() && comp_executed) {
        r.linked_comp_id.reset();
        r.chase_reprice_pending = false;
        r.completed_at = now;
        r.updated_at = now;
        if (!held.is_positive()) {
            r.status = ProtectionStatus::Filled;
            r.last_error.clear();
        } else {
            r.status = ProtectionStatus::Failed;
            r.last_error = "關聯預約已標記執行但查無對應委託紀錄，請人工核對";
        }
        return true;
    }

    const bool target_met = r.target_shares.is_positive() ? (total_filled >= r.target_shares) : total_filled.is_positive();
    if (target_met || (total_filled.is_positive() && !held.is_positive())) {
        r.status = ProtectionStatus::Filled;
        r.prior_filled_shares = total_filled;
        r.prior_filled_value = total_val;
        r.linked_order_ids.clear();
        r.linked_comp_id.reset();
        r.chase_reprice_pending = false;
        r.completed_at = now;
        r.updated_at = now;
        r.last_error.clear();
        return true;
    }

    if (any_user_or_external_cancel || comp_user_cancel) {
        r.prior_filled_shares = total_filled;
        r.prior_filled_value = total_val;
        r.linked_order_ids.clear();
        r.linked_comp_id.reset();
        r.chase_reprice_pending = false;
        if (total_filled.is_positive()) {
            r.status = ProtectionStatus::Filled;
            r.last_error = "部分成交後剩餘委託已撤銷";
        } else {
            r.status = ProtectionStatus::Cancelled;
            r.last_error = !last_note.empty() ? last_note : (!comp_note.empty() ? comp_note : "關聯委託已撤銷");
        }
        r.completed_at = now;
        r.updated_at = now;
        return true;
    }

    if (!held.is_positive()) {
        r.prior_filled_shares = total_filled;
        r.prior_filled_value = total_val;
        r.linked_order_ids.clear();
        r.linked_comp_id.reset();
        r.chase_reprice_pending = false;
        r.status = ProtectionStatus::Cancelled;
        r.completed_at = now;
        r.updated_at = now;
        r.last_error = "手動持倉已歸零，自動結案";
        return true;
    }

    // Audit P1-1, P1-2, P2-5: residual shares remain and termination was NOT an operator cancel -> re-arm cleanly!
    const bool was_chase = r.chase_reprice_pending;
    const Shares prev_prior = r.prior_filled_shares;
    r.prior_filled_shares = total_filled;
    r.prior_filled_value = total_val;
    r.linked_order_ids.clear();
    r.linked_comp_id.reset();
    r.chase_reprice_pending = false;
    r.trigger_attempt += 1;
    r.triggered_at.reset();
    r.triggered_price.reset();
    r.updated_at = now;

    if (was_chase && !any_rejected && !comp_failed) {
        r.status = ProtectionStatus::Active;
        r.next_retry_at.reset();
        r.last_error = "止損保護限價追價撤單完成，立即依最新市價重掛";
        return true;
    }
    if (any_rejected || comp_failed) {
        if (comp_failed && !any_rejected) permanent = market::is_counting_rejection(classify_order_rejection(comp_note));
        if (permanent) r.consecutive_rejects += 1;
        r.last_error = !last_note.empty() ? last_note : (!comp_note.empty() ? comp_note : "委託遭券商拒單");
        if (permanent && r.consecutive_rejects >= kMaxConsecutiveRejects) {
            r.status = ProtectionStatus::Failed;
            r.completed_at = now;
        } else {
            r.status = ProtectionStatus::Active;
            r.next_retry_at = core::format_iso_utc(ctx.now_ms() + kTransientRetryDelayMs);
        }
        return true;
    }

    r.status = ProtectionStatus::Active;
    const bool immediate_sl = !is_tp_side(r.kind) && total_filled > prev_prior;
    if (any_natural_expiry || comp_expired || immediate_sl) {
        r.next_retry_at.reset();
        r.last_error = immediate_sl
                           ? "前次止損部分成交，待其餘股數釋放後立即補單"
                           : (total_filled.is_positive() ? "前次部分成交後剩餘委託收盤失效，已重新待命補賣剩餘股數"
                                                         : "前次委託失效或釋放未成交，已自動重新待命");
    } else {
        r.next_retry_at = core::format_iso_utc(ctx.now_ms() + kTransientRetryDelayMs);
        r.last_error = "前次僅送出部分股數，剩餘股數已自動待命補單";
    }
    return true;
}

storage::QueuedCompensationOrder build_tw_t1_comp(EngineContext& ctx, const PositionProtectionRule& r, const std::string& sym,
                                                  Shares qty, Px eval_price, const market::MarketSessionInfo& session,
                                                  const std::string& now) {
    storage::QueuedCompensationOrder c;
    c.id = rule_comp_id(r);
    c.intent_id = c.id;
    c.intent_max_days = kManualIntentMaxDays;
    c.target_et_date = core::to_iso(next_tw_trading_date(ctx, core::to_taipei(ctx.now_ms()).local.date));
    c.intent_origin_date = c.target_et_date;
    // V-P1-10: only Take-Profit side locks a prior-day min_sell_floor_price; Stop-Loss / Trailing-Stop MUST use
    // CapMode::BestOpen (dynamic next-day open marketable price, no stale prior-day floor) so a gap-down never deadlocks in band_wait.
    const bool tp_side = is_tp_side(r.kind);
    const bool is_mkt = !tp_side || r.exec_type == ProtectionExecType::Market;
    c.cap_mode = is_mkt ? storage::CapMode::BestOpen : storage::CapMode::Fixed;
    c.wait_code = "t1_locked";  // Audit P3-3: canonical wait code shared with the rest of the engine
    c.source = storage::CompSource::Spot;
    c.bot_name = "持倉止盈止損";
    c.symbol = sym;
    c.action = core::Action::Sell;
    c.order_type = is_mkt ? OrderKind::Mkt : OrderKind::Lmt;
    c.is_trailing_stop = !tp_side;
    c.leg_type = storage::LegType::Spot;
    c.quantity = qty;
    c.original_trigger_price = r2(eval_price);
    c.max_drop_pct = ctx.settings().max_sell_gap_drop_pct;
    c.slippage_limit_pct = r.slippage_pct;
    if (!is_mkt) {
        c.min_sell_floor_price = round_market_price(ctx, scale_pct(eval_price, r.slippage_pct, false, core::Round::Floor), sym,
                                                    core::Round::Ceil, false, std::nullopt);
    }
    c.tif = storage::TifType::Rod;
    c.reason = "[自動" + kind_zh(r.kind) + " " + r.label + "] 今日買進股數次一交易日 " + tw_comp_open_time(c) + " 起可賣，已排入次日自動出場";
    c.note = c.reason;
    c.queued_session = std::string(core::to_string(session.session));
    c.scheduled_open_tw = scheduled_open(c, true, ctx.now_ms(), {});
    c.created_at = now;
    return c;
}

// Audit P1-3: when a stop-side rule triggers with insufficient free shares, cancel resting TP orders & queued TP comps.
bool release_tp_shares_for_sl(EngineContext& ctx, PositionProtectionPlan& plan, std::vector<EngineEvent>& events,
                              const std::string& now) {
    struct Target {
        std::string rule_id;
        std::vector<std::string> oids;
        std::optional<std::string> comp_id;
    };
    std::vector<Target> targets;
    bool any_tp_inflight = false;
    for (const auto& tp : plan.rules) {
        if (!is_tp_side(tp.kind)) continue;
        // V-05: also OCO-cancel Active TP rules still holding a queued next-day T+0 linked_comp_id!
        if (tp.status != ProtectionStatus::Triggered &&
            !(tp.status == ProtectionStatus::Active && tp.linked_comp_id && !tp.linked_comp_id->empty())) {
            continue;
        }
        Target t;
        t.rule_id = tp.id;
        t.comp_id = tp.linked_comp_id;
        for (const auto& oid : tp.linked_order_ids) {
            const auto o = ctx.db().get_order_by_id(oid);
            if (!o || is_terminal_order(o->status)) continue;
            // P1-10 Path B: ANY non-terminal TP order (incl. CancelPending in 30s cooldown) means shares are still
            // awaiting release — never let SL prematurely fall through into T+0-only Triggered deadlock!
            any_tp_inflight = true;
            // Audit R2 P2-2: skip orders without a broker_order_id (PendingSubmit/Unknown/NeedsReview) to avoid sync hammering.
            if (o->broker_order_id.empty()) continue;
            if (o->status == OrderStatus::CancelPending && cancel_cooldown_active(ctx, *o)) continue;
            t.oids.push_back(oid);
        }
        if (!t.oids.empty() || (t.comp_id && !t.comp_id->empty())) targets.push_back(std::move(t));
    }
    if (targets.empty()) return any_tp_inflight;

    ctx.db().atomic([&] { save_plan_now(ctx, plan); });
    ctx.touch();
    bool attempted = false;
    for (const auto& t : targets) {
        if (t.comp_id && !t.comp_id->empty()) {
            bool target_comp_cancelled = false;
            try {
                (void)cancel_compensation_order(ctx, *t.comp_id);
                target_comp_cancelled = true;
                attempted = true;
            } catch (const std::exception&) {
                // Already terminal or executed; also check any -rem descendant below.
            }
            for (const char* st : {"queued", "resting_limit"}) {
                for (const auto& c : ctx.db().list_compensation_orders_safe(std::string(st)).valid) {
                    if (c.symbol == plan.symbol && c.id.rfind("comp-pprot-" + t.rule_id + "-", 0) == 0) {
                        try {
                            (void)cancel_compensation_order(ctx, c.id);
                            target_comp_cancelled = true;
                            attempted = true;
                        } catch (const std::exception&) {
                        }
                    }
                }
            }
            if (target_comp_cancelled) {
                if (auto fresh = get_position_protection(ctx, plan.symbol)) plan = std::move(*fresh);
                if (auto* tp = find_rule_mut(plan, t.rule_id)) {
                    tp->linked_comp_id.reset();
                    if (tp->linked_order_ids.empty() && tp->status == ProtectionStatus::Triggered) {
                        tp->status = ProtectionStatus::Active;
                        tp->trigger_attempt += 1;
                        tp->triggered_at.reset();
                        tp->triggered_price.reset();
                        tp->last_error = "止損觸發 OCO 自動撤銷止盈預約，已恢復待命";
                        tp->updated_at = now;
                    } else if (tp->status == ProtectionStatus::Active) {
                        tp->last_error = "止損觸發 OCO 自動撤銷止盈次日預約，已恢復待命";
                        tp->updated_at = now;
                    }
                    ctx.db().atomic([&] { save_plan_now(ctx, plan); });
                }
            }
        }
        for (const auto& oid : t.oids) {
            CancelResult cr = request_cancel_order(ctx, oid, std::string(kOcoCancelTag) + " 自動撤銷止盈掛單");
            events.insert(events.end(), cr.events.begin(), cr.events.end());
            attempted = true;
        }
    }
    if (attempted) {
        if (auto fresh = get_position_protection(ctx, plan.symbol)) plan = std::move(*fresh);
        bool changed = false;
        for (auto& tp : plan.rules) {
            if (is_tp_side(tp.kind) && tp.status == ProtectionStatus::Triggered) {
                if (reconcile_triggered_rule(ctx, plan.symbol, tp, now)) changed = true;
            }
        }
        if (changed) {
            ctx.db().atomic([&] { save_plan_now(ctx, plan); });
            ctx.touch();
        }
    }
    return attempted || any_tp_inflight;
}

// Audit P2-5: reprice resting stop-side protective-LMT orders when market drops below their limit for >= 45 s.
void chase_stale_sl_limits(EngineContext& ctx, PositionProtectionPlan& plan, Px eval_price, std::vector<EngineEvent>& events,
                           const std::string& now) {
    // D03-P2-4: skip TW 13:25-13:30 closing auction so late SL chase cancels never miss close.
    if (ctx.market() == core::Market::TW && ctx.session().is_closing_auction) return;
    struct ChaseTarget {
        std::string rule_id;
        std::vector<std::string> oids;
    };
    std::vector<ChaseTarget> targets;
    const std::int64_t now_ms = ctx.now_ms();
    for (const auto& r : plan.rules) {
        if (r.status != ProtectionStatus::Triggered || is_tp_side(r.kind)) continue;
        if (r.chase_reprice_pending || r.chase_reprice_count >= kMaxSlChaseReprices || r.linked_order_ids.empty()) continue;
        bool should_chase = false;
        std::vector<std::string> cancel_oids;
        for (const auto& oid : r.linked_order_ids) {
            const auto o = ctx.db().get_order_by_id(oid);
            if (!o || is_terminal_order(o->status)) continue;
            if (o->status == OrderStatus::CancelPending || o->status == OrderStatus::PendingSubmit ||
                o->status == OrderStatus::Unknown || o->status == OrderStatus::NeedsReview) {
                should_chase = false;
                break;
            }
            cancel_oids.push_back(oid);
            if (o->order_type == OrderKind::Lmt && o->limit_price.is_positive() && eval_price < o->limit_price) {
                const auto created_ms = core::parse_iso8601_utc_ms(o->created_at, core::NaiveTz::Utc);
                std::int64_t cooldown_ms = kExitRepriceCooldownMs;
                // D03-P2: respect TW disposition stock 5/20-min matching interval on SL chase repricing
                if (ctx.market() == core::Market::TW) {
                    if (const auto disp = disposition_info(ctx, plan.symbol); disp && disp->match_interval_min > 0) {
                        cooldown_ms = std::max(cooldown_ms, disp->match_interval_min * 60'000);
                    }
                }
                if (created_ms && (now_ms - *created_ms) >= cooldown_ms) should_chase = true;
            }
        }
        if (should_chase && !cancel_oids.empty()) targets.push_back({r.id, std::move(cancel_oids)});
    }
    if (targets.empty()) return;

    for (const auto& t : targets) {
        if (auto* r = find_rule_mut(plan, t.rule_id)) {
            r->chase_reprice_pending = true;
            r->chase_reprice_count += 1;
            r->updated_at = now;
            r->last_error = "市價跌破止損限價逾 45 秒，自動撤單追價（第 " + std::to_string(r->chase_reprice_count) + "/" +
                            std::to_string(kMaxSlChaseReprices) + " 次）";
        }
    }
    ctx.db().atomic([&] { save_plan_now(ctx, plan); });
    ctx.touch();

    for (const auto& t : targets) {
        for (const auto& oid : t.oids) {
            CancelResult cr = request_cancel_order(ctx, oid, "持倉止損保護限價高於市價，自動撤單追價");
            events.insert(events.end(), cr.events.begin(), cr.events.end());
        }
    }
    if (auto fresh = get_position_protection(ctx, plan.symbol)) plan = std::move(*fresh);
    bool changed = false;
    for (auto& r : plan.rules) {
        if (r.status == ProtectionStatus::Triggered && r.chase_reprice_pending) {
            if (reconcile_triggered_rule(ctx, plan.symbol, r, now)) changed = true;
        }
    }
    if (changed) {
        ctx.db().atomic([&] { save_plan_now(ctx, plan); });
        ctx.touch();
    }
}

bool relink_active_rule_orphans(EngineContext& ctx, const PositionProtectionPlan& plan, PositionProtectionRule& r,
                                const std::string& now) {
    if (r.status != ProtectionStatus::Active) return false;
    const std::string& sym = plan.symbol;
    bool comp_changed = false;
    // V-P0-03: reconcile any existing r.linked_comp_id retained from an earlier attempt (e.g. TW mixed T+0/T+1)
    // BEFORE computing new attempt orphans or letting Active re-trigger and oversell 150%-200%!
    if (r.linked_comp_id && !r.linked_comp_id->empty()) {
        const auto c = ctx.db().get_compensation_order(*r.linked_comp_id);
        if (!c || c->status == core::CompStatus::CancelledUser || c->status == core::CompStatus::CancelledGapChase ||
            c->status == core::CompStatus::CancelledGapDrop) {
            r.linked_comp_id.reset();
            r.completed_at = now;
            r.updated_at = now;
            r.status = r.prior_filled_shares.is_positive() ? ProtectionStatus::Filled : ProtectionStatus::Cancelled;
            r.last_error = c ? c->resolution_note : "關聯次日 T+0 預約委託已不存在或已撤銷";
            return true;
        }
        if (c->status == core::CompStatus::Executed) {
            attach_comp_orders(ctx, r, c->id, false);
            const std::string rem_id = c->id + "-rem";
            if (ctx.db().get_compensation_order(rem_id).has_value()) {
                r.linked_comp_id = rem_id;
            } else {
                r.linked_comp_id.reset();
            }
            r.status = ProtectionStatus::Triggered;
            if (!r.triggered_at) r.triggered_at = now;
            r.updated_at = now;
            (void)reconcile_triggered_rule(ctx, sym, r, now);
            return true;
        }
        if (c->status == core::CompStatus::Processing || c->status == core::CompStatus::RestingLimit) {
            r.status = ProtectionStatus::Triggered;
            if (!r.triggered_at) r.triggered_at = now;
            r.updated_at = now;
            (void)reconcile_triggered_rule(ctx, sym, r, now);
            return true;
        }
        if (c->status != core::CompStatus::Queued) {
            // V-P0-01: ExpiredUnfilled/Failed comp may still have an Unknown/NeedsReview/Filled child order!
            attach_comp_orders(ctx, r, c->id, true);
            r.linked_comp_id.reset();
            r.updated_at = now;
            if (!r.linked_order_ids.empty()) {
                r.status = ProtectionStatus::Triggered;
                if (!r.triggered_at) r.triggered_at = now;
                (void)reconcile_triggered_rule(ctx, sym, r, now);
                return true;
            }
            comp_changed = true;
        }
    }

    const std::string base_key = rule_idem_key(r);
    std::vector<std::string> linked_ids;
    Shares linked_qty;
    for (const auto& o : ctx.db().find_orders_by_idempotency_prefix(base_key)) {
        // D02-P2-3: require symbol, Sell action, non-bot, and protection bot_name (reject external spot "手動現股交易").
        if (o.symbol != sym || o.action != core::Action::Sell || o.bot_id.has_value()) continue;
        if (o.bot_name && !o.bot_name->empty() && *o.bot_name != "持倉止盈止損") continue;
        const std::string k = o.idempotency_key.value_or("");
        const bool match =
            (k == base_key) ||
            (k.size() > base_key.size() && k.compare(0, base_key.size(), base_key) == 0 &&
             (k[base_key.size()] == ':' || k[base_key.size()] == '-' || k[base_key.size()] == '|'));
        if (!match || o.status == core::OrderStatus::Rejected) continue;
        linked_ids.push_back(o.id);
        linked_qty = linked_qty + o.quantity;
    }
    std::optional<std::string> linked_comp;
    std::string cid = rule_comp_id(r);
    if (cid != r.linked_comp_id.value_or("")) {
        if (const auto comp = ctx.db().get_compensation_order(cid)) {
            Shares comp_qty = comp->quantity;
            for (int hop = 0; hop < 16; ++hop) {
                const std::string rem_id = cid + "-rem";
                const auto rem = ctx.db().get_compensation_order(rem_id);
                if (!rem) break;
                cid = rem_id;
                comp_qty = rem->quantity;
            }
            linked_comp = cid;
            if (!linked_qty.is_positive()) linked_qty = comp_qty;
        }
    }
    if (linked_ids.empty() && !linked_comp) return comp_changed;
    r.linked_order_ids = std::move(linked_ids);
    if (linked_comp) r.linked_comp_id = std::move(linked_comp);
    // V-P1-12: when target_shares was not yet persisted before crash, derive full target via desired_sell_shares
    // (never truncate to partial linked_qty of an incomplete split!).
    if (!r.target_shares.is_positive()) {
        const auto pos = ctx.db().get_manual_position(sym);
        const Shares held = pos ? pos->shares : Shares{};
        const Shares want = desired_sell_shares(plan, r, held);
        const Shares full = max_shares(r.prior_filled_shares + want, r.prior_filled_shares + linked_qty);
        if (full.is_positive()) r.target_shares = full;
    }
    r.status = ProtectionStatus::Triggered;
    if (!r.triggered_at) r.triggered_at = now;
    r.updated_at = now;
    (void)reconcile_triggered_rule(ctx, sym, r, now);
    return true;
}

void cancel_unowned_comps(EngineContext& ctx, const std::string& sym, const std::vector<PositionProtectionRule>& rules) {
    std::set<std::string> owned_rids, owned_cids;
    for (const auto& r : rules) {
        if (r.status == ProtectionStatus::Triggered) owned_rids.insert(r.id);
        if ((r.status == ProtectionStatus::Triggered || r.status == ProtectionStatus::Active) && r.linked_comp_id &&
            !r.linked_comp_id->empty()) {
            owned_cids.insert(*r.linked_comp_id);
        }
    }
    for (const char* st : {"queued", "resting_limit"}) {
        for (const auto& c : ctx.db().list_compensation_orders_safe(std::string(st)).valid) {
            if (c.symbol != sym || c.id.rfind("comp-pprot-", 0) != 0) continue;
            bool owned = owned_cids.count(c.id) != 0;
            for (const auto& rid : owned_rids) {
                if (owned || c.id.rfind("comp-pprot-" + rid + "-", 0) == 0) { owned = true; break; }
            }
            if (!owned) {
                try { (void)cancel_compensation_order(ctx, c.id); } catch (const std::exception&) {}
            }
        }
    }
}

}  // namespace pprot_detail

std::vector<EngineEvent> reconcile_position_protections(EngineContext& ctx, const std::string& only_symbol) {
    std::vector<EngineEvent> events;
    const std::string filter = std::string(core::text::py_strip(core::text::ascii_upper(only_symbol)));
    std::vector<PositionProtectionPlan> plans;
    if (!filter.empty()) {
        if (auto p = get_position_protection(ctx, filter)) plans.push_back(std::move(*p));
    } else {
        plans = list_position_protections(ctx);
    }
    const std::string now = ctx.now_iso();
    for (auto& plan : plans) {
        bool changed = false;
        bool tp_released = false;
        for (auto& r : plan.rules) {
            if (r.status == ProtectionStatus::Active) {
                if (pprot_detail::relink_active_rule_orphans(ctx, plan, r, now)) changed = true;
            } else if (r.status == ProtectionStatus::Triggered) {
                const bool was_tp = is_tp_side(r.kind);
                if (pprot_detail::reconcile_triggered_rule(ctx, plan.symbol, r, now)) {
                    changed = true;
                    if (was_tp && r.status != ProtectionStatus::Triggered) tp_released = true;
                }
            }
        }
        // P1-3: when an OCO-cancelled TP order settles and releases shares, immediately clear SL retry cooldown.
        if (tp_released) {
            for (auto& r : plan.rules) {
                if (!is_tp_side(r.kind) && r.status == ProtectionStatus::Active && r.next_retry_at) {
                    r.next_retry_at.reset();
                    changed = true;
                }
            }
        }
        const auto pos = ctx.db().get_manual_position(plan.symbol);
        const bool flat = !pos || !pos->shares.is_positive();
        if (flat) {
            for (auto& r : plan.rules) {
                if (r.status == ProtectionStatus::Active) {
                    // P2-10: cancel any lingering next-day linked_comp_id before closing flat Active rule!
                    if (r.linked_comp_id && !r.linked_comp_id->empty()) {
                        try { (void)cancel_compensation_order(ctx, *r.linked_comp_id); } catch (const std::exception&) {}
                        r.linked_comp_id.reset();
                    }
                    r.status = ProtectionStatus::Cancelled;
                    r.completed_at = now;
                    r.updated_at = now;
                    r.last_error = "手動持倉已歸零，自動結案";
                    changed = true;
                }
            }
        }
        if (changed) {
            ctx.db().atomic([&] { pprot_detail::save_plan_now(ctx, plan); });
            ctx.touch();
            Json ev = encode_protection_plan(plan);
            ev["action"] = "reconcile";
            events.push_back(make_event("position_protections_updated", std::move(ev)));
            ctx.emit(events.back());
        }
    }
    return events;
}

}  // namespace gt::engine
