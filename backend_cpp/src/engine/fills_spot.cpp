// GridTrader route C - M4-A manual spot fill settlement (strategy_engine.py _apply_spot_fill), see fills.hpp.
#include "engine/owner_replay.hpp"
#include "engine/us_fee_timeline.hpp"
#include "engine/fills.hpp"

namespace gt::engine {

FillResult apply_spot_fill(EngineContext& ctx, storage::OrderRecord& order, const FillDelta& d,
                           const storage::AppSettings& s) {
    require_open_transaction(ctx, "apply_spot_fill");
    const AccountProfile& prof = ctx.profile();
    const Money gross = d.gross ? r2(*d.gross) : notional_2dp(d.price, d.qty);
    Money fee;
    if (d.fee) {
        fee = r2(*d.fee);
    } else {
        fee = next_fill_fee(ctx, order, d.qty, d.price, gross, s);
    }
    const bool buy = order.action == core::Action::Buy;
    const Money net = buy ? r2(gross + fee) : r2(gross - fee);  // V-02: never zero-clamp negative marginal sell proceeds
    storage::AccountPools pools = ctx.pools();
    auto pos = ctx.db().get_manual_position(order.symbol);
    FillResult r;
    const std::string now = ctx.now_iso();
    if (buy) {
        pools.broker_cash_usd = r2(pools.broker_cash_usd - net);  // P1-4: overdrafts are visible, never masked
        if (!d.check_chronology || !replay_spot(ctx, order, d.fill_id)) {
            const Shares prev_shares = pos ? pos->shares : Shares{};
            const Money prev_cost = pos ? pos->total_cost_basis : Money{};
            const Shares new_shares = prev_shares + d.qty;
            storage::ManualPosition np;
            np.symbol = order.symbol;
            np.shares = new_shares;
            np.pure_cost = r2((pos ? held_gross(*pos) : Money{}) + gross);
            np.avg_cost = per_share_2dp(*np.pure_cost,
                                        std::max<std::int64_t>(new_shares.count(), 1));
            np.total_cost_basis = r2(prev_cost + net);
            np.realized_pnl_usd = pos ? pos->realized_pnl_usd : Money{};
            ctx.db().save_manual_position(np, now);
        }
        if (pools.broker_cash_usd.is_negative()) {
            Json a = Json::object();
            a["broker_cash_usd"] = money_json(pools.broker_cash_usd);
            a["order_id"] = order.id;
            a["message"] = "手動買進 " + order.symbol + " " + std::to_string(d.qty.count()) + " 股後" + std::string(prof.pool_zh()) +
                           "帳上現金為負數 (" + std::string(prof.cur()) + fmt2(pools.broker_cash_usd) + ")！已鎖定新買單，" +
                           std::string(prof.overdraft_check_zh());
            r.alerts.push_back(make_event("cash_overdraft_alert", std::move(a)));
        }
    } else {
        pools.broker_cash_usd = r2(pools.broker_cash_usd + net);
        const Shares held = pos ? pos->shares : Shares{};
        const Shares sold = min_shares(d.qty, held);
        const Shares overfill = max_shares(d.qty - sold, Shares{});
        Money pos_gross = gross;
        Money pos_fee = fee;
        if (overfill.is_positive()) {
            // D02-P2-02: mirror fills_sell.cpp proportional split + audit entry + sell_overfill_alert when spot fill exceeds held shares.
            const std::int64_t whole = std::max<std::int64_t>(d.qty.count(), 1);
            const Money of_gross = mul_frac_2dp(gross, overfill.count(), whole);
            const Money of_fee = mul_frac_2dp(fee, overfill.count(), whole);
            const Money of_net = r2(of_gross - of_fee);
            pos_gross = r2(gross - of_gross);
            pos_fee = r2(fee - of_fee);
            storage::CashflowEntry ov;
            ov.id = new_id("cf-", 8);
            ov.bot_id = order.bot_id.value_or(std::string("spot"));
            ov.bot_name = order.bot_name.value_or(std::string("手動現股交易"));
            ov.symbol = order.symbol;
            ov.tier_label = "⚠️ 超額賣出補帳 (" + std::to_string(overfill.count()) + "股)";
            ov.shares_sold = overfill;
            ov.sell_price = d.price;
            ov.gross_proceeds_usd = of_gross;
            ov.fee_usd = of_fee;
            ov.principal_returned_usd = of_net;
            ov.created_at = now;
            ctx.db().save_ledger_entry(ov);
            Json a = Json::object();
            a["order_id"] = order.id;
            a["symbol"] = order.symbol;
            a["overfill_qty"] = overfill.count();
            a["credited_cash_usd"] = money_json(of_net);
            a["message"] = "手動現股 " + order.symbol + " 賣出成交 " + std::to_string(d.qty.count()) + " 股超出帳上手動持股 " +
                           std::to_string(sold.count()) + " 股（超賣 " + std::to_string(overfill.count()) + " 股）；賣出款 " +
                           std::string(prof.cur()) + fmt2(of_net) + " 已入帳" + std::string(prof.pool_zh()) + "，" +
                           (prof.paper ? "請核對本機模擬持股！" : "請立即核對券商庫存！");
            r.alerts.push_back(make_event("sell_overfill_alert", std::move(a)));
        }
        if (pos && sold.is_positive()) {
            const Shares remaining_sh = max_shares(pos->shares - sold, Shares{});
            const Money sold_cost = (pos->total_cost_basis.is_positive() && pos->shares.is_positive())
                                        ? mul_frac_2dp(pos->total_cost_basis, sold.count(), pos->shares.count())
                                        : notional_2dp(pos->avg_cost, sold);
            const Money pos_net = r2(pos_gross - pos_fee);
            const Money realized = r2(pos_net - sold_cost);
            storage::ManualRealizedPnl row;  // P2-19: persisted even when selling down to 0 shares
            row.id = d.fill_id.empty() ? new_id("mpnl-", 8) : "mpnl-" + d.fill_id;
            row.order_id = order.id;
            row.symbol = order.symbol;
            row.shares_sold = sold;
            row.avg_cost = pos->avg_cost;
            row.sell_price = d.price;
            row.gross_proceeds_usd = pos_gross;
            row.fee_usd = pos_fee;
            row.realized_pnl_usd = realized;
            row.created_at = now;
            ctx.db().save_manual_realized_pnl(row);
            order.booked_realized_profit_usd += realized;
            if (!d.fill_id.empty()) ctx.db().save_order(order);
            if (!remaining_sh.is_positive()) {
                ctx.db().delete_manual_position(order.symbol);
            } else {
                pos->pure_cost = gross_after_sale(held_gross(*pos), pos->shares, sold);
                pos->shares = remaining_sh;
                pos->total_cost_basis = r2(max_money(pos->total_cost_basis - sold_cost, Money{}));
                pos->realized_pnl_usd = r2(pos->realized_pnl_usd + realized);
                ctx.db().save_manual_position(*pos, now);
            }
        }
        if (d.check_chronology) (void)replay_spot(ctx, order, d.fill_id);
    }
    pools = ctx.save_pools(pools);
    r.broker_cash = pools.broker_cash_usd;
    Json fees = Json::object();
    fees["gross_order_value_usd"] = money_json(gross);
    fees["total_fees_usd"] = money_json(fee);
    fees["net_settlement_usd"] = money_json(net);
    fees["cash_delta_usd"] = money_json(buy ? -net : net);
    Json sp = Json::object();
    sp["order"] = order_json(order);
    sp["fees"] = std::move(fees);
    r.alerts.push_back(make_event("spot_order_filled", std::move(sp)));
    Json p = Json::object();
    p["order"] = order_json(order);
    p["delta_qty"] = d.qty.count();
    p["broker_cash_usd"] = money_json(pools.broker_cash_usd);
    r.event = make_event(d.is_complete ? "order_filled" : "order_partial_filled", std::move(p));
    return r;
}

}  // namespace gt::engine
