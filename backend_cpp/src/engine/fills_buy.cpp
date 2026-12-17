// GridTrader route C - M4-A BUY fill settlement (strategy_engine.py _apply_buy_fill), see fills.hpp.
#include "engine/us_fee_timeline.hpp"
#include "engine/owner_replay.hpp"
#include "engine/bot_legs.hpp"
#include "engine/calculator.hpp"
#include "engine/classic_grid_exec.hpp"
#include "engine/etf/fills_etf.hpp"
#include "engine/fills.hpp"

#include <stdexcept>

namespace gt::engine {

void require_open_transaction(EngineContext& ctx, const char* what) {
    if (ctx.db().db().tx_depth() <= 0) {
        throw std::logic_error(std::string(what) + " must run inside LedgerDb::atomic()");
    }
}

void reset_bot_rejects(storage::BotConfig& bot) {
    bot.consecutive_rejects = 0;
    bot.reject_backoff_until.reset();
    bot.sell_consecutive_rejects = 0;
    bot.sell_reject_backoff_until.reset();
    bot.last_reject_reason.clear();
    bot.auto_recovery_attempts = 0;
}

storage::CashflowEntry cashflow_row(EngineContext& ctx, const storage::BotConfig& bot, std::string tier_label) {
    storage::CashflowEntry e;
    e.id = new_id("cf-", 8);
    e.bot_id = bot.id;
    e.bot_name = bot.name;
    e.symbol = bot.symbol;
    e.cycle_count = bot.cycle_count;
    e.tier_label = std::move(tier_label);
    e.created_at = ctx.now_iso();
    return e;
}

namespace {

void set_bot_status(storage::BotConfig& bot, core::BotStatus to) {
    if (core::can_transition(bot.status, to)) bot.status = to;
}

}  // namespace

FillResult apply_buy_fill(EngineContext& ctx, storage::BotConfig& bot, std::optional<std::int64_t> tranche_index,
                          const FillDelta& d, storage::OrderRecord& order, const storage::AppSettings& s) {
    require_open_transaction(ctx, "apply_buy_fill");
    recover_buy_cycle(ctx, bot, order, d.fill_id, d.check_chronology);
    if (bot.custom_etf_id) return etf::apply_etf_bot_buy_fill(ctx, bot, tranche_index, d, order, s);  // M4-C1 basket bot
    if (bot.strategy_type == storage::StrategyType::ClassicGrid) {
        return apply_classic_grid_buy_fill(ctx, bot, tranche_index, d, order, s);
    }
    const AccountProfile& prof = ctx.profile();
    const Money gross = d.gross ? r2(*d.gross) : notional_2dp(d.price, d.qty);
    Money fee;
    if (d.fee) {
        fee = r2(*d.fee);
    } else {
        fee = next_fill_fee(ctx, order, d.qty, d.price, gross, s);
    }
    const Money net_outflow = r2(gross + fee);
    bot.pure_cost = r2(held_gross(bot) + gross);
    const Shares new_shares = bot.total_shares + d.qty;
    bot.total_shares = new_shares;
    bot.total_cost_basis = r2(bot.total_cost_basis + net_outflow);
    bot.avg_cost = per_share_2dp(*bot.pure_cost, std::max<std::int64_t>(new_shares.count(), 1));
    bot.fees_paid_usd = r2(bot.fees_paid_usd + fee);
    reset_bot_rejects(bot);

    bool reset_tp = false;
    const bool exiting_now = bot_exit_active(bot);
    if (bot.trailing_armed && !exiting_now) {
        bot.trailing_armed = false;  // a re-buy resets the trailing stop (never while Tier 3 is exiting: red-team P1-1)
        bot.trailing_high_price = d.price;
        reset_tp = true;
    } else if (!bot.trailing_armed) {
        bot.trailing_high_price = core::max_of(bot.trailing_high_price, d.price);
    }
    if (!bot.is_paused) {
        set_bot_status(bot, (exiting_now && bot.trailing_armed) ? core::BotStatus::Trailing : core::BotStatus::Holding);
    } else {
        set_bot_status(bot, core::BotStatus::Paused);  // P1-2: an in-flight fill never un-pauses
    }

    const bool same_cycle = !order.cycle_count || *order.cycle_count == bot.cycle_count;
    storage::TrancheState* tr = tranche_index ? find_tranche(bot, *tranche_index) : nullptr;
    if (tr != nullptr && same_cycle) {
        tr->filled_shares = tr->filled_shares + d.qty;
        tr->fill_price = d.price;
        tr->filled_at = ctx.now_iso();
        const auto sibs = open_buy_orders_for_tranche(ctx, bot.id, tr->index, bot.cycle_count, order.id);
        if (!sibs.empty()) {
            relock_or_release_tranche(ctx, bot, *tr, order.id, core::TrancheStatus::Waiting);
        } else if (tr->planned_shares.is_positive() && tr->filled_shares >= tr->planned_shares) {
            set_tranche_status(*tr, core::TrancheStatus::Filled);
            tr->staged_order_id.reset();
            tr->staged_at.reset();
            tr->immediate_cap_pct.reset();  // Wave 2 (A1): the immediate intent is complete
        } else if (d.is_complete) {
            set_tranche_status(*tr, core::TrancheStatus::Waiting);
            tr->staged_order_id.reset();
            tr->staged_at.reset();
        }
        if (tr->index == 1 && !bot.t1_anchor_price) {
            bot.t1_anchor_price = d.price;
            if (bot.anchor_mode == storage::AnchorMode::DeepDip) {
                calc::TranchePlanInput in{bot.budget_usd, bot.tranche_weights, bot.buy_drops_pct, storage::AnchorMode::DeepDip,
                                          bot.reference_high, d.price, d.price, calc::effective_buy_fee_rate(ctx.market(), s),
                                          ctx.market(), bot.symbol};
                const auto recalc = calc::compute_tranche_plan(in);
                const std::size_t n = std::min(bot.tranches.size(), recalc.size());
                for (std::size_t i = 1; i < n; ++i) {
                    if (bot.tranches[i].status == core::TrancheStatus::Waiting) {
                        bot.tranches[i].trigger_price = recalc[i].trigger_price;
                        bot.tranches[i].planned_shares = recalc[i].planned_shares;
                    }
                }
            }
        }
    }
    if (bot.strategy_type == storage::StrategyType::WideGrid) refresh_tp_tiers(ctx, bot, reset_tp);

    storage::AccountPools pools = ctx.pools();
    pools.broker_cash_usd = r2(pools.broker_cash_usd - net_outflow);  // P1-4: negative cash is never masked
    pools = ctx.save_pools(pools);
    bot = ctx.db().save_bot(bot, ctx.now_iso());

    FillResult r;
    r.broker_cash = pools.broker_cash_usd;
    if (pools.broker_cash_usd.is_negative()) {
        Json a = Json::object();
        a["broker_cash_usd"] = money_json(pools.broker_cash_usd);
        a["order_id"] = order.id;
        a["message"] = "買進 " + order.symbol + " " + std::to_string(d.qty.count()) + " 股後" + std::string(prof.pool_zh()) +
                       "帳上現金為負數 (" + std::string(prof.cur()) + fmt2(pools.broker_cash_usd) + ")！已鎖定新買單，" +
                       std::string(prof.overdraft_check_zh());
        r.alerts.push_back(make_event("cash_overdraft_alert", std::move(a)));
    }
    Json p = Json::object();
    p["order"] = order_json(order);
    p["bot"] = bot_json(bot);
    p["delta_qty"] = d.qty.count();
    r.event = make_event(d.is_complete ? "order_filled" : "order_partial_filled", std::move(p));
    return r;
}

}  // namespace gt::engine
