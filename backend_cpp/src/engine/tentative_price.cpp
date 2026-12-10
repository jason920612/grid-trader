// GridTrader route C - M4-A tentative fill price correction (see tentative_price.hpp).
#include "engine/tentative_price.hpp"

#include "engine/etf/fills_etf.hpp"
#include "engine/fills.hpp"

namespace gt::engine {
namespace {

Px corrected_avg(Px avg, Shares shares, Money gross_diff) {
    const Px v = per_share_2dp(core::notional(avg, shares) + gross_diff, shares.count());
    return core::max_of(v, Px::from_raw(100));  // max(..., 0.01)
}

}  // namespace

std::optional<EngineEvent> apply_tentative_price_correction(EngineContext& ctx, storage::OrderRecord& order, Px confirmed,
                                                            const storage::AppSettings* settings_in, bool emit_now,
                                                            std::optional<Money> fee_override, bool keep_tentative) {
    const storage::AppSettings s = settings_in != nullptr ? *settings_in : ctx.settings();
    const AccountProfile& prof = ctx.profile();
    const std::string cur(prof.cur());
    const Px old_p = order.fill_price.value_or(order.limit_price);
    const Money old_notional = order.notional_usd;
    const Money old_fee = order.booked_fee_usd.is_zero() ? order.fee_usd : order.booked_fee_usd;
    const Shares filled = order.filled_quantity;
    FeeArgs fa;
    fa.exclude_order_id = order.id;
    fa.order_type = to_core_order_type(order.order_type, order.tif);
    fa.tif = to_core_tif(order.tif);
    if (prof.tw()) fa.actual_lot = tw_lot_for(order.quantity);
    const FeeQuote nf = ctx.calc_fees(order.action, filled, confirmed, order.symbol, fa, &s);
    const Money eff_fee = fee_override ? r2(*fee_override) : nf.total_fees;
    const bool buy = order.action == core::Action::Buy;
    Money cash_delta;
    if (buy) {
        cash_delta = r2(r2(old_notional + old_fee) - r2(nf.gross + eff_fee));  // positive when cheaper
    } else {
        cash_delta = r2(r2(nf.gross - eff_fee) - r2(old_notional - old_fee));
    }
    const Money fee_diff = r2(eff_fee - old_fee);
    const Money gross_diff = r2(nf.gross - old_notional);
    const std::string now = ctx.now_iso();
    const std::string label = "成交均價明細校正 (" + cur + fmt4(old_p) + "→" + cur + fmt4(confirmed) + ")";
    ctx.db().atomic([&] {
        order.fill_price = confirmed;
        order.cum_filled_value_usd = notional_4dp(confirmed, filled);
        order.notional_usd = nf.gross;
        order.fee_usd = eff_fee;
        order.booked_fee_usd = eff_fee;
        order.tentative_fill_price = keep_tentative;
        order.updated_at = now;
        order.note += " | 明細均價校正(" + cur + fmt4(old_p) + "→" + cur + fmt4(confirmed) + ")";
        ctx.db().save_order(order);
        ctx.db().adjust_order_fills_for_price_correction(order.id, confirmed, nf.gross, eff_fee);
        storage::AccountPools pools = ctx.pools();
        const etf::PriceCorrection pc{cash_delta, gross_diff, fee_diff, old_p, confirmed};
        // M4-Fix-1 P1-12: custom-ETF legs and ETF-bot orders are corrected exactly like Python (never a no-op)
        const bool etf_leg = order.leg_type == storage::LegType::CustomEtf && order.bot_id && !order.bot_id->empty();
        std::optional<storage::BotConfig> bot = (order.bot_id && !etf_leg) ? ctx.db().get_bot(*order.bot_id) : std::nullopt;
        if (etf_leg) {
            etf::apply_custom_etf_price_correction(ctx, order, pools, pc);
        } else if (bot && bot->custom_etf_id) {
            etf::apply_etf_bot_price_correction(ctx, *bot, order, pools, pc,
                                                "成交均價明細校正 " + order.symbol + " (" + cur + fmt4(old_p) + "→" + cur + fmt4(confirmed) + ")");
        } else if (order.bot_id && bot) {
            bot->fees_paid_usd = r2(bot->fees_paid_usd + fee_diff);
            if (buy) {
                pools.broker_cash_usd = r2(pools.broker_cash_usd + cash_delta);
                if (bot->total_shares.is_positive()) {
                    bot->total_cost_basis = r2(max_money(bot->total_cost_basis - cash_delta, Money{}));
                    bot->avg_cost = corrected_avg(bot->avg_cost, bot->total_shares, gross_diff);
                }
                if (bot->strategy_type == storage::StrategyType::ClassicGrid && bot->classic_grid) {
                    auto& cg = *bot->classic_grid;
                    if (order.leg_type == storage::LegType::Tranche && order.leg_index >= 0 &&
                        static_cast<std::size_t>(order.leg_index) < cg.levels.size()) {
                        auto& lv = cg.levels[static_cast<std::size_t>(order.leg_index)];
                        if (lv.holding_shares.is_positive()) {
                            lv.entry_price = corrected_avg(lv.entry_price, lv.holding_shares, gross_diff);
                            lv.entry_fee_usd = r2(max_money(lv.entry_fee_usd + fee_diff, Money{}));
                        }
                    } else if (order.leg_type == storage::LegType::ManualBot && order.leg_index == -1) {
                        std::int64_t held_sum = 0;
                        for (const auto& lv : cg.levels) held_sum += lv.holding_shares.count();
                        if (held_sum > 0) {
                            for (auto& lv : cg.levels) {
                                if (!lv.holding_shares.is_positive()) continue;
                                const Money lv_gross = mul_frac_2dp(gross_diff, lv.holding_shares.count(), held_sum);
                                const Money lv_fee = mul_frac_2dp(fee_diff, lv.holding_shares.count(), held_sum);
                                lv.entry_price = corrected_avg(lv.entry_price, lv.holding_shares, lv_gross);
                                lv.entry_fee_usd = r2(max_money(lv.entry_fee_usd + lv_fee, Money{}));
                            }
                        }
                    }
                }
            } else {
                // P1-15 / P1-6: the order's own realized total decides the skim (never another trade's)
                const Money delta_realized = cash_delta;
                const Money new_total = r2(order.booked_realized_profit_usd + delta_realized);
                const Money target_skim = pct_of_2dp(max_money(new_total, Money{}), bot->skim_ratio_pct);
                const Money desired = r2(target_skim - order.booked_skimmed_profit_usd);
                Money delta_skim = desired;
                if (desired.is_negative()) {
                    const Money clawback = min_money(min_money(bot->skimmed_profit_usd, pools.skimmed_cash_pool_usd),
                                                     max_money(order.booked_skimmed_profit_usd, Money{}));
                    delta_skim = -r2(min_money(abs_money(desired), max_money(clawback, Money{})));
                }
                const Money compounded = r2(delta_realized - delta_skim);
                order.booked_realized_profit_usd = new_total;
                order.booked_skimmed_profit_usd = r2(max_money(order.booked_skimmed_profit_usd + delta_skim, Money{}));
                ctx.db().save_order(order);
                pools.broker_cash_usd = r2(pools.broker_cash_usd + compounded);
                pools.skimmed_cash_pool_usd = r2(max_money(pools.skimmed_cash_pool_usd + delta_skim, Money{}));
                bot->realized_profit_usd = r2(bot->realized_profit_usd + delta_realized);
                bot->skimmed_profit_usd = r2(max_money(bot->skimmed_profit_usd + delta_skim, Money{}));
                if (bot->strategy_type == storage::StrategyType::ClassicGrid && bot->classic_grid &&
                    order.leg_type == storage::LegType::TpTier && order.leg_index >= 0) {
                    bot->classic_grid->realized_grid_profit_usd = r2(bot->classic_grid->realized_grid_profit_usd + delta_realized);
                }
                storage::CashflowEntry e = cashflow_row(ctx, *bot, label);
                if (order.cycle_count) e.cycle_count = *order.cycle_count;
                e.sell_price = confirmed;
                e.gross_proceeds_usd = gross_diff;
                e.fee_usd = fee_diff;
                e.realized_profit_usd = delta_realized;
                e.profit_skimmed_usd = delta_skim;
                e.profit_compounded_usd = compounded;
                ctx.db().save_ledger_entry(e);
            }
            ctx.db().save_bot(*bot, now);
        } else if (order.bot_id) {
            pools.broker_cash_usd = r2(pools.broker_cash_usd + cash_delta);
        } else {
            pools.broker_cash_usd = r2(pools.broker_cash_usd + cash_delta);
            auto pos = ctx.db().get_manual_position(order.symbol);
            if (buy) {
                if (pos && pos->shares.is_positive()) {
                    pos->total_cost_basis = r2(max_money(pos->total_cost_basis - cash_delta, Money{}));
                    pos->avg_cost = corrected_avg(pos->avg_cost, pos->shares, gross_diff);
                    ctx.db().save_manual_position(*pos, now);
                }
            } else {
                if (pos) {
                    pos->realized_pnl_usd = r2(pos->realized_pnl_usd + cash_delta);
                    ctx.db().save_manual_position(*pos, now);
                }
                storage::ManualRealizedPnl row;
                row.id = new_id("mpnl-", 8);
                row.order_id = order.id;
                row.symbol = order.symbol;
                row.sell_price = confirmed;
                row.gross_proceeds_usd = gross_diff;
                row.fee_usd = fee_diff;
                row.realized_pnl_usd = cash_delta;
                row.created_at = now;
                ctx.db().save_manual_realized_pnl(row);
            }
        }
        ctx.save_pools(pools);
    });
    Json p = Json::object();
    p["order"] = order_json(order);
    p["old_price"] = px_json(old_p);
    p["new_price"] = px_json(confirmed);
    p["cash_delta_usd"] = money_json(cash_delta);
    EngineEvent ev = make_event("order_price_corrected", std::move(p));
    if (emit_now) {
        ctx.touch();
        ctx.emit(ev);
    }
    return ev;
}

}  // namespace gt::engine
