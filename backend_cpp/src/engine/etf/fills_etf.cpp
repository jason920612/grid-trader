// GridTrader route C - M4-C1 custom-ETF fill settlement (see fills_etf.hpp).
#include "engine/etf/fills_etf.hpp"

#include "engine/bot_legs.hpp"
#include "engine/bot_rules.hpp"
#include "engine/calculator.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_themes.hpp"
#include "storage/codec_order.hpp"

#include <algorithm>

namespace gt::engine::etf {
namespace {

constexpr std::int64_t kE8 = 100'000'000;

struct Amounts {
    Money gross;
    Money fee;
};

Amounts delta_amounts(EngineContext& ctx, const storage::OrderRecord& o, const FillDelta& d, const storage::AppSettings& s) {
    Amounts a;
    a.gross = r2(d.gross ? *d.gross : core::notional(d.price, d.qty));
    if (d.fee) {
        a.fee = r2(*d.fee);
    } else {
        FeeArgs fa;
        fa.exclude_order_id = o.id;
        fa.order_type = to_core_order_type(o.order_type, o.tif);
        fa.tif = to_core_tif(o.tif);
        if (ctx.profile().tw()) fa.actual_lot = tw_lot_for(o.quantity);
        a.fee = ctx.calc_fees(o.action, d.qty, d.price, o.symbol, fa, &s).total_fees;
    }
    return a;
}

Json event_payload(const storage::OrderRecord& o, Shares delta) {
    Json p = Json::object();
    p["order"] = order_json(o);
    p["delta_qty"] = delta.count();
    return p;
}

std::string kind(const FillDelta& d) { return d.is_complete ? "order_filled" : "order_partial_filled"; }

storage::EtfConstituent& bot_row(storage::BotConfig& bot, const std::string& symbol) {
    for (auto& c : bot.etf_constituents) {
        if (c.symbol == symbol) return c;
    }
    storage::EtfConstituent row;
    row.symbol = symbol;
    bot.etf_constituents.push_back(row);
    return bot.etf_constituents.back();
}

void sum_rows(storage::BotConfig& bot) {
    Shares total;
    Money cost;
    for (const auto& c : bot.etf_constituents) {
        total = total + c.shares;
        cost = cost + c.total_cost_basis;
    }
    bot.total_shares = total;
    bot.total_cost_basis = total.is_positive() ? r2(cost) : Money{};
}

// (row.shares x row.avg + gross) / (row.shares + delta), 4 dp.
Px new_avg_4dp(const storage::EtfConstituent& row, Money gross, Shares delta) {
    const Money total = core::notional(row.avg_cost, row.shares) + gross;
    return per_share_4dp(total, (row.shares + delta).count());
}

// _etf_skim_delta: skim on the NET profit of the whole basket.
Money skim_delta(EngineContext& ctx, const storage::BotConfig& bot, const storage::OrderRecord& order, Money delta_realized,
                 Money skimmed_pool) {
    Money realized = delta_realized + order.booked_realized_profit_usd;
    Money skimmed = order.booked_skimmed_profit_usd;
    for (const auto& o : ctx.db().list_orders_by_etf_basket(order.etf_basket_id.value_or(""))) {
        if (o.id == order.id) continue;
        realized = realized + o.booked_realized_profit_usd;
        skimmed = skimmed + o.booked_skimmed_profit_usd;
    }
    Money delta = r2(pct_of_2dp(max_money(realized, Money{}), bot.skim_ratio_pct) - skimmed);
    if (delta.is_negative()) {
        delta = -r2(min_money(min_money(-delta, max_money(bot.skimmed_profit_usd, Money{})), max_money(skimmed_pool, Money{})));
    }
    return delta;
}

void start_next_cycle(EngineContext& ctx, storage::BotConfig& bot, const std::optional<CachedMarket>& known, Px exit_nav,
                      const storage::AppSettings& s) {
    ++bot.cycle_count;
    bot.avg_cost = Px{};
    bot.total_cost_basis = Money{};
    bot.trailing_high_price = Px{};
    bot.t1_anchor_price.reset();
    bot.trailing_armed = false;
    bot.reference_high = r2(exit_nav);
    if (bot.anchor_mode == storage::AnchorMode::DeepDip && !bot.buy_drops_pct.empty() && !bot.buy_drops_pct.front().is_positive()) {
        // same rule as ordinary bots: do not re-buy at the exit price, wait for a fresh dip
        bot.anchor_mode = storage::AnchorMode::SwingHigh;
        std::vector<Ratio> curve{Ratio::from_units(6), Ratio::from_units(13), Ratio::from_units(21)};
        curve.resize(std::min(curve.size(), bot.tranche_weights.size()));
        while (curve.size() < bot.tranche_weights.size()) curve.push_back(core::min_of(curve.back() + Ratio::from_units(7), Ratio::from_units(90)));
        bot.buy_drops_pct = curve;
    }
    calc::TranchePlanInput in;
    in.budget = bot.budget_usd;
    in.tranche_weights = bot.tranche_weights;
    in.buy_drops_pct = bot.buy_drops_pct;
    in.anchor_mode = bot.anchor_mode;
    in.reference_high = bot.reference_high;
    in.current_price = exit_nav;
    bot.tranches = calc::compute_tranche_plan(in);
    if (known) {
        sync_etf_rows(ctx, bot, known->etf);
        replan_unfired(ctx, bot, known->etf, known->prices, known->nav, &s);
    }
    rebuild_etf_tiers(bot, true);
    bot.status = bot.is_paused ? core::BotStatus::Paused : core::BotStatus::Monitoring;
}

}  // namespace

bool is_silent_fill_alert(const std::string& type) noexcept { return type == "spot_order_filled" || type == "custom_etf_order_filled"; }

void align_etf_avg_cost(storage::BotConfig& bot, Px nav, Money market_value) {
    if (nav.is_positive() && market_value.is_positive() && bot.total_shares.is_positive() && bot.total_cost_basis.is_positive()) {
        bot.avg_cost = Px::from_raw(core::mul_div_or_throw(nav.raw(), bot.total_cost_basis.raw(), market_value.raw(), core::Round::HalfEven));
    }
}

bool maybe_arm_etf_trailing(storage::BotConfig& bot, Px nav) {
    if (bot.strategy_type != storage::StrategyType::WideGrid || !bot.total_shares.is_positive() || bot.trailing_armed || bot.tp_tiers.size() < 3) {
        return false;
    }
    if (bot.tp_tiers[0].status != core::TierStatus::Filled || bot.tp_tiers[1].status != core::TierStatus::Filled) return false;
    bot.trailing_armed = true;
    bot.trailing_high_price = core::max_of(bot.trailing_high_price, r2(nav));
    bot.tp_tiers[2].status = core::TierStatus::Armed;
    bot.tp_tiers[2].target_price = stop_line(bot);
    if (!bot.is_paused) bot.status = core::BotStatus::Trailing;
    return true;
}

FillResult apply_custom_etf_fill(EngineContext& ctx, storage::OrderRecord& order, const FillDelta& d, const storage::AppSettings& s) {
    require_open_transaction(ctx, "apply_custom_etf_fill");
    auto etf_opt = get_etf(ctx, order.bot_id.value_or(""));
    if (!etf_opt) {
        log_event(core::LogLevel::Error, "etf_fill_for_missing_etf", {{"order_id", order.id}});
        FillResult r = apply_spot_fill(ctx, order, d, s);
        r.event.type = "late_fill_recovered";
        r.event.payload["event"] = r.event.type;
        return r;
    }
    storage::CustomEtf etf = std::move(*etf_opt);
    const AccountProfile& prof = ctx.profile();
    const Amounts a = delta_amounts(ctx, order, d, s);
    const bool buy = order.action == core::Action::Buy;
    const Money net = buy ? r2(a.gross + a.fee) : r2(a.gross - a.fee);  // V-02: never zero-clamp negative marginal sell proceeds
    const std::string sym = upper_strip(order.symbol);
    storage::EtfConstituent* c = find_constituent(etf, sym);
    if (c == nullptr) {
        storage::EtfConstituent row;
        row.symbol = sym;
        if (const auto fb = fallback_quote(ctx.market(), sym)) row.name_zh = fb->name_zh;
        row.target_weight_pct = Ratio::from_raw(1'000'000);  // 0.01 %
        etf.constituents.push_back(row);
        c = &etf.constituents.back();
    }
    storage::AccountPools pools = ctx.pools();
    FillResult r;
    Money realized;
    if (buy) {
        pools.broker_cash_usd = r2(pools.broker_cash_usd - net);
        const Shares new_shares = c->shares + d.qty;
        c->avg_cost = per_share_2dp(core::notional(c->avg_cost, c->shares) + a.gross, new_shares.count());
        c->shares = new_shares;
        c->total_cost_basis = r2(c->total_cost_basis + net);
        c->fees_paid_usd = r2(c->fees_paid_usd + a.fee);
        etf.fees_paid_usd = r2(etf.fees_paid_usd + a.fee);
        if (pools.broker_cash_usd.is_negative()) {
            Json al = Json::object();
            al["broker_cash_usd"] = money_json(pools.broker_cash_usd);
            al["order_id"] = order.id;
            al["message"] = "自組 ETF " + etf.ticker + " 買進 " + sym + " " + std::to_string(d.qty.count()) + " 股後" + std::string(prof.pool_zh()) +
                            "帳上現金為負數 (" + std::string(prof.cur()) + fmt2(pools.broker_cash_usd) + ")！已鎖定新買單，" +
                            std::string(prof.overdraft_check_zh());
            r.alerts.push_back(make_event("cash_overdraft_alert", std::move(al)));
        }
    } else {
        pools.broker_cash_usd = r2(pools.broker_cash_usd + net);
        if (d.qty > c->shares) {
            Json al = Json::object();
            al["order_id"] = order.id;
            al["symbol"] = sym;
            al["message"] = "自組 ETF " + etf.ticker + " 賣出 " + sym + " 成交 " + std::to_string(d.qty.count()) + " 股，超過帳上持股 " +
                            std::to_string(c->shares.count()) + " 股！" + (prof.paper ? "請核對本機模擬帳本持股。" : "請立即核對券商實際庫存。");
            r.alerts.push_back(make_event("sell_overfill_alert", std::move(al)));
        }
        const Shares basis_qty = min_shares(d.qty, c->shares);
        const Money sold_cost = (c->total_cost_basis.is_positive() && c->shares.is_positive())
                                    ? mul_frac_2dp(c->total_cost_basis, basis_qty.count(), c->shares.count())
                                    : notional_2dp(c->avg_cost, basis_qty);
        const Px prev_avg = c->avg_cost;
        realized = r2(net - sold_cost);
        const Shares rest = max_shares(c->shares - d.qty, Shares{});
        c->shares = rest;
        c->total_cost_basis = rest.is_positive() ? r2(max_money(c->total_cost_basis - sold_cost, Money{})) : Money{};
        if (!rest.is_positive()) c->avg_cost = Px{};
        c->realized_pnl_usd = r2(c->realized_pnl_usd + realized);
        c->fees_paid_usd = r2(c->fees_paid_usd + a.fee);
        etf.realized_pnl_usd = r2(etf.realized_pnl_usd + realized);
        etf.fees_paid_usd = r2(etf.fees_paid_usd + a.fee);
        order.booked_realized_profit_usd = r2(order.booked_realized_profit_usd + realized);
        ctx.db().save_order(order);
        storage::CashflowEntry e;
        e.id = new_id("cf-", 8);
        e.bot_id = etf.id;
        e.bot_name = owner_name(etf);
        e.symbol = sym;
        e.cycle_count = 1;
        e.tier_label = "自組 ETF " + etf.ticker + " 賣出 (" + sym + ")";
        e.shares_sold = d.qty;
        e.avg_cost = prev_avg;
        e.sell_price = d.price;
        e.gross_proceeds_usd = a.gross;
        e.fee_usd = a.fee;
        e.realized_profit_usd = realized;
        e.principal_returned_usd = sold_cost;
        e.profit_compounded_usd = realized;
        e.created_at = ctx.now_iso();
        ctx.db().save_ledger_entry(e);
    }
    ctx.db().save_custom_etf(etf, ctx.now_iso());
    pools = ctx.save_pools(pools);
    r.broker_cash = pools.broker_cash_usd;
    Json p = event_payload(order, d.qty);
    p["broker_cash_usd"] = money_json(pools.broker_cash_usd);
    r.event = make_event(kind(d), std::move(p));
    Json f = Json::object();
    f["etf_id"] = etf.id;
    f["ticker"] = etf.ticker;
    f["order"] = order_json(order);
    f["gross_order_value_usd"] = money_json(a.gross);
    f["total_fees_usd"] = money_json(a.fee);
    f["net_settlement_usd"] = money_json(net);
    f["cash_delta_usd"] = money_json(buy ? -net : net);
    f["realized_pnl_usd"] = money_json(realized);
    r.alerts.push_back(make_event("custom_etf_order_filled", std::move(f)));
    return r;
}

FillResult apply_etf_bot_buy_fill(EngineContext& ctx, storage::BotConfig& bot, std::optional<std::int64_t> tranche_index,
                                  const FillDelta& d, storage::OrderRecord& order, const storage::AppSettings& s) {
    require_open_transaction(ctx, "apply_etf_bot_buy_fill");
    const AccountProfile& prof = ctx.profile();
    const Amounts a = delta_amounts(ctx, order, d, s);
    const Money net = r2(a.gross + a.fee);
    const auto known = cached_market(ctx, bot, &s);
    const bool same_cycle = !order.cycle_count || *order.cycle_count == bot.cycle_count;
    storage::TrancheState* own = tranche_index ? find_tranche(bot, *tranche_index) : nullptr;
    if (own != nullptr && (!same_cycle || own->etf_basket_id != order.etf_basket_id)) own = nullptr;
    Px nav = known ? known->nav : Px{};
    if (!known) {
        nav = (own != nullptr && own->etf_fired_nav) ? *own->etf_fired_nav : (bot.avg_cost.is_positive() ? bot.avg_cost : bot.reference_high);
    }
    storage::EtfConstituent& row = bot_row(bot, order.symbol);
    row.avg_cost = new_avg_4dp(row, a.gross, d.qty);
    row.total_cost_basis = r2(row.total_cost_basis + net);
    row.fees_paid_usd = r2(row.fees_paid_usd + a.fee);
    row.shares = row.shares + d.qty;
    const Money prev_cost = bot.total_cost_basis;
    const Px prev_avg = bot.avg_cost;
    sum_rows(bot);
    bot.fees_paid_usd = r2(bot.fees_paid_usd + a.fee);
    if (known) {
        align_etf_avg_cost(bot, nav, etf_bot_value(bot, known->prices));
    } else if (nav.is_positive()) {
        std::int64_t units = core::mul_div_or_throw(net.raw(), kE8, nav.raw(), core::Round::HalfEven);
        if (prev_avg.is_positive()) units = core::checked_add(units, core::mul_div_or_throw(prev_cost.raw(), kE8, prev_avg.raw(), core::Round::HalfEven));
        if (units > 0) bot.avg_cost = Px::from_raw(core::mul_div_or_throw(bot.total_cost_basis.raw(), kE8, units, core::Round::HalfEven));
    }
    const bool selling = std::any_of(bot.tp_tiers.begin(), bot.tp_tiers.end(), [](const auto& t) { return t.tier == 3 && t.etf_fired_date; });
    const bool restart = bot.trailing_armed && !selling;
    if (restart) {
        bot.trailing_armed = false;
        bot.trailing_high_price = r2(nav);
    } else {
        bot.trailing_high_price = core::max_of(bot.trailing_high_price, r2(nav));
    }
    bot.status = bot.is_paused ? core::BotStatus::Paused : derive_active_bot_status(bot);
    if (own != nullptr) {
        for (auto& l : own->etf_legs) {
            if (l.symbol != order.symbol) continue;
            l.filled_shares = l.filled_shares + d.qty;
            l.filled_value_usd = r2(l.filled_value_usd + a.gross);
            l.last_error.clear();
        }
        own->filled_shares = own->filled_shares + d.qty;
        own->fill_price = r2(own->etf_fired_nav ? *own->etf_fired_nav : nav);
        own->filled_at = ctx.now_iso();
        if (own->index == 1 && !bot.t1_anchor_price) {
            bot.t1_anchor_price = own->fill_price;
            if (bot.anchor_mode == storage::AnchorMode::DeepDip) {
                if (known) {
                    replan_unfired(ctx, bot, known->etf, known->prices, nav, &s);
                } else {
                    for (std::size_t i = 1; i < bot.tranches.size(); ++i) {
                        auto& t = bot.tranches[i];
                        if (t.status == core::TrancheStatus::Waiting && !t.etf_fired_date) t.trigger_price = r2(scale_pct(*bot.t1_anchor_price, t.drop_pct, false));
                    }
                }
            }
        }
    }
    rebuild_etf_tiers(bot, restart);
    refresh_basket_status(ctx, bot);
    storage::AccountPools pools = ctx.pools();
    pools.broker_cash_usd = r2(pools.broker_cash_usd - net);
    pools = ctx.save_pools(pools);
    bot = ctx.db().save_bot(bot, ctx.now_iso());
    FillResult r;
    r.broker_cash = pools.broker_cash_usd;
    if (pools.broker_cash_usd.is_negative()) {
        Json al = Json::object();
        al["broker_cash_usd"] = money_json(pools.broker_cash_usd);
        al["order_id"] = order.id;
        al["message"] = "自組 ETF 機器人 " + bot.name + " 買進 " + order.symbol + " " + std::to_string(d.qty.count()) + " 股後" +
                        std::string(prof.pool_zh()) + "帳上現金為負數 (" + std::string(prof.cur()) + fmt2(pools.broker_cash_usd) +
                        ")！已鎖定新買單，" + std::string(prof.overdraft_check_zh());
        r.alerts.push_back(make_event("cash_overdraft_alert", std::move(al)));
    }
    Json p = event_payload(order, d.qty);
    p["bot"] = bot_json(bot);
    r.event = make_event(kind(d), std::move(p));
    return r;
}

FillResult apply_etf_bot_sell_fill(EngineContext& ctx, storage::BotConfig& bot, std::optional<std::int64_t> tier_index,
                                   const FillDelta& d, storage::OrderRecord& order, const storage::AppSettings& s) {
    require_open_transaction(ctx, "apply_etf_bot_sell_fill");
    const AccountProfile& prof = ctx.profile();
    Amounts a = delta_amounts(ctx, order, d, s);
    const auto known = cached_market(ctx, bot, &s);
    const bool same_cycle = !order.cycle_count || *order.cycle_count == bot.cycle_count;
    storage::TakeProfitTierState* tier = tier_index ? find_tier(bot, *tier_index) : nullptr;
    storage::TakeProfitTierState* own = (tier != nullptr && same_cycle && tier->etf_basket_id == order.etf_basket_id) ? tier : nullptr;
    Px nav = known ? known->nav : Px{};
    if (!known) {
        nav = (own != nullptr && own->etf_fired_nav) ? *own->etf_fired_nav
                                                      : (bot.trailing_high_price.is_positive() ? bot.trailing_high_price : bot.avg_cost);
    }
    storage::EtfConstituent& row = bot_row(bot, order.symbol);
    const Shares qty = min_shares(d.qty, row.shares);
    const auto ledger = [&](const std::string& label, Shares shares) {
        storage::CashflowEntry e = cashflow_row(ctx, bot, label);
        e.symbol = order.symbol;
        e.shares_sold = shares;
        e.avg_cost = row.avg_cost;
        e.sell_price = d.price;
        return e;
    };
    FillResult r;
    storage::AccountPools pools = ctx.pools();
    if (qty < d.qty) {
        const Shares over = d.qty - qty;
        const Money o_gross = mul_frac_2dp(a.gross, over.count(), d.qty.count());
        const Money o_fee = mul_frac_2dp(a.fee, over.count(), d.qty.count());
        const Money o_net = r2(max_money(o_gross - o_fee, Money{}));
        pools.broker_cash_usd = r2(pools.broker_cash_usd + o_net);
        pools = ctx.save_pools(pools);
        storage::CashflowEntry e = ledger("⚠️ 超額賣出補帳 (" + std::to_string(over.count()) + "股)", over);
        e.gross_proceeds_usd = o_gross;
        e.fee_usd = o_fee;
        e.principal_returned_usd = o_net;
        ctx.db().save_ledger_entry(e);
        Json al = Json::object();
        al["bot_id"] = bot.id;
        al["symbol"] = order.symbol;
        al["overfill_qty"] = over.count();
        al["credited_cash_usd"] = money_json(o_net);
        al["message"] = bot.name + " 賣出 " + order.symbol + " 成交 " + std::to_string(d.qty.count()) + " 股，超出帳上持股 " +
                        std::to_string(qty.count()) + " 股；賣出款 " + std::string(prof.cur()) + fmt2(o_net) + " 已入帳" +
                        std::string(prof.pool_zh()) + "，" + (prof.paper ? "請核對本機模擬持股！" : "請立即核對券商庫存！");
        r.alerts.push_back(make_event("sell_overfill_alert", std::move(al)));
        a.gross = r2(a.gross - o_gross);
        a.fee = r2(a.fee - o_fee);
        if (!qty.is_positive()) {
            r.broker_cash = pools.broker_cash_usd;
            Json p = event_payload(order, d.qty);
            p["bot"] = bot_json(bot);
            p["ledger"] = storage::codec::encode_cashflow(e);
            p["overfill_qty"] = over.count();
            r.event = make_event(kind(d), std::move(p));
            return r;
        }
    }
    const Money basis = row.total_cost_basis.is_positive() ? mul_frac_2dp(row.total_cost_basis, qty.count(), row.shares.count())
                                                           : notional_2dp(row.avg_cost, qty);
    const Money net = r2(a.gross - a.fee);
    const Money realized = r2(net - basis);
    const Money skim = skim_delta(ctx, bot, order, realized, pools.skimmed_cash_pool_usd);
    const Money principal = realized.is_positive() ? basis : net;
    const std::string label = tier != nullptr ? tier->label : "手動賣出";
    storage::CashflowEntry entry = ledger(label + " · " + order.symbol + (d.is_complete ? "" : "（部分成交）"), qty);
    entry.gross_proceeds_usd = a.gross;
    entry.fee_usd = a.fee;
    entry.realized_profit_usd = realized;
    entry.principal_returned_usd = principal;
    entry.profit_skimmed_usd = skim;
    entry.profit_compounded_usd = r2(net - principal - skim);
    ctx.db().save_ledger_entry(entry);
    pools.broker_cash_usd = r2(pools.broker_cash_usd + net - skim);
    pools.skimmed_cash_pool_usd = r2(pools.skimmed_cash_pool_usd + skim);
    pools = ctx.save_pools(pools);
    order.booked_realized_profit_usd = r2(order.booked_realized_profit_usd + realized);
    order.booked_skimmed_profit_usd = r2(order.booked_skimmed_profit_usd + skim);
    ctx.db().save_order(order);
    row.shares = row.shares - qty;
    row.total_cost_basis = row.shares.is_positive() ? r2(max_money(row.total_cost_basis - basis, Money{})) : Money{};
    if (!row.shares.is_positive()) row.avg_cost = Px{};
    row.realized_pnl_usd = r2(row.realized_pnl_usd + realized);
    row.fees_paid_usd = r2(row.fees_paid_usd + a.fee);
    sum_rows(bot);
    bot.realized_profit_usd = r2(bot.realized_profit_usd + realized);
    bot.skimmed_profit_usd = r2(bot.skimmed_profit_usd + skim);
    bot.fees_paid_usd = r2(bot.fees_paid_usd + a.fee);
    if (known) align_etf_avg_cost(bot, nav, etf_bot_value(bot, known->prices));
    if (own != nullptr) {
        for (auto& l : own->etf_legs) {
            if (l.symbol != order.symbol) continue;
            l.filled_shares = l.filled_shares + qty;
            l.filled_value_usd = r2(l.filled_value_usd + a.gross);
            l.last_error.clear();
        }
        own->filled_shares = own->filled_shares + qty;
        own->fill_price = r2(nav);
        own->filled_at = ctx.now_iso();
    }
    const std::int64_t prev_cycle = bot.cycle_count;
    const bool reset = !bot.total_shares.is_positive() && bot.auto_reset_cycle && bot.strategy_type == storage::StrategyType::WideGrid;
    if (reset) {
        start_next_cycle(ctx, bot, known, nav, s);
        ctx.db().cancel_compensation_orders_for_bot(bot.id, "第 " + std::to_string(prev_cycle) + " 輪已清倉換輪，自動取消舊輪排隊補償單", ctx.now_iso());
        r.cycle_reset_prev = prev_cycle;
    } else {
        refresh_basket_status(ctx, bot);
        maybe_arm_etf_trailing(bot, nav);
        rebuild_etf_tiers(bot);
        refresh_basket_status(ctx, bot);
        bot.status = bot.is_paused ? core::BotStatus::Paused : derive_active_bot_status(bot);
    }
    bot = ctx.db().save_bot(bot, ctx.now_iso());
    r.broker_cash = pools.broker_cash_usd;
    Json p = event_payload(order, d.qty);
    p["bot"] = bot_json(bot);
    p["ledger"] = storage::codec::encode_cashflow(entry);
    r.event = make_event(kind(d), std::move(p));
    return r;
}

namespace {

// max((avg x shares + gross_diff) / shares, 0.01) at 2 (or 4) decimals.
Px corrected_avg(Px avg, Shares shares, Money gross_diff, bool four_dp) {
    const Money total = core::notional(avg, shares) + gross_diff;
    const Px v = four_dp ? per_share_4dp(total, shares.count()) : per_share_2dp(total, shares.count());
    return core::max_of(v, Px::from_raw(100));
}

storage::CashflowEntry correction_row(EngineContext& ctx, std::string bot_id, std::string bot_name, const std::string& symbol,
                                      std::int64_t cycle, std::string label, Px sell_price, Money gross, Money fee,
                                      Money realized, Money skim) {
    storage::CashflowEntry e;
    e.id = new_id("cf-", 8);
    e.bot_id = std::move(bot_id);
    e.bot_name = std::move(bot_name);
    e.symbol = symbol;
    e.cycle_count = cycle;
    e.tier_label = std::move(label);
    e.sell_price = sell_price;
    e.gross_proceeds_usd = gross;
    e.fee_usd = fee;
    e.realized_profit_usd = realized;
    e.profit_skimmed_usd = skim;
    e.profit_compounded_usd = r2(realized - skim);
    e.created_at = ctx.now_iso();
    return e;
}

}  // namespace

void apply_custom_etf_price_correction(EngineContext& ctx, storage::OrderRecord& order, storage::AccountPools& pools,
                                       const PriceCorrection& c) {
    require_open_transaction(ctx, "apply_custom_etf_price_correction");
    const bool buy = order.action == core::Action::Buy;
    const std::string cur(ctx.profile().cur());
    const std::string sym = upper_strip(order.symbol);
    const std::string span = cur + fmt4(c.old_price) + "→" + cur + fmt4(c.new_price);
    const std::string buy_label = "自組ETF買進均價校正(已清倉損益調整 " + span + ")";
    const std::string sell_label = "自組ETF均價校正 (" + span + ")";
    const Money delta_realized = r2(c.cash_delta);
    pools.broker_cash_usd = r2(pools.broker_cash_usd + c.cash_delta);
    const auto book_realized = [&] {
        order.booked_realized_profit_usd = r2(order.booked_realized_profit_usd + delta_realized);
        ctx.db().save_order(order);
    };
    auto etf_opt = get_etf(ctx, order.bot_id.value_or(""));
    if (etf_opt) {
        storage::CustomEtf etf = std::move(*etf_opt);
        storage::EtfConstituent* con = find_constituent(etf, sym);
        etf.fees_paid_usd = r2(etf.fees_paid_usd + c.fee_diff);
        if (con != nullptr) con->fees_paid_usd = r2(con->fees_paid_usd + c.fee_diff);
        if (buy && con != nullptr && con->shares.is_positive()) {
            con->total_cost_basis = r2(max_money(con->total_cost_basis - c.cash_delta, Money{}));
            con->avg_cost = corrected_avg(con->avg_cost, con->shares, c.gross_diff, false);
        } else {
            // a SELL, or a BUY whose shares are already sold (R2 P3-2): the difference is realized PnL
            book_realized();
            if (con != nullptr) con->realized_pnl_usd = r2(con->realized_pnl_usd + delta_realized);
            etf.realized_pnl_usd = r2(etf.realized_pnl_usd + delta_realized);
            ctx.db().save_ledger_entry(correction_row(ctx, etf.id, owner_name(etf), sym, 1, buy ? buy_label : sell_label, c.new_price,
                                                      buy ? -c.gross_diff : c.gross_diff, c.fee_diff, delta_realized, Money{}));
        }
        ctx.db().save_custom_etf(etf, ctx.now_iso());
        return;
    }
    // P2-2 / R2 P3-2: the ETF was deleted (its fills settled into the manual position) - correct that cleanly
    auto pos = ctx.db().get_manual_position(sym);
    if (buy && pos && pos->shares.is_positive()) {
        pos->total_cost_basis = r2(max_money(pos->total_cost_basis - c.cash_delta, Money{}));
        pos->avg_cost = corrected_avg(pos->avg_cost, pos->shares, c.gross_diff, false);
        ctx.db().save_manual_position(*pos, ctx.now_iso());
        return;
    }
    book_realized();
    ctx.db().add_archived_custom_etf_realized_pnl(delta_realized, ctx.now_iso());
    const std::string name = order.bot_name && !order.bot_name->empty() ? *order.bot_name : std::string("已刪除自組ETF");
    ctx.db().save_ledger_entry(correction_row(ctx, order.bot_id.value_or(""), name, sym, 1, buy ? buy_label : sell_label, c.new_price,
                                              buy ? -c.gross_diff : c.gross_diff, c.fee_diff, delta_realized, Money{}));
}

void apply_etf_bot_price_correction(EngineContext& ctx, storage::BotConfig& bot, storage::OrderRecord& order,
                                    storage::AccountPools& pools, const PriceCorrection& c, const std::string& label) {
    require_open_transaction(ctx, "apply_etf_bot_price_correction");
    const bool buy = order.action == core::Action::Buy;
    storage::EtfConstituent& row = bot_row(bot, order.symbol);
    row.fees_paid_usd = r2(row.fees_paid_usd + c.fee_diff);
    bot.fees_paid_usd = r2(bot.fees_paid_usd + c.fee_diff);
    if (buy && row.shares.is_positive()) {
        const Money old_basis = bot.total_cost_basis;
        row.total_cost_basis = r2(max_money(row.total_cost_basis - c.cash_delta, Money{}));
        row.avg_cost = corrected_avg(row.avg_cost, row.shares, c.gross_diff, true);
        sum_rows(bot);
        if (old_basis.is_positive()) {
            bot.avg_cost = Px::from_raw(core::mul_div_or_throw(bot.avg_cost.raw(), bot.total_cost_basis.raw(), old_basis.raw(),
                                                               core::Round::HalfEven));
        }
        pools.broker_cash_usd = r2(pools.broker_cash_usd + c.cash_delta);
        rebuild_etf_tiers(bot);
        refresh_basket_status(ctx, bot);
    } else {
        // a sell, or a buy whose shares are already gone: the difference is realized profit
        const Money skim = buy ? Money{} : skim_delta(ctx, bot, order, c.cash_delta, pools.skimmed_cash_pool_usd);
        order.booked_realized_profit_usd = r2(order.booked_realized_profit_usd + c.cash_delta);
        order.booked_skimmed_profit_usd = r2(order.booked_skimmed_profit_usd + skim);
        ctx.db().save_order(order);
        pools.broker_cash_usd = r2(pools.broker_cash_usd + c.cash_delta - skim);
        pools.skimmed_cash_pool_usd = r2(pools.skimmed_cash_pool_usd + skim);
        row.realized_pnl_usd = r2(row.realized_pnl_usd + c.cash_delta);
        bot.realized_profit_usd = r2(bot.realized_profit_usd + c.cash_delta);
        bot.skimmed_profit_usd = r2(bot.skimmed_profit_usd + skim);
        ctx.db().save_ledger_entry(correction_row(ctx, bot.id, bot.name, order.symbol, order.cycle_count.value_or(bot.cycle_count), label,
                                                  order.fill_price.value_or(order.limit_price), buy ? -c.gross_diff : c.gross_diff,
                                                  c.fee_diff, c.cash_delta, skim));
    }
    bot = ctx.db().save_bot(bot, ctx.now_iso());
}

}  // namespace gt::engine::etf
