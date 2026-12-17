// GridTrader route C - M4-B grid-bot SELL side (see bot_eval_sell.hpp).
#include "engine/bot_eval_sell.hpp"

#include "engine/bot_legs.hpp"
#include "engine/bot_rules.hpp"
#include "engine/disposition.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/reject_backoff.hpp"
#include "engine/reservations.hpp"

namespace gt::engine {
namespace {

struct SellLeg {
    SubmitOutcome out;
    std::string special_event;  // disposition_reserve_failed
};

SellLeg submit_sell_leg(EngineContext& ctx, OrderGateway& gw, storage::BotConfig& bot, const SellExec& args, Shares leg_qty,
                        const std::string& note, const std::string& key) {
    SellLeg r;
    storage::OrderRecord d;
    d.bot_id = bot.id;
    d.bot_name = bot.name;
    d.leg_type = args.tier_index ? storage::LegType::TpTier : storage::LegType::ManualBot;
    d.leg_index = args.tier_index.value_or(0);
    d.cycle_count = bot.cycle_count;
    if (!args.comp_id.empty()) d.comp_id = args.comp_id;
    if (!key.empty()) d.idempotency_key = key;
    d.symbol = bot.symbol;
    d.action = core::Action::Sell;
    d.order_type = storage::OrderKind::Lmt;
    d.tif = default_tif(ctx);
    d.note = note;
    d.reprice_attempts = args.reprice_attempts;
    if (args.reprice_attempts > 0) d.last_reprice_at = ctx.now_iso();
    // P0-5: never more than the FREE shares (reservations, TW same-day lock, broker yd)
    const Shares free = free_bot_sell_shares(ctx, bot, {}, args.comp_id);
    Px limit = round_market_price(ctx, args.limit, bot.symbol, core::Round::Floor, true, core::Action::Sell);
    if (args.price_floor && args.price_floor->is_positive()) limit = core::max_of(limit, *args.price_floor);
    const Shares qty = first_leg_qty(ctx, min_shares(leg_qty, free));
    d.quantity = qty;
    d.limit_price = limit;
    if (!qty.is_positive() || !limit.is_positive()) {
        r.out.kind = SubmitKind::Blocked;
        r.out.order = d;
        r.out.block_code = qty.is_positive() ? BlockCode::InvalidOrder : BlockCode::InsufficientShares;
        r.out.message = !qty.is_positive()
                            ? (ctx.profile().tw() ? "目前無可賣出持倉股數（今日買進股數須次一交易日 08:30 起才可賣出，或已全數在途委託賣出中）"
                                                  : "目前無可賣出持倉股數（或已全數在途委託賣出中）")
                            : "賣出限價必須大於 0";
        return r;
    }
    if (ctx.profile().tw() && qty.count() < Shares::kTwLot && !args.resting) {
        Px ref = args.quote_ref.value_or(Px{});
        if (!ref.is_positive()) {
            if (const auto q = safe_quote(ctx, bot.symbol)) ref = q->price;
        }
        if (ref.is_positive()) {
            limit = tw_odd_lot_adjusted_limit(ctx, core::Action::Sell, qty, bot.symbol, limit, ref);
            if (args.price_floor && args.price_floor->is_positive()) limit = core::max_of(limit, *args.price_floor);
            d.limit_price = limit;
        }
    }
    if (ctx.profile().tw()) {
        // Wave 2 (A4): a disposition stock needing prepayment reserves the stock (圈券) BEFORE the sell order
        const ReserveResult rr = ensure_disposition_sell_reserve(ctx, bot.symbol, qty);
        if (!rr.ok) {
            if (auto ev = record_bot_rejection(bot, "處置股預收券失敗：" + rr.message, core::Action::Sell,
                                               core::RejectCategory::DispositionPrepayRequired, ctx.now_ms(), ctx.profile())) {
                ctx.emit_and_notify(*ev);
            }
            ctx.db().save_bot(bot, ctx.now_iso());
            Json p = Json::object();
            p["bot_id"] = bot.id;
            p["symbol"] = bot.symbol;
            p["quantity"] = qty.count();
            p["reason"] = bot.symbol + " 處置股賣出前預收券失敗，未送出賣單，稍後自動重試：" + rr.message;
            EngineEvent ev = make_event("disposition_reserve_failed", std::move(p));
            emit_throttled(ctx, "reserve:" + bot.id, ev);
            r.out.kind = SubmitKind::Blocked;
            r.out.order = d;
            r.out.block_code = BlockCode::InsufficientShares;
            r.out.message = ev.payload["reason"].get<std::string>();
            r.out.events.push_back(std::move(ev));
            r.special_event = "disposition_reserve_failed";
            return r;
        }
    }
    SubmitIntent in;
    in.draft = std::move(d);
    in.origin = !args.comp_id.empty() ? OrderOrigin::Compensation : (args.tier_index ? OrderOrigin::BotTier : OrderOrigin::ManualBot);
    in.exclude_comp_id = args.comp_id;
    if (!args.comp_id.empty()) in.ex.comp_ids.insert(args.comp_id);
    in.lock_leg = args.tier_index.has_value();
    in.persist_pending = args.persist_pending;
    r.out = gw.submit(std::move(in));
    return r;
}

}  // namespace

bool profit_reached(Px price, Px avg_cost, Ratio pct) {
    if (!avg_cost.is_positive()) return false;
    return price >= scale_pct(avg_cost, pct, true, core::Round::Ceil);
}

LegRun execute_sell_all_legs(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, const SellExec& args) {
    LegRun run;
    run.requested = args.quantity;
    if (const auto bot0 = ctx.db().get_bot(bot_id); bot0 && bot0->custom_etf_id) {
        run.event = "order_blocked";
        run.block_code = BlockCode::InvalidOrder;
        run.message = "自組 ETF 機器人禁止進入單股賣出執行路徑";
        return run;
    }
    const auto legs = tw_legs(ctx, args.quantity, args.allow_odd);
    for (std::size_t i = 0; i < legs.size(); ++i) {
        auto bot = ctx.db().get_bot(bot_id);
        if (!bot || (i > 0 && !bot->total_shares.is_positive())) break;
        if (args.tier_index && find_tier(*bot, *args.tier_index) == nullptr) break;
        const std::int64_t cycle_before = bot->cycle_count;
        const std::string note = i == 0 ? args.note
                                        : args.note + "（整股＋零股一次送齊 " + std::to_string(i + 1) + "/" + std::to_string(legs.size()) + "）";
        const std::string key = args.idempotency_key.empty() ? std::string()
                                : (i == 0 ? args.idempotency_key : args.idempotency_key + "|twleg|" + std::to_string(i));
        SellLeg leg = submit_sell_leg(ctx, gw, *bot, args, legs[i], note, key);
        const SubmitKind kind = leg.out.kind;
        const bool ok = kind == SubmitKind::Submitted || kind == SubmitKind::Filled;
        absorb_leg(run, std::move(leg.out), i == 0);
        if (!leg.special_event.empty() && i == 0) run.event = leg.special_event;
        if (kind == SubmitKind::Filled) {
            // P1-12: a synchronous fill that emptied the position rolled the cycle -> cancel the old cycle's leftovers
            const auto after = ctx.db().get_bot(bot_id);
            if (after && after->cycle_count > cycle_before) {
                auto evs = cancel_old_cycle_open_orders(ctx, bot_id, cycle_before);
                run.events.insert(run.events.end(), evs.begin(), evs.end());
                break;
            }
        }
        if (!ok) break;
    }
    return run;
}

LegRun handle_sell_trigger(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, std::int64_t tier_index,
                           const feeds::Quote& quote, const std::string& reason) {
    LegRun run;
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) return run;
    const storage::AppSettings s = ctx.settings();
    if (ctx.kill().latched() || ctx.kill().is_active(s.kill_switch)) return run;
    // Wave 1 (4): protective exits are NEVER blocked by BUY-side rejections / the BUY cooldown
    if (bot_paused(*bot) && !is_exit_only_cooldown(*bot)) return run;
    if (in_sell_backoff(ctx, *bot)) return run;
    storage::TakeProfitTierState* tier = find_tier(*bot, tier_index);
    if (tier == nullptr) return run;
    const market::MarketSessionInfo session = ctx.session(&s);
    if (!quote_exit_tradable(ctx, quote, session)) return run;
    if (has_queued_comp_for_leg(ctx, bot->id, core::Action::Sell, storage::LegType::TpTier, tier_index)) return run;
    if (ctx.must_queue_for_rth(session, s)) return run;  // TW take-profits rest from 08:30; US waits for a regular print
    const Shares qty = min_shares(remaining_tier_shares(ctx, *bot, *tier), free_bot_sell_shares(ctx, *bot));
    if (!qty.is_positive()) return run;
    const Ratio eff_slip = tier_index == 3 ? core::max_of(bot->slippage_limit_pct, kExitSlipPct) : bot->slippage_limit_pct;
    const Px limit = round_market_price(ctx, scale_pct(quote.price, eff_slip, false, core::Round::Floor), bot->symbol, core::Round::Floor,
                                        true, core::Action::Sell);
    SellExec args;
    args.tier_index = tier_index;
    args.quantity = qty;
    args.limit = limit;
    args.note = reason;
    args.quote_ref = quote.price;
    return execute_sell_all_legs(ctx, gw, bot_id, args);
}

bool arm_trailing_if_ready(EngineContext& ctx, storage::BotConfig& bot, Px eval_price) {
    if (bot.strategy_type != storage::StrategyType::WideGrid || bot.tp_tiers.size() < 3 || bot.trailing_armed) return false;
    if (!bot.total_shares.is_positive() || !bot.avg_cost.is_positive()) return false;
    auto& t1 = bot.tp_tiers[0];
    auto& t2 = bot.tp_tiers[1];
    auto& t3 = bot.tp_tiers[2];
    const bool t1_filled = t1.status == core::TierStatus::Filled;
    const bool t2_filled = t2.status == core::TierStatus::Filled;
    const bool t1_none = !t1.planned_shares.is_positive();
    const bool t2_none = !t2.planned_shares.is_positive();
    const bool t1_done = t1_filled || t1_none;
    const bool t2_done = t2_filled || t2_none;
    const bool should_arm = (t1_filled && t2_filled) || (t1_none && t2_none && profit_reached(eval_price, bot.avg_cost, bot.tp1_pct)) ||
                            (t1_filled && t2_none && profit_reached(eval_price, bot.avg_cost, bot.tp2_pct));
    if (!(t1_done && t2_done && should_arm) || !t3.planned_shares.is_positive()) return false;
    if (!set_tier_status(t3, core::TierStatus::Armed)) return false;
    bot.trailing_armed = true;
    bot.trailing_high_price = core::max_of(bot.trailing_high_price, eval_price);
    if (!bot.is_paused) bot_transition(bot, core::BotStatus::Trailing);
    t3.target_price = stop_line(bot);
    ctx.db().save_bot(bot, ctx.now_iso());
    ctx.touch();
    return true;
}

}  // namespace gt::engine
