// GridTrader route C - M4-A manual spot fill settlement (strategy_engine.py _apply_spot_fill), see fills.hpp.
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
        FeeArgs a;
        a.exclude_order_id = order.id;
        a.order_type = to_core_order_type(order.order_type, order.tif);
        a.tif = to_core_tif(order.tif);
        if (prof.tw()) a.actual_lot = tw_lot_for(order.quantity);
        fee = ctx.calc_fees(order.action, d.qty, d.price, order.symbol, a, &s).total_fees;
    }
    const bool buy = order.action == core::Action::Buy;
    const Money net = buy ? r2(gross + fee) : r2(gross - fee);  // V-02: never zero-clamp negative marginal sell proceeds
    storage::AccountPools pools = ctx.pools();
    auto pos = ctx.db().get_manual_position(order.symbol);
    FillResult r;
    const std::string now = ctx.now_iso();
    if (buy) {
        pools.broker_cash_usd = r2(pools.broker_cash_usd - net);  // P1-4: overdrafts are visible, never masked
        const Shares prev_shares = pos ? pos->shares : Shares{};
        const Money prev_cost = pos ? pos->total_cost_basis : Money{};
        const Shares new_shares = prev_shares + d.qty;
        storage::ManualPosition np;
        np.symbol = order.symbol;
        np.shares = new_shares;
        np.avg_cost = per_share_2dp(core::notional(pos ? pos->avg_cost : Px{}, prev_shares) + gross,
                                    std::max<std::int64_t>(new_shares.count(), 1));
        np.total_cost_basis = r2(prev_cost + net);
        np.realized_pnl_usd = pos ? pos->realized_pnl_usd : Money{};
        ctx.db().save_manual_position(np, now);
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
        if (pos) {
            const Shares sold = min_shares(d.qty, pos->shares);
            const Shares remaining_sh = max_shares(pos->shares - d.qty, Shares{});
            const Money sold_cost = (pos->total_cost_basis.is_positive() && pos->shares.is_positive())
                                        ? mul_frac_2dp(pos->total_cost_basis, sold.count(), pos->shares.count())
                                        : notional_2dp(pos->avg_cost, sold);
            const Money realized = r2(net - sold_cost);
            storage::ManualRealizedPnl row;  // P2-19: persisted even when selling down to 0 shares
            row.id = new_id("mpnl-", 8);
            row.order_id = order.id;
            row.symbol = order.symbol;
            row.shares_sold = d.qty;
            row.avg_cost = pos->avg_cost;
            row.sell_price = d.price;
            row.gross_proceeds_usd = gross;
            row.fee_usd = fee;
            row.realized_pnl_usd = realized;
            row.created_at = now;
            ctx.db().save_manual_realized_pnl(row);
            if (!remaining_sh.is_positive()) {
                ctx.db().delete_manual_position(order.symbol);
            } else {
                pos->shares = remaining_sh;
                pos->total_cost_basis = r2(max_money(pos->total_cost_basis - sold_cost, Money{}));
                pos->realized_pnl_usd = r2(pos->realized_pnl_usd + realized);
                ctx.db().save_manual_position(*pos, now);
            }
        }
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
