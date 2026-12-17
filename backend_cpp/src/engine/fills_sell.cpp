// GridTrader route C - M4-A SELL fill settlement (strategy_engine.py _apply_sell_fill), see fills.hpp.
#include "engine/us_fee_timeline.hpp"
#include "engine/owner_replay.hpp"
#include "engine/bot_legs.hpp"
#include "engine/calculator.hpp"
#include "engine/classic_grid_exec.hpp"
#include "engine/etf/fills_etf.hpp"
#include "engine/fills.hpp"
#include "storage/codec_order.hpp"

#include <algorithm>

namespace gt::engine {
namespace {

using TiS = core::TierStatus;

void set_bot_status(storage::BotConfig& bot, core::BotStatus to) {
    if (core::can_transition(bot.status, to)) bot.status = to;
}

void clear_tier3_exit(storage::TakeProfitTierState& t) {
    set_tier_status(t, TiS::Filled);
    t.exit_active = false;
    t.staged_order_id.reset();
    t.staged_at.reset();
    t.reprice_attempts = 0;
    t.reprice_anchor_price.reset();
    t.pending_reprice = false;
    t.reprice_et_date.reset();
    t.reprice_cooldown_until.reset();
}

std::string ref_of(const storage::OrderRecord& o) { return o.broker_order_id.empty() ? o.id : o.broker_order_id; }

}  // namespace

FillResult apply_sell_fill(EngineContext& ctx, storage::BotConfig& bot, std::optional<std::int64_t> tier_index,
                           const FillDelta& d, storage::OrderRecord& order, Px quote_price, const storage::AppSettings& s) {
    require_open_transaction(ctx, "apply_sell_fill");
    if (bot.custom_etf_id) return etf::apply_etf_bot_sell_fill(ctx, bot, tier_index, d, order, s);  // M4-C1 basket bot
    if (bot.strategy_type == storage::StrategyType::ClassicGrid) {
        return apply_classic_grid_sell_fill(ctx, bot, tier_index, d, order, s);
    }
    const AccountProfile& prof = ctx.profile();
    const std::string cur(prof.cur());
    const Ratio fee_rate = calc::effective_buy_fee_rate(ctx.market(), s);
    const Money total_gross = d.gross ? r2(*d.gross) : notional_2dp(d.price, d.qty);
    Money total_fee;
    if (d.fee) {
        total_fee = r2(*d.fee);
    } else {
        total_fee = next_fill_fee(ctx, order, d.qty, d.price, total_gross, s);
    }
    FillResult r;
    const Shares overfill = max_shares(d.qty - bot.total_shares, Shares{});
    const Shares qty = min_shares(d.qty, bot.total_shares);
    Money bot_gross = total_gross;
    Money bot_fee = total_fee;
    if (overfill.is_positive()) {
        // P0-5: the broker sold MORE than the bot holds: credit the cash, never drop it silently
        const std::int64_t whole = std::max<std::int64_t>(d.qty.count(), 1);
        const Money of_gross = mul_frac_2dp(total_gross, overfill.count(), whole);
        const Money of_fee = mul_frac_2dp(total_fee, overfill.count(), whole);
        const Money of_net = r2(of_gross - of_fee);  // V-02: exact signed proceeds (no zero-clamp on downward revision)
        storage::AccountPools pools_ov = ctx.pools();
        pools_ov.broker_cash_usd = r2(pools_ov.broker_cash_usd + of_net);
        pools_ov = ctx.save_pools(pools_ov);
        storage::CashflowEntry ov = cashflow_row(ctx, bot, "⚠️ 超額賣出補帳 (" + std::to_string(overfill.count()) + "股)");
        ov.shares_sold = overfill;
        ov.sell_price = d.price;
        ov.gross_proceeds_usd = of_gross;
        ov.fee_usd = of_fee;
        ov.principal_returned_usd = of_net;
        ctx.db().save_ledger_entry(ov);
        Json a = Json::object();
        a["bot_id"] = bot.id;
        a["symbol"] = bot.symbol;
        a["overfill_qty"] = overfill.count();
        a["credited_cash_usd"] = money_json(of_net);
        a["message"] = bot.name + " 賣出成交 " + std::to_string(d.qty.count()) + " 股超出帳上持股 " + std::to_string(qty.count()) +
                       " 股（超賣 " + std::to_string(overfill.count()) + " 股）；賣出款 " + cur + fmt2(of_net) + " 已入帳" +
                       std::string(prof.pool_zh()) + "，" +
                       (prof.paper ? "請核對本機模擬持股與手動現股！" : "請立即核對券商庫存與手動現股！");
        r.alerts.push_back(make_event("sell_overfill_alert", std::move(a)));
        r.broker_cash = pools_ov.broker_cash_usd;
        if (!qty.is_positive()) {
            Json p = Json::object();
            p["order"] = order_json(order);
            p["bot"] = bot_json(bot);
            p["delta_qty"] = d.qty.count();
            p["overfill_qty"] = overfill.count();
            r.event = make_event(d.is_complete ? "order_filled" : "order_partial_filled", std::move(p));
            return r;
        }
        bot_fee = r2(total_fee - of_fee);
        bot_gross = r2(total_gross - of_gross);
    }
    const Shares prev_shares = bot.total_shares;
    const Money sold_basis = (bot.total_cost_basis.is_positive() && prev_shares.is_positive())
                                 ? mul_frac_2dp(bot.total_cost_basis, qty.count(), prev_shares.count())
                                 : notional_2dp(bot.avg_cost, qty);
    // M14: use exact sold_basis directly (never round-trip through 4dp per_share_4dp -> notional_2dp!)
    const Money cost_basis = sold_basis;
    // P1-15 + V-02: exact signed marginal proceeds + cumulative per-order skim (supports negative clawback on tentative revision)
    const Money net_proceeds = r2(bot_gross - bot_fee);
    const Money realized = r2(net_proceeds - cost_basis);
    storage::AccountPools pools = ctx.pools();
    const Money new_cum_realized = r2(order.booked_realized_profit_usd + realized);
    const Money target_skim = pct_of_2dp(max_money(new_cum_realized, Money{}), bot.skim_ratio_pct);
    const Money desired_skim = r2(target_skim - order.booked_skimmed_profit_usd);
    Money profit_skimmed = desired_skim;
    if (desired_skim.is_negative()) {
        const Money max_claw = min_money(min_money(bot.skimmed_profit_usd, pools.skimmed_cash_pool_usd),
                                         max_money(order.booked_skimmed_profit_usd, Money{}));
        profit_skimmed = -r2(min_money(abs_money(desired_skim), max_money(max_claw, Money{})));
    }
    const Money principal_returned = realized.is_positive() ? cost_basis : net_proceeds;
    const Money profit_compounded = r2(net_proceeds - principal_returned - profit_skimmed);

    storage::TakeProfitTierState* tier = tier_index ? find_tier(bot, *tier_index) : nullptr;
    const std::string label = tier != nullptr ? (d.is_complete ? tier->label : tier->label + "（部分成交）") : "手動停利賣出";
    storage::CashflowEntry entry = cashflow_row(ctx, bot, label);
    entry.shares_sold = qty;
    entry.avg_cost = bot.avg_cost;
    entry.sell_price = d.price;
    entry.gross_proceeds_usd = bot_gross;
    entry.fee_usd = bot_fee;
    entry.realized_profit_usd = realized;
    entry.principal_returned_usd = principal_returned;
    entry.profit_skimmed_usd = profit_skimmed;
    entry.profit_compounded_usd = profit_compounded;
    ctx.db().save_ledger_entry(entry);

    pools.broker_cash_usd = r2(pools.broker_cash_usd + principal_returned + profit_compounded);
    pools.skimmed_cash_pool_usd = r2(max_money(pools.skimmed_cash_pool_usd + profit_skimmed, Money{}));
    pools = ctx.save_pools(pools);
    r.broker_cash = pools.broker_cash_usd;

    bot.pure_cost = gross_after_sale(held_gross(bot), prev_shares, qty);
    bot.total_shares = max_shares(bot.total_shares - qty, Shares{});
    bot.total_cost_basis = bot.total_shares.is_positive() ? r2(max_money(bot.total_cost_basis - sold_basis, Money{})) : Money{};
    bot.realized_profit_usd = r2(bot.realized_profit_usd + realized);
    bot.skimmed_profit_usd = r2(max_money(bot.skimmed_profit_usd + profit_skimmed, Money{}));
    bot.fees_paid_usd = r2(bot.fees_paid_usd + bot_fee);
    // P1-6: per-order cumulative booked realized / skimmed profit (exact tentative-price corrections later)
    order.booked_realized_profit_usd = new_cum_realized;
    order.booked_skimmed_profit_usd = r2(max_money(order.booked_skimmed_profit_usd + profit_skimmed, Money{}));
    ctx.db().save_order(order);
    reset_bot_rejects(bot);

    const bool same_cycle = !order.cycle_count || *order.cycle_count == bot.cycle_count;
    if (tier != nullptr && same_cycle) {
        tier->filled_shares = tier->filled_shares + qty;
        tier->fill_price = d.price;
        tier->filled_at = ctx.now_iso();
        auto sibs = open_tier_sell_orders(ctx, bot, tier->tier);
        sibs.erase(std::remove_if(sibs.begin(), sibs.end(), [&](const auto& o) { return o.id == order.id; }), sibs.end());
        if (tier->tier == 3) {
            if (!bot.total_shares.is_positive()) {
                clear_tier3_exit(*tier);
            } else if (d.is_complete) {
                set_tier_status(*tier, idle_tier_status(ctx, bot, *tier, order.id));
                if (sibs.empty()) {
                    tier->staged_order_id.reset();
                    tier->staged_at.reset();
                }
                tier->pending_reprice = false;
            }
        } else if (tier->filled_shares >= tier->planned_shares ||
                   (d.is_complete && ctx.market() != core::Market::TW && sibs.empty())) {
            set_tier_status(*tier, TiS::Filled);
            tier->staged_order_id.reset();
            tier->staged_at.reset();
        } else if (d.is_complete) {
            set_tier_status(*tier, idle_tier_status(ctx, bot, *tier, order.id));  // A10: sibling leg may still work
            if (sibs.empty()) {
                tier->staged_order_id.reset();
                tier->staged_at.reset();
            }
        }
        if (!sibs.empty() && d.is_complete && tier->staged_order_id &&
            (*tier->staged_order_id == order.id || *tier->staged_order_id == order.broker_order_id)) {
            tier->staged_order_id = ref_of(sibs.front());  // red-team P2-5: point at the live sibling
        }
    }

    const std::int64_t prev_cycle = bot.cycle_count;
    const Px safe_qpx = quote_price.is_positive() ? quote_price : d.price;  // V-P1-06: never allow zero/negative quote_price
    if (!bot.total_shares.is_positive() && bot.auto_reset_cycle && bot.strategy_type == storage::StrategyType::WideGrid) {
        // P1-13: a trailing-stop exit anchors the next cycle at the exit price
        const bool trailing_exit = (tier != nullptr && tier->tier == 3) || bot.trailing_armed;
        const Px new_high = trailing_exit ? r2(d.price) : r2(core::max_of(safe_qpx, d.price));
        remember_cycle_close(ctx, bot, d.fill_id);
        bot.cycle_count += 1;
        bot.avg_cost = Px{};
        bot.total_cost_basis = Money{};
        bot.t1_anchor_price.reset();
        bot.trailing_high_price = Px{};
        bot.trailing_armed = false;
        bot.reference_high = new_high;
        calc::TranchePlanInput in{bot.budget_usd, bot.tranche_weights, bot.buy_drops_pct, bot.anchor_mode, new_high, safe_qpx,
                                  std::nullopt, fee_rate, ctx.market(), bot.symbol};
        bot.tranches = calc::compute_tranche_plan(in);
        calc::TpTierInput tp{Shares{}, Px{}, bot.tp1_pct, bot.tp2_pct, bot.trailing_stop_pct, Px{}, false, nullptr, ctx.market(),
                             bot.symbol};
        bot.tp_tiers = calc::compute_tp_tiers(tp);
        set_bot_status(bot, bot.is_paused ? core::BotStatus::Paused : core::BotStatus::Monitoring);
        ctx.db().cancel_compensation_orders_for_bot(bot.id, "第 " + std::to_string(prev_cycle) + " 輪已清倉換輪，自動取消舊輪排隊補償單",
                                                    ctx.now_iso());
        r.cycle_reset_prev = prev_cycle;
    } else if (bot.strategy_type == storage::StrategyType::WideGrid && bot.total_shares.is_positive()) {
        const auto& tt = bot.tp_tiers;
        const bool t1_done = tt.empty() || tt[0].status == TiS::Filled || !tt[0].planned_shares.is_positive();
        const bool t2_done = tt.size() < 2 || tt[1].status == TiS::Filled || !tt[1].planned_shares.is_positive();
        if (t1_done && t2_done) {
            bot.trailing_armed = true;
            bot.trailing_high_price = core::max_of(bot.trailing_high_price, core::max_of(safe_qpx, d.price));
            if (!bot.is_paused) set_bot_status(bot, core::BotStatus::Trailing);
        }
        refresh_tp_tiers(ctx, bot);
    } else if (bot.is_paused) {
        set_bot_status(bot, core::BotStatus::Paused);
    }
    bot = ctx.db().save_bot(bot, ctx.now_iso());
    Json p = Json::object();
    p["order"] = order_json(order);
    p["bot"] = bot_json(bot);
    p["ledger"] = storage::codec::encode_cashflow(entry);
    p["delta_qty"] = d.qty.count();
    r.event = make_event(d.is_complete ? "order_filled" : "order_partial_filled", std::move(p));
    return r;
}

}  // namespace gt::engine
