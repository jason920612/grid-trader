#include "engine/comp_budget.hpp"
#include "engine/comp_rejection.hpp"
#include "storage/ledger_db_engine.hpp"
#include "core/civil_time.hpp"
#include "engine/bot_legs.hpp"
#include "engine/bot_rules.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_bot_plan.hpp"
#include "engine/etf/etf_common.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/reservations.hpp"
#include "engine/working_evidence.hpp"
#include "market/reject_classifier.hpp"
#include "storage/codec_comp.hpp"

#include <algorithm>

namespace gt::engine {
using storage::QueuedCompensationOrder;

bool rejected_remainder(const storage::OrderRecord& o) {
    return o.status == core::OrderStatus::Rejected ||
           (o.status == core::OrderStatus::Cancelled && o.reject_category.has_value());
}

std::string rejection_wait_code(core::RejectCategory cat) {
    return cat == core::RejectCategory::OutOfPriceBand ? "band_wait" : "reject_wait";
}

bool retry_owner_active(EngineContext& ctx, const QueuedCompensationOrder& item, bool split) {
    if (item.id.starts_with("comp-pprot-") || ctx.kill().latched() || ctx.kill().is_active()) return false;
    if (item.source == storage::CompSource::Spot) {
        if (item.action == core::Action::Buy) return true;
        const auto mp = ctx.db().get_manual_position(item.symbol);
        return mp && mp->shares.is_positive();
    }
    if (item.source == storage::CompSource::CustomEtf) {
        const auto ce = etf::get_etf(ctx, item.bot_id.value_or(""));
        return ce && etf::find_constituent(*ce, etf::upper_strip(item.symbol)) != nullptr;
    }
    auto bot = ctx.db().get_bot(item.bot_id.value_or(""));
    if (!bot || bot_paused(*bot) || (item.action == core::Action::Buy && bot->buy_paused) ||
        bot->strategy_type == storage::StrategyType::ClassicGrid ||
        (item.cycle_count && *item.cycle_count != bot->cycle_count) || bot->custom_etf_id != item.custom_etf_id) return false;
    if (bot->custom_etf_id) {
        const auto basket = etf::find_basket(*bot, item.leg_type, item.leg_index);
        if (!basket || basket->skipped() || !item.etf_basket_id || basket->basket_id() != item.etf_basket_id) return false;
        for (const auto& leg : basket->legs()) {
            if (leg.symbol == item.symbol)
                return leg.halt_reason.empty() && !etf::leg_held(leg, ctx.session()) && leg.filled_shares < leg.planned_shares;
        }
        return false;
    }
    if (bot->symbol != item.symbol) return false;
    if (item.leg_type == storage::LegType::Tranche) {
        const auto* tr = find_tranche(*bot, item.leg_index);
        return tr && (tr->status == core::TrancheStatus::Waiting || (split && tr->status == core::TrancheStatus::Submitted));
    }
    if (item.leg_type == storage::LegType::TpTier) {
        const auto* tp = find_tier(*bot, item.leg_index);
        return tp && (tp->status == core::TierStatus::Waiting || tp->status == core::TierStatus::Armed ||
                      (split && tp->status == core::TierStatus::Submitted));
    }
    return true;
}

void stop_rejected_basket_leg(EngineContext& ctx, const QueuedCompensationOrder& item) {
    if (!item.custom_etf_id || item.source != storage::CompSource::Bot || !item.etf_basket_id) return;
    auto bot = ctx.db().get_bot(item.bot_id.value_or(""));
    if (!bot || bot->custom_etf_id != item.custom_etf_id) return;
    const auto basket = etf::find_basket(*bot, item.leg_type, item.leg_index);
    if (!basket || basket->basket_id() != item.etf_basket_id) return;
    // V-P1-08: Tier-3 trailing stop protective exits must never receive a non-resumable permanent halt reason.
    const std::string hreason = is_protective_t3(item) ? std::string(etf::kHaltSelling)
        : (item.retry_count >= 3 ? std::string(etf::kHaltRejectCap) : std::string(etf::kHaltRejectPermanent));
    for (auto& leg : basket->legs()) {
        if (leg.symbol == item.symbol) leg.halt_reason = hreason;
    }
    etf::refresh_basket_status(ctx, *bot);
    ctx.db().save_bot(*bot, ctx.now_iso());
}

std::optional<EngineEvent> reconcile_executed_rejection(EngineContext& ctx, const storage::OrderRecord& o) {
    if (!o.comp_id || o.status != core::OrderStatus::Rejected || !o.reject_category || o.filled_quantity.is_positive() ||
        o.user_cancel_requested || o.cancel_attempts || o.manually_filled || o.manual_fill_reversed || outstanding_evidence(ctx, o))
        return std::nullopt;
    auto parent = ctx.db().get_compensation_order(*o.comp_id);
    if (!parent || parent->status != core::CompStatus::Executed || parent->symbol != o.symbol ||
        parent->action != o.action || parent->bot_id != o.bot_id ||
        (parent->cycle_count && o.cycle_count && parent->cycle_count != o.cycle_count) ||
        (o.etf_basket_id && parent->etf_basket_id != o.etf_basket_id) ||
        (parent->source == storage::CompSource::CustomEtf && !etf::confirmed_basket_leg(ctx, o))) return std::nullopt;

    const auto now = ctx.now_iso();
    const auto category = *o.reject_category;
    const auto delay = rejection_retry_delay(*parent, category, is_protective_t3(*parent));
    const auto label = std::string(market::reject_label_zh(category, ctx.market()));
    auto qty = min_shares(o.quantity, parent->quantity);
    const auto linked = orders_for_comp(ctx, parent->id);
    const bool split = linked.size() > 1 || parent->id.ends_with("-rem") || parent->id.ends_with("-retry");
    const bool cancelled = std::any_of(linked.begin(), linked.end(), [](const auto& row) { return row.user_cancel_requested; });
    const auto retired = [&](const storage::QueuedCompensationOrder& p) {
        return storage::comp_lineage_cancelled(ctx.db(), p);
    };
    const bool eligible = delay && !cancelled && !retired(*parent) && retry_owner_active(ctx, *parent, split);
    if (eligible && parent->source == storage::CompSource::Spot && parent->action == core::Action::Sell) {
        const auto pos = ctx.db().get_manual_position(o.symbol);
        qty = min_shares(qty, max_shares((pos ? pos->shares : Shares{}) - reserved_manual_sell_shares(ctx, o.symbol), Shares{}));
    }
    Json event{{"order_id", o.id}, {"symbol", o.symbol}, {"action", "confirmed_rejected"}};
    std::string note = "券商確認委託 " + o.id + " 未成交並拒單（" + label + "）";
    if (eligible && qty.is_positive()) {
        auto child = *parent;
        child.id += "-retry";
        if (const auto first = ctx.db().get_compensation_order(child.id)) {
            // Two previously accepted split legs can be refused in different polls.
            if (std::find(first->rolled_order_ids.begin(), first->rolled_order_ids.end(), o.id) != first->rolled_order_ids.end())
                return std::nullopt;
            child.id = parent->id + "-" + o.id + "-retry";
            if (ctx.db().get_compensation_order(child.id)) return std::nullopt;
        }
        if (child.action == core::Action::Buy && child.budget_cap_usd.is_positive())
            child.budget_cap_usd = remaining_comp_budget(ctx, *parent, ctx.settings());
        child.quantity = qty;
        if (!child.intent_id) child.intent_id = parent->id;
        child.rolled_order_ids.push_back(o.id);
        child.status = core::CompStatus::Queued;
        child.planned_exec_qty.reset();
        child.resolved_at.reset();
        child.created_at = now;
        child.cash_deferred = false;
        if (child.custom_etf_id) child.is_gap_fill = true;
        child.wait_code = rejection_wait_code(category);
        ++child.retry_count;
        child.next_retry_at = core::format_iso_utc(ctx.now_ms() + *delay * core::kMsPerSecond);
        child.resolution_note = note + "，保留原委託限制，稍後重試 " + fmt_qty(qty) + " 股。";
        bool queued = false;
        ctx.db().atomic([&] {
            const auto fresh = ctx.db().get_compensation_order(parent->id);
            if (!fresh || fresh->status != core::CompStatus::Executed || retired(*fresh) ||
                ctx.db().get_compensation_order(child.id)) return;
            ctx.db().save_compensation_order(child, now);
            queued = true;
        });
        if (!queued) return std::nullopt;
        note += "，已排入重試補償單 (" + child.id + ")";
        event["action"] = "requeued_after_reject";
        event["retry_comp_id"] = child.id;
    } else {
        if (!delay) stop_rejected_basket_leg(ctx, *parent);
        note += "，已停止自動重試。";
    }
    parent->resolution_note += "｜" + note;
    ctx.db().save_compensation_order(*parent, now);
    event["item"] = storage::codec::encode_comp(*parent);
    event["reason"] = note;
    return make_event("compensation_reconciled", std::move(event));
}

}  // namespace gt::engine
