// GridTrader route C - M4-A broker order status reconciliation (see order_updates.hpp).
#include "engine/order_updates.hpp"

#include "engine/bot_legs.hpp"
#include "engine/cash_gate.hpp"
#include "engine/close_out.hpp"
#include "engine/intents.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/fills_etf.hpp"
#include "engine/fills.hpp"
#include "engine/order_cancel.hpp"
#include "engine/position_protections.hpp"
#include "engine/reject_backoff.hpp"
#include "engine/reservations.hpp"
#include "engine/tentative_price.hpp"
#include "market/reject_classifier.hpp"
#include "storage/codec_comp.hpp"
#include "storage/codec_etf.hpp"
#include "storage/codec_order.hpp"

namespace gt::engine {
namespace {

using broker::TradeStatus;
using core::OrderStatus;
using storage::LegType;

const Ratio kFracEps = Ratio::from_raw(100);  // 1e-6 share


std::optional<storage::OrderRecord> find_order(EngineContext& ctx, const std::string& id) {
    auto o = ctx.db().get_order_by_broker_id(id);
    return o ? o : ctx.db().get_order_by_id(id);
}

// strategy_engine.py:7117-7120 / 7237-7244: a broker-reported cancel rolls the manual intent ONLY when the session was
// already closed when it arrived (natural expiry) or the engine pulled it for an observed closure (typhoon day).
std::optional<EngineEvent> roll_cancelled_intent(EngineContext& ctx, storage::OrderRecord& order, bool session_over) {
    try {
        if (ctx.kill().latched() || ctx.kill().is_active()) return std::nullopt;  // V-P1-03: no roll during kill switch
        if (session_over) return on_order_session_expired(ctx, order);
        if (order.closure_cancel_date) return roll_closure_cancelled_order(ctx, order);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "intent_rollover_failed", {{"order_id", order.id}, {"error", std::string(e.what())}});
    }
    return std::nullopt;
}

// M5-Fix P1-C: how an intent ends when the broker's cancel is not proven to be the close's natural expiry.
constexpr const char* kUnprovenCancelNote = "券商端已撤銷且最後確認有效時間距收盤超過 60 秒，為避免誤重掛已終止意圖，請確認";

// M5-Fix P1-C: may the broker's "cancelled" that arrived after the close roll this order's intent?  A typhoon-closure
// cancel, a paper order and an order the roll never touches keep the old rules; an intent order needs proof that it
// lived up to the close.  BrokerTradeStatus carries no broker status / cancel time (the slim sidecar trade only has
// status.order_datetime and deals[].ts), so rule (a) has nothing to read yet and the persisted stamp decides.
bool cancel_roll_proven(EngineContext& ctx, const storage::OrderRecord& order) {
    if (order.closure_cancel_date || !intent_seen_tracked(ctx, order)) return true;
    return intent_alive_at_close(ctx, order, std::nullopt);
}

// Ends the intent for good, like an operator close-out: user_cancel_requested is never rolled by any path.
void end_unproven_intent(storage::OrderRecord& order) {
    log_event(core::LogLevel::Warn, "intent_roll_unproven", {{"order_id", order.id}, {"broker_order_id", order.broker_order_id}});
    order.user_cancel_requested = true;
    order.note += std::string(" | ") + kUnprovenCancelNote;
}

void unproven_cancel_alert(EngineContext& ctx, const storage::OrderRecord& order) {
    Json p = Json::object();
    p["order"] = order_json(order);
    p["reason"] = kUnprovenCancelNote;
    ctx.emit_and_notify(make_event("order_cancelled", std::move(p)));
}

// P0-1 + V-P1-03 + V-P1-04: shrink/cancel next-day Queued comps AND detect active/executed rolled comps so in-flight
// duplicate child orders are cancelled post-commit; uses _safe queries so a corrupt comp row NEVER rolls back a fill!
void reconcile_rolled_comps_on_fill(EngineContext& ctx, const storage::OrderRecord& order, Shares delta,
                                    const std::string& now, const storage::AppSettings& s,
                                    std::vector<EngineEvent>& alerts, std::vector<std::string>& cancel_child_oids) {
    if (!delta.is_positive()) return;
    const auto q_safe = ctx.db().list_compensation_orders_safe(std::string("queued"));
    if (!q_safe.corrupt.empty()) {
        log_event(core::LogLevel::Error, "rolled_comp_corrupt_during_fill",
                  {{"order_id", order.id}, {"corrupt_count", std::to_string(q_safe.corrupt.size())}});
    }
    for (auto c : q_safe.valid) {
        if (std::find(c.rolled_order_ids.begin(), c.rolled_order_ids.end(), order.id) == c.rolled_order_ids.end()) continue;
        const Shares old_qty = c.quantity;
        const Shares new_qty = max_shares(old_qty - delta, Shares{});
        if (!new_qty.is_positive()) {
            if (core::can_transition(c.status, core::CompStatus::CancelledUser)) c.status = core::CompStatus::CancelledUser;
            c.resolved_at = now;
            c.resolution_note = "原委託 " + order.id + " 延遲成交 " + fmt_qty(delta) +
                                " 股，剩餘股數歸零，已自動作廢隔日續掛補償單（防重複下單）";
            ctx.db().save_compensation_order(c, now);
            Json p = Json::object();
            p["item"] = storage::codec::encode_comp(c);
            p["order_id"] = order.id;
            p["symbol"] = order.symbol;
            p["reason"] = c.resolution_note;
            alerts.push_back(make_event("rolled_comp_cancelled_by_late_fill", std::move(p)));
        } else {
            if (c.action == core::Action::Buy && c.budget_cap_usd.is_positive()) {
                if (c.cap_mode != storage::CapMode::BestOpen && c.max_buy_limit_price && c.max_buy_limit_price->is_positive()) {
                    c.budget_cap_usd = buy_cash_reserve_net(ctx, new_qty, *c.max_buy_limit_price, c.symbol, {}, s);
                } else if (old_qty.is_positive()) {
                    c.budget_cap_usd = mul_frac_2dp(c.budget_cap_usd, new_qty.count(), old_qty.count());
                }
            }
            c.quantity = new_qty;
            c.reason += "（原委託延遲成交 " + fmt_qty(delta) + " 股，已自動扣減待補數量）";
            ctx.db().save_compensation_order(c, now);
        }
    }
    // V-P1-03 + P1-1: check processing / resting_limit / executed / failed (unknown_reconcile) rolled comps!
    for (const char* st : {"processing", "resting_limit", "executed", "failed"}) {
        const auto safe = ctx.db().list_compensation_orders_safe(std::string(st));
        if (!safe.corrupt.empty()) {
            log_event(core::LogLevel::Error, "rolled_comp_active_corrupt_during_fill",
                      {{"status", std::string(st)}, {"corrupt_count", std::to_string(safe.corrupt.size())}});
        }
        for (const auto& c : safe.valid) {
            if (std::find(c.rolled_order_ids.begin(), c.rolled_order_ids.end(), order.id) == c.rolled_order_ids.end()) {
                continue;
            }
            Json child_ids = Json::array();
            for (auto co : ctx.db().find_orders_by_comp_id(c.id)) {
                if (co.id == order.id) continue;
                child_ids.push_back(co.id);
                if (!core::is_terminal(co.status)) {
                    // P1-5: atomically persist cancel intent on child order AND durable dup_cancel KV inside the fill
                    // transaction so crash/error/Unknown child orders are guaranteed to be cancelled on sync/recovery!
                    if (!co.user_cancel_requested) {
                        co.user_cancel_requested = true;
                        co.updated_at = now;
                        co.note += " | 原委託 " + order.id + " 延遲成交，自動標記補撤重複衍生單";
                        ctx.db().save_order(co);
                    }
                    ctx.db().set_kv("dup_cancel:" + co.id, order.id, now);
                    if (std::find(cancel_child_oids.begin(), cancel_child_oids.end(), co.id) == cancel_child_oids.end()) {
                        cancel_child_oids.push_back(co.id);
                    }
                }
            }
            Json p = Json::object();
            p["item"] = storage::codec::encode_comp(c);
            p["order_id"] = order.id;
            p["symbol"] = order.symbol;
            p["child_order_ids"] = std::move(child_ids);
            p["reason"] = "原委託 " + order.id + " 延遲成交 " + fmt_qty(delta) + " 股，但續掛補償單 " + c.id +
                          " 已進入 " + std::string(st) + " 狀態；已自動觸發在途衍生單補撤，請立即核對成交與庫存！";
            alerts.push_back(make_event("rolled_comp_duplicate_order_alert", std::move(p)));
        }
    }
}

}  // namespace

std::optional<EngineEvent> process_single_order_update(EngineContext& ctx, const broker::BrokerTradeStatus& upd,
                                                       std::optional<Money> manual_fee_override, CaptureDeltas* capture) {
    auto found = find_order(ctx, upd.broker_order_id);
    if (!found) return std::nullopt;
    storage::OrderRecord order = std::move(*found);
    const storage::AppSettings s = ctx.settings();
    const AccountProfile& prof = ctx.profile();
    const std::string now = ctx.now_iso();
    const Shares prev_filled = order.filled_quantity;
    const Shares new_filled = min_shares(max_shares(upd.filled_qty, prev_filled), order.quantity);
    const Shares delta = new_filled - prev_filled;
    // M4-Fix-1 P0-1: a fill is NEVER booked at a price <= 0. No broker price -> the booked average, else the persisted
    // reservation / reference price (tentative: corrected when the deal details arrive), else refused (needs review).
    const bool upd_priced = upd.avg_fill_price && upd.avg_fill_price->is_positive();
    Px cum_avg = upd_priced ? *upd.avg_fill_price : Px{};
    if (!cum_avg.is_positive() && order.fill_price && order.fill_price->is_positive()) cum_avg = *order.fill_price;
    if (!cum_avg.is_positive()) cum_avg = order.limit_price;
    order.updated_at = now;

    // P2-2 + P1-02 + V-P1-04 + V-02: re-price previously booked tentative shares whenever avg_fill_price changed (even
    // if the incoming partial fill is still tentative), inside the same atomic() tx AFTER duplicate-fill precheck!
    std::optional<EngineEvent> price_corr;
    const bool wants_tentative_corr = order.tentative_fill_price && !upd.price_is_tentative &&
                                      order.filled_quantity.is_positive() && upd.avg_fill_price &&
                                      upd.avg_fill_price->is_positive();
    const Px old_tent_px = order.fill_price.value_or(order.limit_price);
    const bool defer_tentative_into_fill =
        delta.is_positive() && order.tentative_fill_price && order.filled_quantity.is_positive() &&
        upd.avg_fill_price && upd.avg_fill_price->is_positive() && *upd.avg_fill_price != old_tent_px;
    if (wants_tentative_corr && !defer_tentative_into_fill) {
        if (*upd.avg_fill_price != old_tent_px) {
            price_corr = apply_tentative_price_correction(ctx, order, *upd.avg_fill_price, &s, true);
            if (auto fresh = ctx.db().get_order_by_id(order.id)) order = std::move(*fresh);
            order.updated_at = now;
        } else if (!delta.is_positive()) {
            order.tentative_fill_price = false;
            ctx.db().save_order(order);
        }
    }
    if (order.filled_quantity >= order.quantity) return price_corr;  // never downgrade a fully filled order

    const bool terminal_upd = upd.status == TradeStatus::Filled || upd.status == TradeStatus::Cancelled ||
                              upd.status == TradeStatus::Rejected;
    if (upd.has_fractional_fill && terminal_upd) {
        const Ratio exact = core::round_to(upd.exact_filled_qty.value_or(Ratio::from_units(upd.filled_qty.count())), 6,
                                           core::Round::HalfEven);
        if (order.acknowledged_fractional_qty && exact <= *order.acknowledged_fractional_qty + kFracEps) return price_corr;
        if (order.status == OrderStatus::NeedsReview) {
            if (!order.last_fractional_qty || *order.last_fractional_qty != exact) {
                order.last_fractional_qty = exact;
                ctx.db().save_order(order);
            }
            return price_corr;
        }
        const std::string px = std::string(prof.cur()) + fmt4(upd.avg_fill_price.value_or(order.limit_price));
        ctx.db().atomic([&] {
            set_status(order, OrderStatus::NeedsReview);
            order.last_fractional_qty = exact;
            order.note += " | 券商終態回報含碎股（非整數股）成交（" + fmt_g(exact) + " 股 @ " + px + "），本機僅支援整數股入帳，已轉待人工核對";
            ctx.db().save_order(order);
            set_bot_leg_status(ctx, order, LegStatus::Unknown);
        });
        ctx.touch();
        Json p = Json::object();
        p["order"] = order_json(order);
        p["reason"] = "委託 " + order.symbol + " 券商終態回報含碎股（非整數股）成交（" + fmt_g(exact) +
                      " 股），為防整數股帳本截斷失真已轉待人工核對";
        EngineEvent ev = make_event("order_needs_review", std::move(p));
        ctx.emit_and_notify(ev);
        ev.payload["_notified"] = true;
        return ev;
    }

    if (delta.is_positive() && !cum_avg.is_positive()) {
        if (order.status == OrderStatus::NeedsReview) return price_corr;
        const std::string reason = "券商回報成交 " + std::to_string(delta.count()) + " 股但未提供成交價，且本機無參考價可暫列，為防以 0 元入帳已轉待人工核對（未入帳）";
        ctx.db().atomic([&] {
            set_status(order, OrderStatus::NeedsReview);
            order.note += " | " + reason;
            ctx.db().save_order(order);
            set_bot_leg_status(ctx, order, LegStatus::Unknown);
        });
        ctx.touch();
        Json p = Json::object();
        p["order"] = order_json(order);
        p["reason"] = "委託 " + order.symbol + " " + reason;
        EngineEvent ev = make_event("order_needs_review", std::move(p));
        ctx.emit_and_notify(ev);
        ev.payload["_notified"] = true;
        return ev;
    }
    if (delta.is_positive()) {
        const bool was_terminal = order.status == OrderStatus::Cancelled || order.status == OrderStatus::Rejected ||
                                  order.status == OrderStatus::NeedsReview || order.status == OrderStatus::Expired;
        const bool was_working = order.status == OrderStatus::Submitted || order.status == OrderStatus::PartiallyFilled;
        const bool full = new_filled >= order.quantity;
        const bool cancelled_rem = (upd.status == TradeStatus::Cancelled || upd.status == TradeStatus::Rejected) && !full;
        const bool was_cp = order.status == OrderStatus::CancelPending;
        const bool was_unclear = order.status == OrderStatus::NeedsReview || order.status == OrderStatus::Unknown ||
                                 order.status == OrderStatus::PendingSubmit;
        bool fill_kill_active = false;
        if (!full && !cancelled_rem) {
            fill_kill_active = ctx.kill().latched();
            if (!fill_kill_active) {
                try {
                    fill_kill_active = ctx.kill().is_active();
                } catch (const std::exception&) {
                    fill_kill_active = true;
                }
            }
        }
        const bool fill_user_or_kill_cancel = !full && !cancelled_rem && (fill_kill_active || order.user_cancel_requested);
        const bool fill_engine_cancel =
            !full && !cancelled_rem &&
            (order.cancel_attempts > 0 || order.closure_cancel_date.has_value() || order.mkt_reprice_requested);
        const bool keep_cp = !full && !cancelled_rem &&
                             (was_cp || ((fill_user_or_kill_cancel || fill_engine_cancel) &&
                                         core::can_transition(order.status, OrderStatus::CancelPending)));
        // M5-Fix P1-C + V-P1-06: a WORKING order whose remainder the broker reports cancelled after the close needs the
        // same proof as the plain cancel below (decided before the settlement, on the pre-update status).
        const bool rem_unproven = cancelled_rem && upd.status == TradeStatus::Cancelled && was_working &&
                                  order_session_closed(ctx, order) && !cancel_roll_proven(ctx, order);
        const bool spot = order.leg_type == LegType::Spot || !order.bot_id;
        Px quote_px = cum_avg;
        if (order.action == core::Action::Sell && !spot) {
            try {
                // V-P1-06: reject halted/stale/Synthetic/non-tradable quotes so cycle reset & trailing HWM never poison.
                const feeds::Quote q = ctx.broker().get_quote(order.symbol);
                if (q.price.is_positive() && !q.is_halted &&
                    (prof.paper || (!q.is_stale && feeds::is_tradable_source(q.source) && q.origin != feeds::QuoteOrigin::Synthetic))) {
                    quote_px = q.price;
                }
            } catch (const std::exception&) {
                quote_px = cum_avg;
            }
        }
        bool inserted = true;
        FillResult fr;
        bool late_spot = false;
        std::vector<std::string> cancel_rolled_child_oids;
        ctx.db().atomic([&] {
            // V-02: verify (order.id, new_filled) is NOT already recorded BEFORE any tentative price mutation!
            for (const auto& ef : ctx.db().list_order_fills(order.id)) {
                if (ef.cum_filled_qty == new_filled) {
                    inserted = false;
                    return;
                }
            }
            // V-P1-04: capture pre_pools & pre_pnl BEFORE tentative correction so CaptureDeltas records total combined change!
            const auto pre_pools = ctx.pools();
            const Money pre_pnl = (capture && spot) ? ctx.db().total_manual_realized_pnl() : Money{};
            if (defer_tentative_into_fill) {
                std::optional<Money> prev_fee_ov;
                if (manual_fee_override && new_filled.is_positive()) {
                    prev_fee_ov = mul_frac_2dp(r2(*manual_fee_override), prev_filled.count(), new_filled.count());
                }
                price_corr = apply_tentative_price_correction(ctx, order, *upd.avg_fill_price, &s, false, prev_fee_ov,
                                                              upd.price_is_tentative);
                if (auto fresh = ctx.db().get_order_by_id(order.id)) order = std::move(*fresh);
                order.updated_at = now;
            }
            const Money prev_cum = order.cum_filled_value_usd.is_positive()
                                       ? order.cum_filled_value_usd
                                       : notional_4dp(order.fill_price.value_or(order.limit_price), prev_filled);
            const Money new_cum = notional_4dp(cum_avg, new_filled);
            const Money delta_val = new_cum - prev_cum;
            const Px delta_px = (prev_filled.is_positive() && delta_val.is_positive()) ? per_share_4dp(delta_val, delta.count()) : cum_avg;
            const Money delta_gross = prev_filled.is_positive() ? r2(new_cum - prev_cum) : r2(new_cum);
            FeeArgs fa;
            fa.exclude_order_id = order.id;
            fa.order_type = to_core_order_type(order.order_type, order.tif);
            fa.tif = to_core_tif(order.tif);
            if (prof.tw()) fa.actual_lot = tw_lot_for(order.quantity);  // billed on the ACTUAL lot, never re-optimized
            const FeeQuote tot = ctx.calc_fees(order.action, new_filled, cum_avg, order.symbol, fa, &s);
            const Money eff_total_fee = manual_fee_override ? r2(*manual_fee_override) : tot.total_fees;
            const Money delta_fee = r2(max_money(eff_total_fee - order.booked_fee_usd, Money{}));
            storage::OrderFill f;
            f.order_id = order.id;
            f.broker_order_id = order.broker_order_id;
            f.symbol = order.symbol;
            f.action = std::string(core::to_string(order.action));
            f.delta_qty = delta;
            f.cum_filled_qty = new_filled;
            f.fill_price = delta_px;
            f.notional_usd = delta_gross;
            f.fee_usd = delta_fee;
            f.created_at = now;
            inserted = ctx.db().record_order_fill(f);
            if (!inserted) return;  // duplicate fill replay: idempotent no-op
            order.filled_quantity = new_filled;
            order.cum_filled_value_usd = new_cum;
            order.fill_price = cum_avg;
            order.tentative_fill_price = upd.price_is_tentative || !upd.avg_fill_price || !upd.avg_fill_price->is_positive();
            set_status(order, full ? OrderStatus::Filled
                                   : (cancelled_rem ? OrderStatus::Cancelled
                                                    : (keep_cp ? OrderStatus::CancelPending : OrderStatus::PartiallyFilled)));
            if (keep_cp) {
                if (fill_user_or_kill_cancel) order.user_cancel_requested = true;
                if (!was_cp) order.next_cancel_retry_at = now;
            }
            order.notional_usd = tot.gross;
            order.fee_usd = eff_total_fee;
            order.booked_fee_usd = r2(order.booked_fee_usd + delta_fee);
            if (!upd.has_fractional_fill) order.last_fractional_qty.reset();
            if (!upd.message.empty()) {
                order.note += " | 券商回報(" + std::to_string(new_filled.count()) + "/" + std::to_string(order.quantity.count()) +
                              "): " + upd.message;
            }
            if (rem_unproven) {
                end_unproven_intent(order);  // M5-Fix P1-C
            } else if (cancelled_rem && upd.status == TradeStatus::Cancelled && was_working && !order.user_cancel_requested &&
                       order_session_closed(ctx, order)) {
                // V-P1-20: atomically persist natural-close verdict before sweep_intent_seen_working can prune the stamp.
                ctx.db().set_kv("pprot_eod_proven:" + order.id, now, now);
            }
            ctx.db().save_order(order);
            const FillDelta d{delta, delta_px, delta_gross, delta_fee, full};
            std::optional<storage::BotConfig> bot = spot ? std::nullopt : ctx.db().get_bot(*order.bot_id);
            if (order.leg_type == LegType::CustomEtf) {
                fr = etf::apply_custom_etf_fill(ctx, order, d, s);  // M4-C1: atomic ETF constituent accounting
            } else if (spot || !bot) {
                late_spot = !spot;  // fill for a missing bot: settled into spot / cash, never dropped
                fr = apply_spot_fill(ctx, order, d, s);
            } else if (order.action == core::Action::Buy) {
                fr = apply_buy_fill(ctx, *bot, order.leg_type == LegType::Tranche ? std::optional<std::int64_t>(order.leg_index) : std::nullopt,
                                    d, order, s);
            } else {
                fr = apply_sell_fill(ctx, *bot, order.leg_type == LegType::TpTier ? std::optional<std::int64_t>(order.leg_index) : std::nullopt,
                                     d, order, quote_px, s);
            }
            if (cancelled_rem) {
                revert_bot_leg_after_cancel(ctx, order);
            } else if (!full && (keep_cp || was_unclear)) {
                set_bot_leg_status(ctx, order, keep_cp ? LegStatus::CancelPending : LegStatus::Submitted,
                                   order.broker_order_id.empty() ? order.id : order.broker_order_id);
            }
            reconcile_rolled_comps_on_fill(ctx, order, delta, now, s, fr.alerts, cancel_rolled_child_oids);
            if (capture) {
                const auto post = ctx.pools();
                capture->broker_cash = r2(post.broker_cash_usd - pre_pools.broker_cash_usd);
                capture->skimmed_pool = r2(post.skimmed_cash_pool_usd - pre_pools.skimmed_cash_pool_usd);
                capture->manual_realized_pnl = spot ? r2(ctx.db().total_manual_realized_pnl() - pre_pnl) : Money{};
                if (order.leg_type == LegType::CustomEtf && order.bot_id) {
                    const auto e = ctx.db().get_custom_etf(*order.bot_id);
                    capture->post_etf_json = e ? storage::codec::encode_custom_etf(*e) : Json(nullptr);
                } else if (!spot && order.bot_id) {
                    const auto b = ctx.db().get_bot(*order.bot_id);
                    capture->post_bot_json = b ? bot_json(*b) : Json(nullptr);
                } else {
                    const auto p = ctx.db().get_manual_position(order.symbol);
                    capture->post_manual_pos_json = p ? storage::codec::encode_manual_position(*p) : Json(nullptr);
                }
            }
        });
        if (!inserted) return std::nullopt;
        ctx.touch();
        if (price_corr) ctx.emit(*price_corr);
        if (auto* ps = ctx.balance().find(order.id); ps != nullptr && order.action == core::Action::Buy) {
            ps->remaining_qty = remaining(order);
            if (full || cancelled_rem || !ps->remaining_qty.is_positive()) ps->closed_pending_drop = true;
        }
        invalidate_live_balance_cache(ctx);
        ctx.backoff().clear(order.symbol, order.action);
        EngineEvent result = fr.event;
        if (late_spot) {
            result.type = "late_fill_recovered";
            result.payload["event"] = result.type;
        }
        ctx.emit_and_notify(result);
        result.payload["_notified"] = true;
        for (const auto& a : fr.alerts) {
            if (etf::is_silent_fill_alert(a.type)) {
                ctx.emit(a);
            } else {
                ctx.emit_and_notify(a);
            }
        }
        if (fr.cycle_reset_prev && order.bot_id) cancel_old_cycle_open_orders(ctx, *order.bot_id, *fr.cycle_reset_prev);
        for (const auto& cid_oid : cancel_rolled_child_oids) {
            try {
                (void)request_cancel_order(ctx, cid_oid, "原委託 " + order.id + " 延遲成交，自動撤銷隔日重複衍生委託");
            } catch (const std::exception& ce) {
                log_event(core::LogLevel::Error, "rolled_comp_duplicate_cancel_failed",
                          {{"order_id", cid_oid}, {"error", std::string(ce.what())}});
            }
        }
        if (cancelled_rem && upd.status == TradeStatus::Cancelled) {
            // M4-Fix-1 P1-7 + V-P1-06: only a WORKING order cancelled after close rolls; intraday TW broker-app cancel
            // sets the same-day bot leg hold so place_tw_resting_orders never re-submits it immediately.
            const bool session_over = was_working && order_session_closed(ctx, order);
            if (was_working && !session_over && prof.tw() && order.bot_id &&
                (order.leg_type == LegType::Tranche || order.leg_type == LegType::TpTier) &&
                !(order.leg_type == LegType::TpTier && order.leg_index == 3)) {
                hold_bot_leg_after_user_cancel(ctx, order);
            }
            if (rem_unproven) {
                unproven_cancel_alert(ctx, order);  // M5-Fix P1-C: the intent ended instead of rolling
            } else if (session_over || order.closure_cancel_date) {
                (void)roll_cancelled_intent(ctx, order, session_over);
            }
        }
        if (was_terminal && !late_spot) {
            Json p = Json::object();
            p["order"] = order_json(order);
            p["delta_qty"] = delta.count();
            ctx.emit_and_notify(make_event("late_fill_recovered", std::move(p)));
        }
        if (spot) (void)reconcile_position_protections(ctx, order.symbol);
        return result;
    }
    // P1-6: never return early on price_corr before processing same-packet Cancelled/Rejected/Unknown terminal status!
    if (core::is_terminal(order.status)) return price_corr;

    if (upd.status == TradeStatus::Cancelled || upd.status == TradeStatus::Rejected) {
        const bool cancelled = upd.status == TradeStatus::Cancelled;
        const bool unrequested = cancelled && (order.status == OrderStatus::Submitted || order.status == OrderStatus::PartiallyFilled);
        // M4-Fix-1 P1-7: only a cancel that arrives AFTER the order's session closed is a natural expiry (intent rolls);
        // an intraday cancel from the broker app ends it.  Decided now, never re-derived later (strategy_engine.py:7198).
        const bool session_over = unrequested && order_session_closed(ctx, order);
        // M5-Fix P1-C: "the session is over now" is no proof either - GridTrader may have been offline while the user
        // cancelled in the broker app: without evidence the order lived up to the close the intent ends (alert)
        const bool roll_unproven = session_over && !cancel_roll_proven(ctx, order);
        if (unrequested && !session_over && prof.tw() && order.bot_id &&
            (order.leg_type == LegType::Tranche || order.leg_type == LegType::TpTier) &&
            !(order.leg_type == LegType::TpTier && order.leg_index == 3)) {
            hold_bot_leg_after_user_cancel(ctx, order);  // a cancel in the broker app is respected for the day
        }
        const core::RejectCategory cat = market::classify_rejection(upd.message);
        std::optional<EngineEvent> paused;
        ctx.db().atomic([&] {
            set_status(order, cancelled ? OrderStatus::Cancelled : OrderStatus::Rejected);
            if (!upd.message.empty()) order.note += " | 券商回報：" + upd.message;
            if (roll_unproven) {
                end_unproven_intent(order);  // M5-Fix P1-C
            } else if (cancelled && unrequested && !order.user_cancel_requested && session_over) {
                // V-P1-20: atomically persist natural-close verdict alongside Cancelled status.
                ctx.db().set_kv("pprot_eod_proven:" + order.id, now, now);
            }
            ctx.db().save_order(order);
            revert_bot_leg_after_cancel(ctx, order);
            if (!cancelled && order.bot_id && order.leg_type != LegType::CustomEtf && order.leg_type != LegType::Spot) {
                if (auto eb = ctx.db().get_bot(*order.bot_id); eb && eb->custom_etf_id) {
                    etf::note_leg_failure(ctx, order, upd.message.empty() ? "券商事後拒單" : upd.message);  // never pauses a basket bot
                }
                if (auto bot = ctx.db().get_bot(*order.bot_id); bot && !bot->custom_etf_id) {
                    paused = record_bot_rejection(*bot, upd.message.empty() ? "券商事後拒單" : upd.message, order.action, cat,
                                                  ctx.now_ms(), prof);
                    ctx.db().save_bot(*bot, ctx.now_iso());
                }
            }
        });
        ctx.touch();
        ctx.balance().erase(order.id);
        invalidate_live_balance_cache(ctx);
        if (!cancelled) ctx.backoff().record(order.symbol, order.action, cat, upd.message, ctx.mono_ms());
        Json p = Json::object();
        p["order"] = order_json(order);
        p["reason"] = upd.message.empty() ? std::string(broker::to_string(upd.status)) : upd.message;
        if (roll_unproven) {
            p["reason"] = kUnprovenCancelNote;  // M5-Fix P1-C: this cancel is pushed (Telegram) instead of rolled
        } else if (session_over || (cancelled && order.closure_cancel_date)) {
            if (auto roll = roll_cancelled_intent(ctx, order, session_over)) {
                const Json& rp = roll->payload;
                p["intent_rolled"] = rp.contains("compensation") ? rp["compensation"] : (rp.contains("item") ? rp["item"] : Json());
            }
        }
        EngineEvent ev = make_event(cancelled ? "order_cancelled" : "order_rejected", std::move(p));
        if (cancelled && !roll_unproven) {
            ctx.emit(ev);
        } else {
            ctx.emit_and_notify(ev);
            ev.payload["_notified"] = true;
        }
        if (paused) ctx.emit_and_notify(*paused);
        if (order.leg_type == LegType::Spot || !order.bot_id) (void)reconcile_position_protections(ctx, order.symbol);
        return ev;
    }
    if (upd.status == TradeStatus::Unknown && upd.status_detail == broker::kInactivePending) {
        return price_corr;  // P0-1 + P1-6: not yet acknowledged -> keep reserved & locked, preserve price_corr
    }
    if (upd.status == TradeStatus::Unknown) {
        if (order.status == OrderStatus::NeedsReview) return price_corr;
        const std::string reason = upd.message.empty() ? "券商回傳狀態或單位不明，已轉待人工核對" : upd.message;
        ctx.db().atomic([&] {
            set_status(order, OrderStatus::NeedsReview);
            order.note += " | " + reason;
            ctx.db().save_order(order);
            set_bot_leg_status(ctx, order, LegStatus::Unknown);
        });
        ctx.touch();
        Json p = Json::object();
        p["order"] = order_json(order);
        p["reason"] = reason;
        EngineEvent ev = make_event("order_needs_review", std::move(p));
        ctx.emit_and_notify(ev);
        ev.payload["_notified"] = true;
        return ev;
    }
    if ((order.status == OrderStatus::NeedsReview || order.status == OrderStatus::Unknown ||
         order.status == OrderStatus::PendingSubmit) &&
        (upd.status == TradeStatus::Submitted || upd.status == TradeStatus::PartiallyFilled) &&
        !order.broker_order_id.empty() && !order.last_fractional_qty.has_value() && !order.manual_fill_reversed &&
        !upd.has_fractional_fill && upd.filled_qty <= order.filled_quantity) {
        bool kill_active = ctx.kill().latched();
        if (!kill_active) {
            try {
                kill_active = ctx.kill().is_active();
            } catch (const std::exception&) {
                kill_active = true;
            }
        }
        const bool user_or_kill_cancel = kill_active || order.user_cancel_requested;
        const bool engine_cancel =
            order.cancel_attempts > 0 || order.closure_cancel_date.has_value() || order.mkt_reprice_requested;
        const bool must_cancel = user_or_kill_cancel || engine_cancel;
        const OrderStatus next_st = must_cancel
                                        ? OrderStatus::CancelPending
                                        : (order.filled_quantity.is_positive() ? OrderStatus::PartiallyFilled : OrderStatus::Submitted);
        const std::string prev_st(core::to_string(order.status));
        ctx.db().atomic([&] {
            set_status(order, next_st);
            if (must_cancel) {
                if (user_or_kill_cancel) order.user_cancel_requested = true;
                order.next_cancel_retry_at = now;
                order.note += " | 券商 API 重新確認委託仍在掛單中，已立即切回撤單中自動補撤";
            } else {
                order.note += " | 券商 API 重新確認委託仍在掛單中，已自動恢復狀態";
            }
            ctx.db().save_order(order);
            set_bot_leg_status(ctx, order, must_cancel ? LegStatus::CancelPending : LegStatus::Submitted, order.broker_order_id);
        });
        ctx.touch();
        if (price_corr) ctx.emit(*price_corr);
        Json p = Json::object();
        p["order"] = order_json(order);
        p["previous_status"] = prev_st;
        p["reason"] = "券商 API 已重新確認委託 " + order.symbol + " (" + order.broker_order_id + ") 仍在掛單中，已自動解除異常鎖定";
        EngineEvent ev = make_event("order_reconciled", std::move(p));
        ctx.emit(ev);
        if (order.leg_type == LegType::Spot || !order.bot_id) (void)reconcile_position_protections(ctx, order.symbol);
        return ev;
    }
    return price_corr;
}

void handle_broker_order_callback(EngineContext& ctx, const broker::BrokerTradeStatus& upd) {
    try {
        if (auto ev = process_single_order_update(ctx, upd); ev && !ev->payload.value("_notified", false)) ctx.notify({*ev});
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "order_callback_failed", {{"broker_order_id", upd.broker_order_id}, {"error", std::string(e.what())}});
    }
}

}  // namespace gt::engine
