// GridTrader route C - M4-A broker order status reconciliation (see order_updates.hpp).
#include "engine/order_update_intent.hpp"
#include "engine/sync_slices.hpp"
#include "engine/owner_replay.hpp"
#include "storage/execution_order.hpp"
#include "storage/owner_ledger.hpp"
#include "engine/order_updates.hpp"

#include "core/civil_time.hpp"
#include "engine/bot_legs.hpp"
#include "engine/cash_gate.hpp"
#include "engine/close_out.hpp"
#include "engine/comp_rejection.hpp"
#include "engine/intents.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/etf/fills_etf.hpp"
#include "engine/fills.hpp"
#include "engine/order_cancel.hpp"
#include "engine/position_protections.hpp"
#include "engine/reject_backoff.hpp"
#include "engine/manual_orders.hpp"
#include "engine/tentative_price.hpp"
#include "engine/working_evidence.hpp"
#include "engine/working_recovery.hpp"
#include "engine/us_fee_timeline.hpp"
#include "market/reject_classifier.hpp"
#include "storage/codec_etf.hpp"
#include "storage/codec_order.hpp"

namespace gt::engine {
namespace {

using broker::TradeStatus;
using core::OrderStatus;
using storage::LegType;
struct NonPosDeltaRollback {};       // NEW-R11-P1-1: forces real SQLite ROLLBACK on defer_tentative + non-positive delta
using UnreconstructibleRollback = UnreconstructiblePriceCorrRollback;

}  // namespace

std::optional<EngineEvent> process_single_order_update(EngineContext& ctx, const broker::BrokerTradeStatus& report,
                                                       std::optional<Money> manual_fee_override, CaptureDeltas* capture) {
    if (!report.deals.empty() && (!capture || (capture->target_order_id && !capture->defer_side_effects &&
                                                !capture->fill_created_at_override))) {
        std::optional<EngineEvent> result;
        if (apply_timed_update(ctx, report, manual_fee_override, result, capture)) return result;
    }
    auto upd = report;
    storage::sort_deals(upd.deals);
    BrokerOrderMatch matched;
    if (capture && capture->target_order_id && !capture->target_order_id->empty()) {
        matched.order = ctx.db().get_order_by_id(*capture->target_order_id);
    } else {
        matched = match_broker_order(ctx, upd);
    }
    const std::string now = ctx.now_iso();
    if (matched.ambiguous) {
        return quarantine_ambiguous_broker_orders(
            ctx, upd.broker_order_id, matched.ambiguous_open,
            (capture && capture->defer_side_effects) ? &capture->post_commit : nullptr);
    }
    if (!matched.order) return std::nullopt;
    storage::OrderRecord order = std::move(*matched.order);
    const storage::AppSettings s = ctx.settings();
    const AccountProfile& prof = ctx.profile();
    // Synchronous initial executions are followed by the route's own next leg.
    const bool recovering_order = order.status == OrderStatus::Unknown || order.status == OrderStatus::NeedsReview ||
                                 order.status == OrderStatus::PendingSubmit;
    const auto settle_t1 = [&] { if (recovering_order) settle_manual_sale(ctx, order, s.kill_switch); };
    const bool basket_leg = order.leg_type == LegType::CustomEtf;
    if (basket_leg) ctx.db().delete_kv("etf_working:" + order.id);
    const bool operator_targeted = capture && capture->target_order_id && !capture->target_order_id->empty();
    const bool has_id_conflict_kv = ctx.db().get_kv("identity_conflict:" + order.id).has_value();
    const auto price_lock = ctx.db().get_kv("price_conflict:" + order.id);
    const bool price_latched = price_lock.has_value();
    const auto pending = ctx.db().get_kv("evidence_pending:" + order.id);
    const bool cancel_intent = order.user_cancel_requested || order.cancel_attempts > 0 ||
        order.status == OrderStatus::CancelPending || order.closure_cancel_date || order.mkt_reprice_requested;
    if (upd.deal_data_anomaly && !cancel_intent) upd.unverified_cancel = false;
    const bool manual = operator_targeted && capture->defer_side_effects;
    const bool inconsistent_clock = !manual && order.filled_quantity.is_positive() &&
        upd.filled_qty >= order.filled_quantity && !complete_timed_confirmation(upd);
    const bool conflicting = upd.price_conflict || upd.cancel_evidence_conflict;
    const bool mismatch = !broker_order_fields_match(order, upd, prof.tw()) || upd.identity_conflict || matched.date_contradiction;
    const bool deals_pending_now = ctx.db().get_kv("deals_gross_pending:" + order.id).has_value();
    const bool deal_gross_completion = deals_pending_now && upd.deals_qty.is_positive() &&
        upd.deals_qty >= order.filled_quantity && (upd.exact_cum_gross.has_value() || !upd.deals.empty()) &&
        !divergent_booked_average(order, upd);
    const bool changed_price = !mismatch && !conflicting && !manual && !order.tentative_fill_price && !deal_gross_completion &&
        (proven_fill_price(upd) || upd.raw_avg_fill_price || (cancel_intent && divergent_booked_average(order, upd))) &&
        conflicting_booked_price(order, upd);
    const bool price_only = !mismatch && !upd.cancel_evidence_conflict && (changed_price || upd.price_conflict || price_latched) &&
        !ctx.db().get_kv("cancel_rpc_attempted:" + order.id);
    const bool cancelling = upd.unverified_cancel || (cancel_intent && !price_only);
    const auto evidence_key = (cancelling ? "unverified_cancel:" : "evidence_pending:") + order.id;
    if (upd.deal_data_anomaly) order.review_kind = "deal_anomaly";
    if (partial_without_fill(upd)) {
        const std::string reason = "券商回報部分成交但無成交股數，保留圈存待核對。";
        ctx.db().delete_kv(std::string(kIntentSeenWorkingPrefix) + order.id);
        return quarantine_to_review(ctx, order, now, reason, reason, evidence_key, now, capture);
    }
    if (upd.price_conflict || (upd.cancel_evidence_conflict && (order.filled_quantity.is_positive() || upd.filled_qty.is_positive())))
        mark_price_lock(ctx, order, upd.price_conflict);
    const bool uncertain = recovering_order || has_id_conflict_kv;
    // Even Unknown can carry a positive fill or correct a previously booked price.
    const bool economic = upd.filled_qty.is_positive() || upd.has_fractional_fill || broker::is_terminal(upd.status);
    if (mismatch || (!operator_targeted && !prof.paper && !upd.deal_conflict &&
                     (economic || (uncertain && upd.status != TradeStatus::Unknown)) &&
                     !broker_trade_affirmatively_owns_order(ctx, order, upd))) {
        return quarantine_identity_conflict(ctx, order, upd, now, has_id_conflict_kv, capture);
    }
    const auto upd_exact = upd.exact_filled_qty.value_or(Ratio::from_units(upd.filled_qty.count()));
    const bool timed_slice = capture && capture->fill_created_at_override && capture->sync_report_qty.is_positive();
    const auto reported = timed_slice ? Ratio::from_units(capture->sync_report_qty.count()) : upd_exact;
    if (!manual && incomplete_deal_coverage(upd) && ((!upd.deal_data_anomaly && !upd.deal_conflict) || upd.unpriced_deals_present))
        order.pricing_requires_deals = true;
    if (!manual && (!upd.deal_conflict || upd.price_conflict || upd.deal_data_anomaly || upd.unpriced_deals_present) &&
        reported <= Ratio::from_units(order.quantity.count()))
        remember_observed_qty(ctx, order, upd.deal_data_anomaly || upd.deal_conflict ? observed_execution_quantity(upd) : reported);
    if (changed_price) mark_price_lock(ctx, order, true);
    if (inconsistent_clock || upd.deal_conflict || !valid_execution_evidence(ctx, order, upd)) {
        ctx.db().set_kv("deals_gross_pending:" + order.id, now, now);
        const std::string reason = execution_evidence_error(ctx, order, upd);
        return quarantine_to_review(ctx, order, now, reason, reason, evidence_key, now, capture);
    }
    if (!manual && (price_latched || order.status == OrderStatus::NeedsReview))
        heal_empty_cancel_evidence(ctx, order, upd, price_lock);
    normalize_fill_price(upd, order, manual || prof.paper);
    const bool latched_unverified_cancel_only = upd.unverified_cancel || ctx.db().get_kv("unverified_cancel:" + order.id).has_value();
    const bool latched_unverified_cancel = latched_unverified_cancel_only || has_id_conflict_kv;
    // R8-01 (P0): NEVER clamp over-quantity filled_qty to order.quantity & book! Quarantine to NeedsReview immediately.
    const bool qty_over_order =
        upd.filled_qty > order.quantity ||
        (upd.exact_filled_qty && *upd.exact_filled_qty > Ratio::from_units(order.quantity.count()));
    if (qty_over_order) {
        if (order.status == OrderStatus::NeedsReview) {
            if (pending != kUsFillTimestamps || cancelling) ctx.db().set_kv(evidence_key, "qty_over_order", now);
            return std::nullopt;
        }
        const std::string reason =
            "券商回報之累計成交股數（" +
            (upd.exact_filled_qty ? fmt_g(*upd.exact_filled_qty) : std::to_string(upd.filled_qty.count())) +
            "）超過原委託股數（" + std::to_string(order.quantity.count()) + "），疑為重複明細，已鎖定轉待人工核對";
        return quarantine_to_review(ctx, order, now, reason, reason, evidence_key, "qty_over_order", capture);
    }
    const Shares prev_filled = order.filled_quantity;
    const Ratio floor_qty = cancel_fill_floor(ctx, order);
    // If the broker flagged a fractional observation without supplying its exact amount,
    // an echo of only its integer part is still a regression.
    const bool qty_regressed = reported < floor_qty ||
        (order.last_fractional_qty && upd_exact <= *order.last_fractional_qty &&
         order.last_fractional_qty->raw() % Ratio::kScale == 0 && !upd.has_fractional_fill);
    const Shares new_filled = min_shares(max_shares(upd.filled_qty, prev_filled), order.quantity);
    const Shares delta = new_filled - prev_filled;
    // M4-Fix-1 P0-1: a fill is NEVER booked at a price <= 0. No broker price -> the booked average, else the persisted
    // reservation / reference price (tentative: corrected when the deal details arrive), else refused (needs review).
    if (!qty_regressed && !delta.is_positive() && prev_filled.is_positive() && order.pricing_requires_deals && upd.price_is_tentative) {
        order.tentative_fill_price = true;
        ctx.db().atomic([&] {
            ctx.db().set_kv("deals_gross_pending:" + order.id, now, now);
            ctx.db().save_order(order);
        });
    }
    const bool upd_priced = upd.avg_fill_price && upd.avg_fill_price->is_positive();
    Px cum_avg = upd_priced ? *upd.avg_fill_price : Px{};
    if (!cum_avg.is_positive() && order.fill_price && order.fill_price->is_positive()) cum_avg = *order.fill_price;
    if (!cum_avg.is_positive()) cum_avg = order.limit_price;
    order.updated_at = now;

    // P1-15 + H12: gate ANY fractional fill FIRST with FULL 8-dp Ratio precision (zero rounding/epsilon suppression).
    if (qty_regressed && (delta.is_positive() || broker::is_terminal(upd.status))) {
        const std::string reason = "券商結案股數低於先前已確認或觀察到的 " + fmt_g(floor_qty) +
                                   " 股，未解除圈存。請核對成交與撤單明細。";
        return quarantine_to_review(ctx, order, now, reason, reason, evidence_key, "qty_regressed", capture);
    }
    if (upd.has_fractional_fill || upd_exact != Ratio::from_units(upd.filled_qty.count())) {
        const Ratio exact = core::max_of(upd_exact, floor_qty);
        if (order.acknowledged_fractional_qty && exact <= *order.acknowledged_fractional_qty) return std::nullopt;
        if (order.status == OrderStatus::NeedsReview) {
            if (!order.last_fractional_qty || *order.last_fractional_qty != exact) {
                order.last_fractional_qty = exact;
                ctx.db().save_order(order);
            }
            return std::nullopt;
        }
        const std::string px = std::string(prof.cur()) + fmt4(upd.avg_fill_price.value_or(order.limit_price));
        const bool still_live = is_affirmatively_working_trade(upd);
        const std::string live_warn = still_live ? "（剩餘股數仍在掛單中，如需終止請按「重新查詢並撤單」）" : "";
        const std::string note_r = "券商回報含碎股（非整數股）成交（" + fmt_g(exact) + " 股 @ " + px +
                                   "），本機僅支援整數股入帳，已轉待人工核對" + live_warn;
        const std::string ev_r = "委託 " + order.symbol + " 券商回報含碎股（非整數股）成交（" + fmt_g(exact) +
                                 " 股），為防整數股帳本截斷失真已轉待人工核對" + live_warn;
        order.last_fractional_qty = exact;
        return quarantine_to_review(ctx, order, now, note_r, ev_r, "", "", capture);
    }

    if (upd.cancel_evidence_conflict && !upd.price_conflict && !new_filled.is_positive()) {
        const std::string reason = "券商撤單證據有衝突，保留圈存待核對。";
        return quarantine_to_review(ctx, order, now, reason, reason, evidence_key, "cancel_evidence_conflict", capture);
    }
    std::optional<EngineEvent> price_corr;
    const bool official_avg_confirmed = !conflicting && !upd.price_is_tentative && !upd.avg_price_is_fallback && upd_priced;
    const bool corroborated = upd.price_corroborated && official_avg_confirmed && !qty_regressed &&
        (!latched_unverified_cancel_only || broker::is_terminal(upd.status)) &&
        !upd.unverified_cancel && !upd.unproven_working && !order.last_fractional_qty && !order.manual_fill_reversed &&
        (broker::is_terminal(upd.status) || is_affirmatively_working_trade(upd)) &&
        broker_trade_affirmatively_owns_order(ctx, order, upd, true) && proven_fill_price(upd, order.pricing_requires_deals);
    if ((!manual && ((price_latched && *price_lock != "cancel_evidence") || changed_price) && !corroborated) ||
        upd.price_conflict || (upd.cancel_evidence_conflict && !delta.is_positive()) ||
        (price_latched && !official_avg_confirmed && !upd.cancel_evidence_conflict && new_filled.is_positive())) {
        const std::string reason = "券商成交價待確認，已保留圈存。系統將重新核對成交明細。";
        return quarantine_to_review(ctx, order, now, reason, reason, evidence_key, now, capture);
    }
    if (prev_filled.is_positive() && !booked_fills_match(order, ctx.db().list_order_fills(order.id))) {
        const std::string reason = "本機成交明細與帳本不符，未變更帳款。請核對逐筆成交。";
        return quarantine_to_review(ctx, order, now, reason, reason, evidence_key, now, capture);
    }
    if (!manual && !timed_slice && !prof.tw() && delta.is_positive() &&
        ((capture && capture->require_fill_timestamps) || pending == kUsFillTimestamps)) {
        const std::string reason = "同批美股成交缺少完整時間，無法確認月累計費率順序。保留圈存至明細補齊或人工核對。";
        return quarantine_to_review(ctx, order, now, reason, reason, "evidence_pending:" + order.id, kUsFillTimestamps, capture);
    }
    if (basket_leg && !manual && is_affirmatively_working_trade(upd) && !qty_regressed &&
        broker_trade_affirmatively_owns_order(ctx, order, upd, !prof.paper))
        ctx.db().set_kv("etf_working:" + order.id, Json::array({upd.broker_order_id, upd.filled_qty.count()}).dump(), now);
    if (pending && pending != kUsFillTimestamps && !manual && !qty_regressed && !conflicting && !upd.unverified_cancel &&
        (official_avg_confirmed || (!new_filled.is_positive() && !price_latched)) &&
        (is_affirmatively_working_trade(upd) || broker::is_terminal(upd.status)) &&
        (prof.paper || broker_trade_affirmatively_owns_order(ctx, order, upd, true))) {
        ctx.db().delete_kv("evidence_pending:" + order.id);
        if (!new_filled.is_positive()) ctx.db().delete_kv("deals_gross_pending:" + order.id);
    }
    const bool deals_cover_prev = !upd.deals_qty.is_positive() || upd.deals_qty >= prev_filled || (official_avg_confirmed && upd.deals.empty());
    const bool deals_gross_pending = !prof.paper && order.filled_quantity.is_positive() && ctx.db().get_kv("deals_gross_pending:" + order.id).has_value();
    const bool has_confirmed_prefix = prev_filled.is_positive() && (!order.tentative_fill_price || ctx.db().get_kv("confirmed_fill_prefix:" + order.id).has_value());
    const std::optional<Money> prev_direct_gross = !delta.is_positive() ? exact_direct_gross(upd, order.filled_quantity) : std::nullopt;
    const bool has_higher_quality_exact =
        !qty_regressed && !upd.price_is_tentative && order.filled_quantity.is_positive() && prev_direct_gross.has_value() &&
        (deals_gross_pending || order.tentative_fill_price);
    const bool wants_tentative_corr =
        (!qty_regressed && deals_cover_prev && order.tentative_fill_price && official_avg_confirmed && prev_filled.is_positive()) ||
        has_higher_quality_exact;
    const Px old_tent_px = order.fill_price.value_or(order.limit_price);
    // P1-07: when a second partial fill arrives with per-deal breakdown covering prev_filled, price ONLY the prior
    // prefix deals against prev_filled instead of retroactively imposing the combined cumulative average on sold shares!
    const std::optional<PrefixDealCost> prev_deals_pref =
        (!qty_regressed && delta.is_positive() && prev_filled.is_positive()) ? prefix_deals_cost(upd.deals, prev_filled)
                                                                             : std::nullopt;
    const Px prev_corr_px = prev_deals_pref ? prev_deals_pref->avg_price
                                            : ((upd.avg_fill_price && upd.avg_fill_price->is_positive()) ? *upd.avg_fill_price : old_tent_px);
    std::optional<Money> prev_exact_cum =
        prev_deals_pref ? std::optional<Money>(prev_deals_pref->exact_cum)
                        : ((!qty_regressed && order.filled_quantity.is_positive() &&
                            (prev_direct_gross.has_value() || (upd.exact_avg_fill_price && upd.exact_avg_fill_price->is_positive())))
                               ? std::optional<Money>(exact_cum_value(upd, cum_avg, order.filled_quantity, !delta.is_positive()))
                               : std::nullopt);
    std::optional<Money> prev_exact_gross = prev_deals_pref ? std::optional<Money>(prev_deals_pref->exact_gross) : prev_direct_gross;
    // R12-01: when aggregate-only confirmation carries a new increment on an order with a confirmed prefix, lock
    // the confirmed prefix and split only (new_total - confirmed_gross) proportionally across prior/new suffix shares!
    if (!qty_regressed && delta.is_positive() && !prev_deals_pref && !upd.price_is_tentative && !upd.avg_price_is_fallback) {
        const Money new_tot_cum = exact_cum_value(upd, cum_avg, new_filled, true);
        const Money new_tot_g = exact_direct_gross(upd, new_filled).value_or(r2(new_tot_cum));
        if (!compute_prefix_aware_prev_targets(ctx, order, new_filled, new_tot_cum, new_tot_g,
                                               prev_exact_cum, prev_exact_gross)) {
            ctx.db().set_kv("deals_gross_pending:" + order.id, now, now);
            const std::string reason = "扣除已確認成交後，剩餘金額或成交價不符合原委託。未更動帳款，請核對券商明細。";
            return quarantine_to_review(ctx, order, now, reason, reason, evidence_key, now, capture);
        }
    }
    const Money prev_target_gross = prev_exact_gross ? *prev_exact_gross : (prev_exact_cum ? r2(*prev_exact_cum) : Money{});
    const bool exact_gross_changed = (prev_exact_gross.has_value() || prev_exact_cum.has_value()) &&
                                     (prev_target_gross != r2(order.notional_usd) ||
                                      (prev_exact_cum && *prev_exact_cum != order.cum_filled_value_usd));
    const bool fee_ov_lowers_booked = manual_fee_override && r2(*manual_fee_override) < r2(order.booked_fee_usd);
    // H16: trigger per-chunk deal replay even when aggregate avg/notional is unchanged (zero-sum multi-deal divergence!).
    const bool clock_changed = !manual && !qty_regressed && prev_filled.is_positive() && official_avg_confirmed &&
                               needs_fill_time_correction(ctx, order, upd);
    const bool chunk_deals_diverged = clock_changed || (
        !qty_regressed && !upd.price_is_tentative && !upd.deals.empty() && order.filled_quantity.is_positive() &&
        (deals_gross_pending || order.tentative_fill_price) &&
        deals_diverge_from_order_fills(ctx, order.id, upd.deals));
    const bool price_or_gross_changed =
        (prev_corr_px != old_tent_px) || exact_gross_changed || fee_ov_lowers_booked || chunk_deals_diverged ||
        // Equal totals can still redistribute a minimum fee across provisional fills and intervening sales.
        (order.tentative_fill_price && official_avg_confirmed &&
         (has_confirmed_prefix || (order.pricing_requires_deals && !upd.deals.empty())));
    // R7-08 + R11-01: NEVER let a tentative/fallback update rewrite an order that already holds a confirmed prefix!
    const bool defer_tentative_into_fill =
        !qty_regressed && delta.is_positive() && !upd.avg_price_is_fallback && !(upd.price_is_tentative && has_confirmed_prefix) &&
        (order.tentative_fill_price || chunk_deals_diverged || (deals_gross_pending && prev_deals_pref.has_value())) &&
        order.filled_quantity.is_positive() && upd.avg_fill_price && upd.avg_fill_price->is_positive() && price_or_gross_changed;
    if ((wants_tentative_corr || chunk_deals_diverged) && !defer_tentative_into_fill && !delta.is_positive()) {
        if (price_or_gross_changed) {
            bool corr_unrecon = false;
            price_corr = apply_tentative_price_correction(ctx, order, prev_corr_px, &s, false,
                                                          manual_fee_override, false, prev_exact_cum, prev_exact_gross,
                                                          upd.deals.empty() ? nullptr : &upd.deals,
                                                          capture ? &capture->correction : nullptr, &corr_unrecon, false, upd.exact_avg_fill_price);
            if (corr_unrecon) {
                const std::string reason = "歷史成交、超賣分攤、轉移部位或網格格位成本無法一致還原，已中止確價並鎖定待人工核對";
                if (order.status == OrderStatus::NeedsReview) { ctx.db().set_kv(evidence_key, now, now); return std::nullopt; }
                return quarantine_to_review(ctx, order, now, reason, reason, evidence_key, now, capture);
            }
            // An aggregate correction settles the economics but does not replace a later deal breakdown.
            if (!prof.paper && !manual && !corroborated && upd.exact_avg_fill_price && !upd.exact_cum_gross)
                ctx.db().set_kv("deals_gross_pending:" + order.id, now, now);
            if (auto fresh = ctx.db().get_order_by_id(order.id)) order = std::move(*fresh);
            order.updated_at = now;
        } else {
            if (order.tentative_fill_price) {
                if (!booked_fills_match(order, ctx.db().list_order_fills(order.id))) {
                    const std::string reason = "成交明細與帳本金額不符，未變更帳款。請核對券商成交紀錄。";
                    return quarantine_to_review(ctx, order, now, reason, reason, evidence_key, now, capture);
                }
                order.pricing_requires_deals = order.tentative_fill_price = false;
                ctx.db().save_order(order); ctx.db().delete_kv("confirmed_fill_prefix:" + order.id); ctx.db().delete_kv("confirmed_fill_prefix_cum:" + order.id);
            }
            if (has_higher_quality_exact && upd.exact_cum_gross && (!upd.deals.empty() || ctx.db().list_order_fills(order.id).size() <= 1U))
                ctx.db().delete_kv("deals_gross_pending:" + order.id);
        }
    }
    if (!order.tentative_fill_price && official_avg_confirmed && !qty_regressed) {
        ctx.db().delete_kv("price_conflict:" + order.id);
        if (corroborated && !delta.is_positive()) ctx.db().delete_kv("deals_gross_pending:" + order.id);
    }
    if (price_corr && !delta.is_positive() && !(capture && capture->defer_side_effects)) { ctx.touch(); ctx.emit(*price_corr); }
    if (order.filled_quantity >= order.quantity) {
        if (!qty_regressed && upd.unverified_cancel && (order.tentative_fill_price || upd.price_is_tentative)) {
            const std::string r = "券商回報全數成交撤單但缺少官方成交價，已鎖定待人工核對";
            return quarantine_to_review(ctx, order, now, r, r, "unverified_cancel:" + order.id, now, capture);
        }
        const bool incoming_priced = !upd.price_is_tentative && !upd.avg_price_is_fallback && upd.avg_fill_price && upd.avg_fill_price->is_positive();
        if (order.status == OrderStatus::NeedsReview && !qty_regressed && !upd.unverified_cancel &&
            !order.tentative_fill_price && incoming_priced && !upd.has_fractional_fill && !order.last_fractional_qty.has_value() &&
            !order.manual_fill_reversed && upd.status == TradeStatus::Filled && upd.filled_qty >= order.quantity &&
            (operator_targeted || prof.paper || broker_trade_affirmatively_owns_order(ctx, order, upd, true))) {
            ctx.db().atomic([&] {
                set_status(order, OrderStatus::Filled);
                ctx.db().delete_kv("unverified_cancel:" + order.id); ctx.db().delete_kv("identity_conflict:" + order.id);
                order.note += " | 券商 API 重新確認委託已全數成交，自動解除待核對狀態";
                ctx.db().save_order(order); set_bot_leg_status(ctx, order, LegStatus::Filled);
                settle_t1();
            });
            ctx.touch();
            Json p = Json::object(); p["order"] = order_json(order); p["previous_status"] = "needs_review";
            p["reason"] = "券商 API 已重新確認委託 " + order.symbol + " 全數成交，自動解除待核對鎖定";
            EngineEvent ev = make_event("order_reconciled", std::move(p)); ctx.emit(ev); return ev;
        }
        return price_corr;  // never downgrade a fully filled order
    }

    if (delta.is_positive() && !cum_avg.is_positive()) {
        if (order.status == OrderStatus::NeedsReview) return price_corr;
        const std::string reason = "券商回報成交 " + std::to_string(delta.count()) + " 股但未提供成交價，且本機無參考價可暫列，為防以 0 元入帳已轉待人工核對（未入帳）";
        return quarantine_to_review(ctx, order, now, reason, "委託 " + order.symbol + " " + reason, "", "", capture);
    }
    if (delta.is_positive()) {
        const bool was_terminal = order.status == OrderStatus::Cancelled || order.status == OrderStatus::Rejected ||
                                  order.status == OrderStatus::NeedsReview || order.status == OrderStatus::Expired;
        const bool was_working = order.status == OrderStatus::Submitted || order.status == OrderStatus::PartiallyFilled;
        const bool full = new_filled >= order.quantity;
        const bool cancelled_rem = !upd.unverified_cancel && !conflicting && !full &&
                                   (upd.status == TradeStatus::Cancelled || upd.status == TradeStatus::Rejected);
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
        auto after_fill = order;
        after_fill.filled_quantity = new_filled;  // The close proof applies to the post-fill remainder.
        const bool rem_unproven = cancelled_rem && upd.status == TradeStatus::Cancelled && was_working &&
                                  order_session_closed(ctx, order) && !cancel_roll_proven(ctx, after_fill);
        const bool spot = order.leg_type == LegType::Spot || !order.bot_id;
        Px quote_px = cum_avg;
        // R8-24: CustomEtf sells never consume quote_px; exclude them so zero external RPC runs under LedgerDb::mutex_!
        if (order.action == core::Action::Sell && !spot && order.leg_type != LegType::CustomEtf) {
            if (capture && capture->pre_fetched_quote_px && capture->pre_fetched_quote_px->is_positive()) {
                quote_px = *capture->pre_fetched_quote_px;  // R7-30: zero external RPC while holding LedgerDb::mutex_!
            } else {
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
        }
        bool inserted = true, abort_unreconstructible = false, abort_nonpos_delta = false;
        FillResult fr;
        bool late_spot = false;
        std::vector<std::string> cancel_rolled_child_oids;
        std::optional<EngineEvent> eod_roll;
        const bool natural_eod = cancelled_rem && upd.status == TradeStatus::Cancelled && was_working && !rem_unproven &&
            !order.user_cancel_requested && !order.cancel_attempts && order_session_closed(ctx, order) &&
            !ctx.kill().latched() && !ctx.kill().is_active(s.kill_switch);
        try {
        ctx.db().atomic([&] {
            const auto rows = ctx.db().list_order_fills(order.id);
            if (!booked_fills_match(order, rows)) throw UnreconstructibleRollback{};
            const auto pre_pools = ctx.pools();
            const Money pre_pnl = (capture && !timed_slice && spot) ? ctx.db().total_manual_realized_pnl() : Money{};
            const bool pre_fill_tentative = order.tentative_fill_price;
            if (defer_tentative_into_fill) {
                std::optional<Money> prev_fee_ov;
                if (manual_fee_override && new_filled.is_positive())
                    prev_fee_ov = mul_frac_2dp(r2(*manual_fee_override), prev_filled.count(), new_filled.count());
                price_corr = apply_tentative_price_correction(ctx, order, prev_corr_px, &s, false, prev_fee_ov,
                                                              upd.price_is_tentative, prev_exact_cum, prev_exact_gross,
                                                              upd.deals.empty() ? nullptr : &upd.deals,
                                                              capture ? &capture->correction : nullptr, &abort_unreconstructible);
                if (abort_unreconstructible) throw UnreconstructibleRollback{};
                if (auto fresh = ctx.db().get_order_by_id(order.id)) order = std::move(*fresh);
                order.updated_at = now;
            }
            const Money prev_cum = order.cum_filled_value_usd.is_positive() ? order.cum_filled_value_usd
                                                                            : notional_4dp(order.fill_price.value_or(order.limit_price), prev_filled);
            const Money prev_notional_r2 = prev_filled.is_positive() ? (order.notional_usd.is_positive() ? r2(order.notional_usd) : r2(prev_cum)) : Money{};
            const std::optional<Money> direct_gross = exact_direct_gross(upd, new_filled);
            const bool use_fallback_inc = prev_filled.is_positive() && !direct_gross.has_value() &&
                                          (!upd.avg_fill_price || !upd.avg_fill_price->is_positive() || upd.avg_price_is_fallback);
            Money new_cum = exact_cum_value(upd, cum_avg, new_filled, true);
            Money new_notional_r2 = direct_gross ? *direct_gross : r2(new_cum);
            Money delta_val = new_cum - prev_cum;
            Money delta_gross = prev_filled.is_positive() ? r2(new_notional_r2 - prev_notional_r2) : new_notional_r2;
            Px delta_px = (prev_filled.is_positive() && delta_val.is_positive()) ? per_share_4dp(delta_val, delta.count()) : cum_avg;
            Px booked_cum_avg = cum_avg;
            const bool tentative_inc = use_fallback_inc || (prev_filled.is_positive() && !direct_gross.has_value() &&
                                                            upd.price_is_tentative && (!delta_val.is_positive() || !delta_gross.is_positive()));
            if (tentative_inc) {
                delta_val = notional_4dp(cum_avg, delta); delta_gross = r2(delta_val);
                new_cum = prev_cum + delta_val; new_notional_r2 = r2(prev_notional_r2 + delta_gross);
                delta_px = cum_avg; booked_cum_avg = per_share_4dp(new_cum, new_filled.count());
            }
            if (!delta_val.is_positive() || !delta_gross.is_positive()) throw NonPosDeltaRollback{};  // NEW-R11-P1-1: true ROLLBACK!
            if (!within_limit(order, delta_px, delta, delta_val) ||
                !within_limit(order, booked_cum_avg, new_filled, new_cum, new_notional_r2, upd.exact_avg_fill_price)) throw UnreconstructibleRollback{};
            if (prev_filled.is_positive() && has_confirmed_prefix && !tentative_inc &&
                !feasible_fill_suffix(order, delta.count(), delta_val, delta_gross)) throw UnreconstructibleRollback{};
            if (!materialize_legacy_execution(ctx, order)) throw UnreconstructibleRollback{};
            if (manual_fee_override && r2(*manual_fee_override) < r2(order.booked_fee_usd)) {
                throw EngineError("累計手續費（" + std::string(prof.cur()) + fmt2(r2(*manual_fee_override)) +
                                  "）不得低於已入帳手續費（" + std::string(prof.cur()) + fmt2(r2(order.booked_fee_usd)) + "）");
            }
            const auto& created = capture && capture->fill_created_at_override ? *capture->fill_created_at_override : now;
            // Only inherit single-deal seq when calendar-dated (sync_slices::dated); attaching an undated offset
            // seq to wall-clock `now` would sort earlier fills after later seq-less fills in the same second.
            const auto* single_deal = (upd.deals.size() == 1U && upd.deals.front().ts_utc_ms &&
                                       *upd.deals.front().ts_utc_ms >= core::kMsPerDay && !upd.deals.front().seq.empty())
                                          ? &upd.deals.front()
                                          : nullptr;
            const std::optional<std::string> deal_seq = capture && capture->fill_deal_seq_override
                ? capture->fill_deal_seq_override
                : (single_deal ? std::optional<std::string>(single_deal->seq) : std::nullopt);
            const auto before = us_fee_before_insert(ctx, created, deal_seq, order.id);
            const Money delta_fee = manual_fee_override ? r2(*manual_fee_override) - order.booked_fee_usd
                : next_fill_fee(ctx, order, delta, delta_px, delta_gross, s, {}, before.used_before);
            storage::OrderFill f{new_id("fill-", 10), order.id, order.broker_order_id, order.symbol,
                                 std::string(core::to_string(order.action)), delta, new_filled, delta_px, delta_gross, delta_fee, created,
                                 {}, {}, {}, deal_seq};
            bind_execution_cycle(ctx, order, created);
            if (record_execution(ctx, f, &order) != FillWrite::Inserted) throw UnreconstructibleRollback{};
            if (!capture || !capture->fill_created_at_override)
                ctx.db().set_kv("unverified_fill_time:" + order.id, "1", now);
            order.legacy_without_fills = false;
            const bool prev_exact = !pre_fill_tentative && !deals_gross_pending;  // AG-R9-P2-2 + AG-R10-P3-3
            order.filled_quantity = new_filled;
            order.cum_filled_value_usd = new_cum;
            order.fill_price = booked_cum_avg;
            order.tentative_fill_price = !official_avg_confirmed;
            if (official_avg_confirmed) {
                order.pricing_requires_deals = false;
                ctx.db().delete_kv("price_conflict:" + order.id);
            }
            if (order.tentative_fill_price && !pre_fill_tentative && prev_filled.is_positive()) {
                ctx.db().set_kv("confirmed_fill_prefix:" + order.id, std::to_string(prev_filled.count()), now);
                ctx.db().set_kv("confirmed_fill_prefix_cum:" + order.id, std::to_string(prev_cum.raw()), now);
            } else if (!order.tentative_fill_price) {
                ctx.db().delete_kv("confirmed_fill_prefix:" + order.id);
                ctx.db().delete_kv("confirmed_fill_prefix_cum:" + order.id);
            }
            // P1-06 + R8-02 + AG-R9-P2-2: if prior chunk was ALREADY exact, delta_gross = exact_cum - exact_prev is exact!
            const bool multi_chunk_deals_ok =
                !prev_filled.is_positive() || prev_exact || (!upd.deals.empty() && prev_deals_pref.has_value());
            if (official_avg_confirmed && ((upd.exact_cum_gross && direct_gross && multi_chunk_deals_ok) ||
                corroborated || prof.paper || manual_fee_override.has_value())) {
                ctx.db().delete_kv("deals_gross_pending:" + order.id);
            } else {
                ctx.db().set_kv("deals_gross_pending:" + order.id, now, now);
            }
            if (timed_slice && pending == kUsFillTimestamps && new_filled == capture->sync_report_qty && official_avg_confirmed)
                ctx.db().delete_kv("evidence_pending:" + order.id);
            const bool keep_review_on_partial = !full && !cancelled_rem &&
                (latched_unverified_cancel || ctx.db().get_kv("evidence_pending:" + order.id) || !is_affirmatively_working_trade(upd));
            // R9-12: full-qty unpriced cancel/reject with tentative limit price stays NeedsReview until confirmed price arrives!
            const bool full_unpriced_cancel = full && (upd.cancel_evidence_conflict || (upd.unverified_cancel && order.tentative_fill_price));
            const bool anomaly_pending = order.review_kind == "deal_anomaly" && !official_avg_confirmed;
            set_status(order, full_unpriced_cancel || anomaly_pending
                                  ? OrderStatus::NeedsReview
                                  : (full ? OrderStatus::Filled
                                          : (cancelled_rem ? OrderStatus::Cancelled
                                                           : (keep_review_on_partial ? OrderStatus::NeedsReview
                                                                                     : (keep_cp ? OrderStatus::CancelPending
                                                                                                : OrderStatus::PartiallyFilled)))));
            if (cancelled_rem && upd.status == TradeStatus::Rejected) order.reject_category = classify_order_rejection(upd.message);
            if (order.status == OrderStatus::NeedsReview && (upd.unverified_cancel || latched_unverified_cancel_only))
                order.review_kind = "cancel_unverified";
            if ((full && !full_unpriced_cancel) || (cancelled_rem && !upd.unverified_cancel)) {
                ctx.db().delete_kv("unverified_cancel:" + order.id);
                ctx.db().delete_kv("identity_conflict:" + order.id);
            } else if (upd.unverified_cancel) {
                ctx.db().set_kv("unverified_cancel:" + order.id, now, now);
            }
            if (keep_cp && !keep_review_on_partial) {
                if (fill_user_or_kill_cancel) order.user_cancel_requested = true;
                if (!was_cp) order.next_cancel_retry_at = preserved_cancel_retry_iso(ctx, order, now);
            }
            order.notional_usd = new_notional_r2;
            order.booked_fee_usd = r2(order.booked_fee_usd + delta_fee);
            order.fee_usd = order.booked_fee_usd;  // C3: order.fee_usd === booked_fee_usd === cash_charged always!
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
            if (cancelled_rem && !natural_eod) settle_t1();  // save_order retires the later leg's wake link.
            ctx.db().save_order(order, natural_eod);
            const FillDelta d{delta, delta_px, delta_gross, delta_fee, full, f.id, (capture && capture->fill_created_at_override) || !before.displaced.empty()};
            std::optional<storage::BotConfig> bot = spot ? std::nullopt : ctx.db().get_bot(*order.bot_id);
            const bool timed_owner = d.check_chronology && !spot && (bot || basket_leg);
            const auto ledger_start = timed_owner && order.action == core::Action::Sell ? ctx.db().max_ledger_rowid() : 0;
            if (timed_owner && bot && order.action == core::Action::Sell && order.cycle_count != bot->cycle_count)
                throw UnreconstructibleRollback{};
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
            if (timed_owner) replay_owner(ctx, order, f.id, &fr, ledger_start);
            settle_t1();
            if (!manual && !manual_fee_override && prev_filled.is_positive()) redistribute_us_minimum(ctx, order, s);
            if (cancelled_rem) {
                revert_bot_leg_after_cancel(ctx, order);
            } else if (keep_review_on_partial) {
                set_bot_leg_status(ctx, order, LegStatus::Unknown);
            } else if (!full && (keep_cp || was_unclear)) {
                set_bot_leg_status(ctx, order, keep_cp ? LegStatus::CancelPending : LegStatus::Submitted,
                                   order.broker_order_id.empty() ? order.id : order.broker_order_id);
            }
            reconcile_rolled_comps_on_fill(ctx, order, delta, now, s, fr.alerts, cancel_rolled_child_oids);
            if (natural_eod) eod_roll = settle_session_expiry(ctx, order, s.kill_switch);
            if (capture && !timed_slice) {
                const auto post = ctx.pools();
                capture->broker_cash = r2(post.broker_cash_usd - pre_pools.broker_cash_usd);
                capture->skimmed_pool = r2(post.skimmed_cash_pool_usd - pre_pools.skimmed_cash_pool_usd);
                capture->manual_realized_pnl = spot ? r2(ctx.db().total_manual_realized_pnl() - pre_pnl) : Money{};
                if (order.leg_type == LegType::CustomEtf && order.bot_id) {
                    const auto e = ctx.db().get_custom_etf(*order.bot_id);
                    capture->post_etf_json = e ? storage::codec::owner_ledger_json(*e) : Json(nullptr);
                } else if (!spot && order.bot_id) {
                    const auto b = ctx.db().get_bot(*order.bot_id);
                    capture->post_bot_json = b ? storage::codec::owner_ledger_json(*b) : Json(nullptr);
                } else {
                    const auto p = ctx.db().get_manual_position(order.symbol);
                    capture->post_manual_pos_json = p ? storage::codec::owner_ledger_json(*p) : Json(nullptr);
                }
            }
            if (manual && capture->correction.defer_cascade) capture->correction.fee_history.insert(before.displaced.begin(), before.displaced.end());
            else cascade_us_fees(ctx, order.id, before.displaced, s);
        });
        } catch (const UnreconstructibleRollback&) {
            abort_unreconstructible = true; inserted = false; price_corr.reset();
            if (capture) capture->correction = CorrectionCapture{};
            if (auto fresh = ctx.db().get_order_by_id(order.id)) order = std::move(*fresh);
        } catch (const NonPosDeltaRollback&) {
            abort_nonpos_delta = true; inserted = false; price_corr.reset();
            if (capture) capture->correction = CorrectionCapture{};
            if (auto fresh = ctx.db().get_order_by_id(order.id)) order = std::move(*fresh);
        }
        if (abort_unreconstructible || abort_nonpos_delta) {
            if (!manual) ctx.db().set_kv("deals_gross_pending:" + order.id, now, now);
            const std::string reason = abort_unreconstructible
                                           ? "歷史成交、超賣分攤、轉移部位或網格格位成本無法一致還原，已中止本次確價與新增成交入帳並鎖定待人工核對"
                                           : "券商回報新增成交後之累計金額低於先前已入帳金額，為防產生負成交本金已中止入帳並鎖定待人工核對";
            if (order.status == OrderStatus::NeedsReview) { ctx.db().set_kv(evidence_key, now, now); return std::nullopt; }
            return quarantine_to_review(ctx, order, now, reason, reason, evidence_key, now, capture);
        }
        if (!inserted) return std::nullopt;
        EngineEvent result = fr.event;
        if (late_spot) { result.type = "late_fill_recovered"; result.payload["event"] = result.type; }
        auto finish_post_commit = [&ctx, order, price_corr, result, alerts = std::move(fr.alerts),
                                   cycle_reset_prev = fr.cycle_reset_prev, full, cancelled_rem, was_working,
                                   was_terminal, rem_unproven, late_spot, delta, spot, natural_eod, eod_roll = std::move(eod_roll),
                                   cancel_ids = std::move(cancel_rolled_child_oids), upd_st = upd.status,
                                   tw = prof.tw()]() mutable {
            ctx.touch();
            if (price_corr) ctx.emit(*price_corr);
            if (full || cancelled_rem || !remaining(order).is_positive()) update_buy_post_snap_on_terminal(ctx, order);
            else if (auto* ps = ctx.balance().find(order.id); ps != nullptr && order.action == core::Action::Buy) ps->remaining_qty = remaining(order);
            invalidate_live_balance_cache(ctx);
            ctx.backoff().clear(order.symbol, order.action);
            ctx.emit_and_notify(result);
            for (const auto& a : alerts) {
                if (etf::is_silent_fill_alert(a.type)) ctx.emit(a);
                else ctx.emit_and_notify(a);
            }
            if (cycle_reset_prev && order.bot_id) cancel_old_cycle_open_orders(ctx, *order.bot_id, *cycle_reset_prev);
            for (const auto& cid_oid : cancel_ids) {
                try { (void)request_cancel_order(ctx, cid_oid, "原委託 " + order.id + " 延遲成交，自動撤銷隔日重複衍生委託"); }
                catch (const std::exception& ce) { log_event(core::LogLevel::Error, "rolled_comp_duplicate_cancel_failed", {{"order_id", cid_oid}, {"error", std::string(ce.what())}}); }
            }
            if (cancelled_rem && upd_st == TradeStatus::Cancelled) {
                const bool session_over = was_working && order_session_closed(ctx, order);
                if (was_working && !session_over && tw && order.bot_id &&
                    (order.leg_type == LegType::Tranche || order.leg_type == LegType::TpTier) &&
                    !(order.leg_type == LegType::TpTier && order.leg_index == 3)) hold_bot_leg_after_user_cancel(ctx, order);
                if (rem_unproven) unproven_cancel_alert(ctx, order);
                else if (natural_eod) emit_rolled_event(ctx, eod_roll);
                else if (session_over || order.closure_cancel_date) (void)roll_cancelled_intent(ctx, order, session_over);
            }
            if (was_terminal && !late_spot) {
                ctx.emit_and_notify(make_event("late_fill_recovered", Json{{"order", order_json(order)}, {"delta_qty", delta.count()}}));
            }
            if (spot) (void)reconcile_position_protections(ctx, order.symbol);
        };
        if (capture != nullptr && capture->defer_side_effects) capture->post_commit.push_back(std::move(finish_post_commit));
        else finish_post_commit();
        result.payload["_notified"] = true;
        return result;
    }
    if (core::is_terminal(order.status)) return price_corr;
    if (upd.status == TradeStatus::Cancelled || upd.status == TradeStatus::Rejected) {
        if (upd.unverified_cancel) {
            const std::string reason = "券商尚未確認撤單，仍保留圈存。請按「重新查詢並撤單」或至券商確認。";
            return quarantine_to_review(ctx, order, now, reason, reason, "unverified_cancel:" + order.id, now, capture);
        }
        const bool cancelled = upd.status == TradeStatus::Cancelled;
        const bool unrequested = cancelled && (order.status == OrderStatus::Submitted || order.status == OrderStatus::PartiallyFilled);
        const bool session_over = unrequested && order_session_closed(ctx, order);
        const bool roll_unproven = session_over && !cancel_roll_proven(ctx, order);
        if (unrequested && !session_over && prof.tw() && order.bot_id &&
            (order.leg_type == LegType::Tranche || order.leg_type == LegType::TpTier) &&
            !(order.leg_type == LegType::TpTier && order.leg_index == 3)) hold_bot_leg_after_user_cancel(ctx, order);
        const core::RejectCategory cat = classify_order_rejection(upd.message);
        const bool natural_eod = cancelled && unrequested && session_over && !roll_unproven && !order.user_cancel_requested &&
            !order.cancel_attempts && !ctx.kill().latched() && !ctx.kill().is_active(s.kill_switch);
        std::optional<EngineEvent> paused, comp_reconciled, eod_roll;
        ctx.db().atomic([&] {
            set_status(order, cancelled ? OrderStatus::Cancelled : OrderStatus::Rejected);
            if (!cancelled) order.reject_category = cat;
            if (price_latched && !order.filled_quantity.is_positive()) {
                order.tentative_fill_price = false;
                ctx.db().delete_kv("price_conflict:" + order.id);
                ctx.db().delete_kv("deals_gross_pending:" + order.id);
            }
            ctx.db().delete_kv("unverified_cancel:" + order.id); ctx.db().delete_kv("identity_conflict:" + order.id);
            if (!upd.message.empty()) order.note += " | 券商回報：" + upd.message;
            if (roll_unproven) end_unproven_intent(order);
            else if (cancelled && unrequested && !order.user_cancel_requested && session_over) ctx.db().set_kv("pprot_eod_proven:" + order.id, now, now);
            if (!natural_eod) settle_t1();  // Consume the wake link before save_order deletes it on rejection or cancellation.
            ctx.db().save_order(order, natural_eod); revert_bot_leg_after_cancel(ctx, order);
            if (natural_eod) eod_roll = settle_session_expiry(ctx, order, s.kill_switch);
            if (!cancelled && order.bot_id && order.leg_type != LegType::CustomEtf && order.leg_type != LegType::Spot) {
                if (auto eb = ctx.db().get_bot(*order.bot_id); eb && eb->custom_etf_id)
                    etf::note_leg_failure(ctx, order, upd.message.empty() ? "券商事後拒單" : upd.message);
                if (auto bot = ctx.db().get_bot(*order.bot_id); bot && !bot->custom_etf_id) {
                    paused = record_bot_rejection(*bot, upd.message.empty() ? "券商事後拒單" : upd.message, order.action, cat, ctx.now_ms(), prof);
                    ctx.db().save_bot(*bot, ctx.now_iso());
                }
            }
            if (!etf::stop_failed_rebalance(ctx, order) && !cancelled && !operator_targeted)
                comp_reconciled = reconcile_executed_rejection(ctx, order);
        });
        ctx.touch(); update_buy_post_snap_on_terminal(ctx, order); invalidate_live_balance_cache(ctx);
        if (comp_reconciled) ctx.emit(*comp_reconciled);
        if (!cancelled) ctx.backoff().record(order.symbol, order.action, cat, upd.message, ctx.mono_ms());
        Json p = Json::object(); p["order"] = order_json(order);
        p["reason"] = upd.message.empty() ? (cancelled ? "券商已確認撤單，剩餘圈存已解除。請核對先前成交。"
                                                       : "券商已拒絕委託，剩餘圈存已解除。請核對委託條件。")
                                            : upd.message;
        if (roll_unproven) p["reason"] = kUnprovenCancelNote;
        else if (natural_eod) {
            if (eod_roll) {
                emit_rolled_event(ctx, eod_roll);
                const Json& rp = eod_roll->payload;
                p["intent_rolled"] = rp.contains("compensation") ? rp["compensation"] : (rp.contains("item") ? rp["item"] : Json());
            }
        } else if (session_over || (cancelled && order.closure_cancel_date)) {
            if (auto roll = roll_cancelled_intent(ctx, order, session_over)) {
                const Json& rp = roll->payload;
                p["intent_rolled"] = rp.contains("compensation") ? rp["compensation"] : (rp.contains("item") ? rp["item"] : Json());
            }
        }
        EngineEvent ev = make_event(cancelled ? "order_cancelled" : "order_rejected", std::move(p));
        if (cancelled && !roll_unproven) ctx.emit(ev);
        else { ctx.emit_and_notify(ev); ev.payload["_notified"] = true; }
        if (paused) ctx.emit_and_notify(*paused);
        if (order.leg_type == LegType::Spot || !order.bot_id) (void)reconcile_position_protections(ctx, order.symbol);
        return ev;
    }
    if (upd.status == TradeStatus::Unknown && upd.status_detail == broker::kInactivePending) {
        return price_corr;  // P0-1 + P1-6: not yet acknowledged -> keep reserved & locked, preserve price_corr
    }
    if (upd.status == TradeStatus::Unknown) {
        if (order.status == OrderStatus::NeedsReview) {
            if (upd.unverified_cancel) return quarantine_to_review(ctx, order, now, "", "", "unverified_cancel:" + order.id, now, capture);
            return price_corr;
        }
        const std::string reason = upd.message.empty() ? "券商回傳狀態或單位不明，已轉待人工核對" : upd.message;
        return quarantine_to_review(ctx, order, now, reason, reason,
                                    upd.unverified_cancel ? ("unverified_cancel:" + order.id) : "", now, capture);
    }
    if ((order.status == OrderStatus::NeedsReview || order.status == OrderStatus::Unknown ||
         order.status == OrderStatus::PendingSubmit) &&
        !latched_unverified_cancel_only && !qty_regressed && !ctx.db().get_kv("evidence_pending:" + order.id) &&
        is_affirmatively_working_trade(upd) &&
        !order.broker_order_id.empty() && !order.last_fractional_qty.has_value() && !order.manual_fill_reversed &&
        !upd.has_fractional_fill && upd.filled_qty <= order.filled_quantity &&
        (operator_targeted || prof.paper || broker_trade_affirmatively_owns_order(ctx, order, upd, true))) {
        bool kill_active = ctx.kill().latched();
        if (!kill_active) {
            try { kill_active = ctx.kill().is_active(); } catch (const std::exception&) { kill_active = true; }
        }
        const bool user_or_kill_cancel = kill_active || order.user_cancel_requested;
        const bool engine_cancel = order.cancel_attempts > 0 || order.closure_cancel_date.has_value() || order.mkt_reprice_requested;
        const bool must_cancel = user_or_kill_cancel || engine_cancel;
        const OrderStatus next_st = must_cancel ? OrderStatus::CancelPending
                                                : (order.filled_quantity.is_positive() ? OrderStatus::PartiallyFilled : OrderStatus::Submitted);
        const std::string prev_st(core::to_string(order.status));
        ctx.db().atomic([&] {
            set_status(order, next_st); ctx.db().delete_kv("identity_conflict:" + order.id);
            if (must_cancel) {
                if (user_or_kill_cancel) order.user_cancel_requested = true;
                order.next_cancel_retry_at = preserved_cancel_retry_iso(ctx, order, now);
                order.note += " | 券商 API 重新確認委託仍在掛單中，已立即切回撤單中自動補撤";
            } else {
                order.note += " | 券商 API 重新確認委託仍在掛單中，已自動恢復狀態";
            }
            ctx.db().save_order(order);
            settle_t1();
            set_bot_leg_status(ctx, order, must_cancel ? LegStatus::CancelPending : LegStatus::Submitted, order.broker_order_id);
        });
        ctx.touch();
        Json p = Json::object(); p["order"] = order_json(order); p["previous_status"] = prev_st;
        p["reason"] = "券商 API 已重新確認委託 " + order.symbol + " (" + order.broker_order_id + ") 仍在掛單中，已自動解除異常鎖定";
        EngineEvent ev = make_event("order_reconciled", std::move(p)); ctx.emit(ev);
        if (order.leg_type == LegType::Spot || !order.bot_id) (void)reconcile_position_protections(ctx, order.symbol);
        return ev;
    }
    return price_corr;
}

}  // namespace gt::engine
