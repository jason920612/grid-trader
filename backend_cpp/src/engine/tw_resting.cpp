// GridTrader route C - M4-B Taiwan resting ROD orders (see tw_resting.hpp).
#include "engine/tw_resting.hpp"

#include "engine/bot_eval_sell.hpp"
#include "engine/bot_legs.hpp"
#include "engine/bot_rules.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/disposition.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/reservations.hpp"
#include "engine/trailing_exit.hpp"
#include "market/tick_size.hpp"

namespace gt::engine {
namespace {

void append(std::vector<EngineEvent>& to, const std::vector<EngineEvent>& from) { to.insert(to.end(), from.begin(), from.end()); }

// True when any working order of the leg sits >= half a tick away from the (new) target.
bool drifted(const std::vector<storage::OrderRecord>& working, Px target, const std::string& symbol) {
    const Px tick = market::tw_tick_size(target, market::is_tw_etf(symbol));
    for (const auto& o : working) {
        const Px diff = o.limit_price > target ? o.limit_price - target : target - o.limit_price;
        if (diff.times(2) >= tick) return true;
    }
    return false;
}

Shares next_buy_need(const storage::BotConfig& bot) {
    Shares need;
    for (const auto& tr : bot.tranches) {
        if (tr.status == core::TrancheStatus::Waiting || tr.status == core::TrancheStatus::Submitted) need = max_shares(need, tr.planned_shares);
    }
    return need;
}

}  // namespace

std::optional<Px> tw_resting_price(EngineContext& ctx, const std::string& symbol, Px price, core::Action action) {
    const bool buy = action == core::Action::Buy;
    const Px px = market::round_tw_price(price, symbol, buy ? core::Round::Floor : core::Round::Ceil);
    const TwPriceLimitsResult lim = query_tw_price_limits(ctx, symbol);
    if (!lim.contract_ready) return std::nullopt;  // fail closed when today's contract is not ready / errored
    if (!lim.has_band()) return px;                // AUD-P1-04: paper OR verified no-price-band TW ETF (00646/00679B)
    if (buy) {
        if (px < *lim.limit_down) return std::nullopt;  // below limit-down: cannot fill today
        return market::round_tw_price(core::min_of(px, *lim.limit_up), symbol, core::Round::Floor);
    }
    if (px > *lim.limit_up) return std::nullopt;  // above limit-up: cannot fill today
    // P1-1: never blindly clamp a below-limit-down TP target up to today's limit-down (e.g. unscaled capital reduction)
    if (px < *lim.limit_down) return std::nullopt;
    return market::round_tw_price(px, symbol, core::Round::Ceil);
}

std::vector<EngineEvent> place_tw_resting_orders(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id,
                                                 const market::MarketSessionInfo& session, bool exit_only) {
    std::vector<EngineEvent> events;
    if (ctx.market() != core::Market::TW) return events;
    const auto bot = ctx.db().get_bot(bot_id);
    if (!bot || bot->custom_etf_id) return events;
    const storage::AppSettings s = ctx.settings();
    if (ctx.must_queue_for_rth(session, s)) return events;
    if (ctx.kill().latched() || ctx.kill().is_active(s.kill_switch)) return events;
    if (!exit_only) append(events, place_tw_resting_buys(ctx, gw, bot_id, session));
    append(events, place_tw_resting_tps(ctx, gw, bot_id, session));
    if (session.is_preopen_auction) append(events, tw_preopen_exit_carryover(ctx, gw, bot_id, session));
    return events;
}

std::vector<EngineEvent> place_tw_resting_buys(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id,
                                               const market::MarketSessionInfo& session) {
    std::vector<EngineEvent> events;
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot || bot_paused(*bot) || bot->buy_paused || bot->tranches.empty()) return events;
    if (bot_exit_active(*bot)) return events;  // red-team P1-1: never rest new buys while the protective exit liquidates
    if (corp_action_unverified_today(ctx, bot->symbol)) return events;  // P1-2: hold resting buys until ex-div verified
    if (in_buy_backoff(ctx, *bot)) return events;
    const Shares need = next_buy_need(*bot);
    const bool blocked = need.is_positive() && disposition_blocks_buy(ctx, bot->symbol, need);
    if (auto ev = sync_bot_disposition_hold(ctx, *bot, blocked)) events.push_back(*ev);
    if (blocked) return events;
    const auto& t1 = bot->tranches.front();
    const bool t1_locked = t1.status == core::TrancheStatus::Filled || (t1.filled_shares.is_positive() && bot->t1_anchor_price);
    const std::string cur(ctx.profile().cur());
    std::optional<feeds::Quote> quote;
    bool quote_fetched = false;
    const std::size_t n = bot->tranches.size();
    for (std::size_t idx = 0; idx < n; ++idx) {
        bot = ctx.db().get_bot(bot_id);
        if (!bot || idx >= bot->tranches.size()) break;
        const storage::TrancheState tr = bot->tranches[idx];
        if (bot->anchor_mode == storage::AnchorMode::DeepDip && idx > 0 && !t1_locked) break;
        if ((tr.status != core::TrancheStatus::Waiting && tr.status != core::TrancheStatus::Submitted) || !tr.planned_shares.is_positive()) continue;
        if (on_user_hold(tr.user_hold_date, session)) continue;
        if (has_queued_comp_for_leg(ctx, bot->id, core::Action::Buy, storage::LegType::Tranche, tr.index)) continue;
        const auto sibs = open_buy_orders_for_tranche(ctx, bot->id, tr.index, bot->cycle_count);
        if (any_unclear(sibs)) continue;
        Px target;
        std::string lbl;
        if (tr.immediate_cap_pct && tr.immediate_cap_pct->is_positive()) {
            if (!quote_fetched) {
                quote = safe_quote(ctx, bot->symbol);
                quote_fetched = true;
            }
            target = immediate_cap(ctx, *bot, tr, quote, session);
            lbl = "立即進場第 " + std::to_string(tr.index) + " 批（當日上限 " + cur + fmt2(target) + "）";
        } else {
            target = tr.trigger_price;
            lbl = "第 " + std::to_string(tr.index) + " 批買點 " + cur + fmt2(target);
        }
        if (!target.is_positive()) continue;
        const auto px = tw_resting_price(ctx, bot->symbol, target, core::Action::Buy);
        if (!px) continue;  // below today's limit-down (unreachable) or no verified band: wait for a later day
        if (!sibs.empty() && !session.is_closing_auction && drifted(sibs, *px, bot->symbol)) {
            for (const auto& o : sibs) {
                append(events, request_cancel_order(ctx, o.id, "買點更新為 " + cur + fmt2(*px) + "，撤舊單重掛").events);
            }
            continue;  // re-placed at the new target on the next pass once the cancel is confirmed
        }
        const Shares unplaced = remaining_tranche_shares(ctx, *bot, tr);
        if (!unplaced.is_positive()) continue;
        // M5-Fix P1-A: the cash gate refused this leg < 10 s ago: stop exactly where that block stopped the pass, silently
        // (no gateway call, no order_blocked event, no broker balance call - event mode evaluates every tick of the symbol)
        if (cash_block_backoff_active(ctx, bot->id, tr.index)) break;
        BuyExec args;
        args.tranche_index = tr.index;
        args.quantity = unplaced;
        args.limit = *px;
        args.note = "台股 ROD 掛單：" + lbl + "（08:30 起直接掛出，未成交每日續掛）";
        args.resting = true;
        args.allow_odd = true;  // 2026/12/07 起零股與整股同為 08:30 起可委託：一次送齊
        args.cash_backoff = true;  // M5-Fix P1-A: a cash block backs this leg off for 10 s
        LegRun res = execute_buy_all_legs(ctx, gw, bot_id, args);
        append(events, res.events);
        if (res.event == "order_unknown" || res.event == "buy_blocked_insufficient_cash" || res.event == "blocked_kill_switch" ||
            res.event == "buy_held_disposition") {
            break;
        }
    }
    return events;
}

std::vector<EngineEvent> place_tw_resting_tps(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id,
                                              const market::MarketSessionInfo& session) {
    std::vector<EngineEvent> events;
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot || bot->strategy_type != storage::StrategyType::WideGrid || !bot->total_shares.is_positive() || !bot->avg_cost.is_positive() ||
        bot->tp_tiers.size() < 3) {
        return events;
    }
    if (bot_paused(*bot) && !is_exit_only_cooldown(*bot)) return events;
    // P1-1: fail closed at 08:30 until today's ex-div / capital-reduction check is verified and unfrozen.
    if (corp_action_unverified_today(ctx, bot->symbol) || is_bot_corp_action_exit_frozen(ctx, *bot)) return events;
    if (in_sell_backoff(ctx, *bot)) return events;
    const std::string cur(ctx.profile().cur());
    for (const std::int64_t tier_idx : {std::int64_t{1}, std::int64_t{2}}) {
        bot = ctx.db().get_bot(bot_id);
        if (!bot || bot->tp_tiers.size() < 3) break;
        const storage::TakeProfitTierState tier = bot->tp_tiers[static_cast<std::size_t>(tier_idx - 1)];
        if ((tier.status != core::TierStatus::Waiting && tier.status != core::TierStatus::Submitted) || !tier.planned_shares.is_positive() ||
            !tier.target_price || !tier.target_price->is_positive()) {
            continue;
        }
        if (on_user_hold(tier.user_hold_date, session)) continue;
        if (has_queued_comp_for_leg(ctx, bot->id, core::Action::Sell, storage::LegType::TpTier, tier.tier)) continue;
        const auto working = open_tier_sell_orders(ctx, *bot, tier.tier);
        if (any_unclear(working)) continue;
        const auto px = tw_resting_price(ctx, bot->symbol, *tier.target_price, core::Action::Sell);
        if (!px) continue;  // above today's limit-up: cannot fill today, wait
        if (!working.empty() && !session.is_closing_auction && drifted(working, *px, bot->symbol)) {
            // average cost moved (another tranche filled): re-sync the resting TP to the new target
            for (const auto& o : working) {
                append(events, request_cancel_order(ctx, o.id, "停利目標更新為 " + cur + fmt2(*px) + "，撤舊單重掛").events);
            }
            continue;
        }
        const Shares qty = min_shares(remaining_tier_shares(ctx, *bot, tier), free_bot_sell_shares(ctx, *bot));
        if (!qty.is_positive()) continue;  // nothing sellable now (same-day lock / all working): the rest waits for 08:30
        SellExec args;
        args.tier_index = tier.tier;
        args.quantity = qty;
        args.limit = *px;
        args.note = "台股 ROD 停利掛單：第 " + std::to_string(tier.tier) + " 階目標 " + cur + fmt2(*px) + "（未成交每日續掛，不低於目標價）";
        args.resting = true;
        args.allow_odd = true;  // 2026/12/07 起零股 08:30 即可委託，整零一次送齊
        LegRun res = execute_sell_all_legs(ctx, gw, bot_id, args);
        append(events, res.events);
    }
    return events;
}

}  // namespace gt::engine
