// GridTrader route C - M4-C1 custom-ETF fill settlement (see fills_etf.hpp).
#include "engine/us_fee_timeline.hpp"
#include "engine/owner_replay.hpp"
#include "engine/etf/fills_etf.hpp"

#include "engine/bot_legs.hpp"
#include "engine/bot_rules.hpp"
#include "engine/calculator.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_themes.hpp"
#include "engine/order_updates.hpp"
#include "engine/tentative_price.hpp"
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
        a.fee = next_fill_fee(ctx, o, d.qty, d.price, a.gross, s);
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

}  // namespace

// _etf_skim_delta: skim on the NET profit of the whole basket.
Money basket_skim_delta(EngineContext& ctx, const storage::BotConfig& bot, const storage::OrderRecord& order, Money delta_realized,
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

namespace {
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
        c->pure_cost = r2(held_gross(*c) + a.gross);
        c->avg_cost = per_share_2dp(*c->pure_cost, new_shares.count());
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
        const Shares excess = d.qty - basis_qty;
        const Money excess_gross = mul_frac_2dp(a.gross, excess.count(), d.qty.count());
        const Money excess_fee = mul_frac_2dp(a.fee, excess.count(), d.qty.count());
        realized = r2(net - (excess_gross - excess_fee) - sold_cost);
        const Shares rest = max_shares(c->shares - d.qty, Shares{});
        c->pure_cost = gross_after_sale(held_gross(*c), c->shares, basis_qty);
        c->shares = rest;
        c->total_cost_basis = rest.is_positive() ? r2(max_money(c->total_cost_basis - sold_cost, Money{})) : Money{};
        if (!rest.is_positive()) c->avg_cost = Px{};
        c->realized_pnl_usd = r2(c->realized_pnl_usd + realized);
        c->fees_paid_usd = r2(c->fees_paid_usd + a.fee - excess_fee);
        etf.realized_pnl_usd = r2(etf.realized_pnl_usd + realized);
        etf.fees_paid_usd = r2(etf.fees_paid_usd + a.fee - excess_fee);
        order.booked_realized_profit_usd = r2(order.booked_realized_profit_usd + realized);
        ctx.db().save_order(order);
        storage::CashflowEntry e;
        e.id = new_id("cf-", 8);
        e.bot_id = etf.id;
        e.bot_name = owner_name(etf);
        e.symbol = sym;
        e.cycle_count = 1;
        e.tier_label = "自組 ETF " + etf.ticker + " 賣出 (" + sym + ")";
        e.shares_sold = basis_qty;
        e.avg_cost = prev_avg;
        e.sell_price = d.price;
        e.gross_proceeds_usd = a.gross - excess_gross;
        e.fee_usd = a.fee - excess_fee;
        e.realized_profit_usd = realized;
        e.principal_returned_usd = sold_cost;
        e.profit_compounded_usd = realized;
        e.created_at = ctx.now_iso();
        if (basis_qty.is_positive()) ctx.db().save_ledger_entry(e);
        if (excess.is_positive()) {
            e.id = new_id("cf-", 8);
            e.tier_label = "自組 ETF 超額賣出補帳";
            e.shares_sold = excess;
            e.gross_proceeds_usd = excess_gross;
            e.fee_usd = excess_fee;
            e.realized_profit_usd = e.profit_compounded_usd = Money{};
            e.principal_returned_usd = excess_gross - excess_fee;
            ctx.db().save_ledger_entry(e);
        }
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

static void apply_basket_position(EngineContext& ctx, storage::BotConfig& bot, std::optional<std::int64_t> tranche_index,
                                  const FillDelta& d, const storage::OrderRecord& order, const storage::AppSettings& s,
                                  const Amounts& a) {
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
    const Money principal = r2(held_gross(row) + a.gross);
    row.avg_cost = per_share_4dp(principal, (row.shares + d.qty).count());
    row.pure_cost = principal;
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
}

FillResult apply_etf_bot_buy_fill(EngineContext& ctx, storage::BotConfig& bot, std::optional<std::int64_t> tranche_index,
                                  const FillDelta& d, storage::OrderRecord& order, const storage::AppSettings& s) {
    require_open_transaction(ctx, "apply_etf_bot_buy_fill");
    const AccountProfile& prof = ctx.profile();
    const Amounts a = delta_amounts(ctx, order, d, s);
    const Money net = r2(a.gross + a.fee);
    apply_basket_position(ctx, bot, tranche_index, d, order, s, a);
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
    const auto reopening = detach_reopening_buys(ctx, bot, order, d);
    const AccountProfile& prof = ctx.profile();
    Amounts a = delta_amounts(ctx, order, d, s);
    const auto known = cached_market(ctx, bot, &s);
    const bool same_cycle = !order.cycle_count || *order.cycle_count == bot.cycle_count;
    // AG-P1-1: never mutate a sell order's cycle_count to bot.cycle_count (preserves cycle isolation for history & replay).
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
        const Money o_net = r2(o_gross - o_fee);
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
    const Money skim = basket_skim_delta(ctx, bot, order, realized, pools.skimmed_cash_pool_usd);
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
    row.pure_cost = gross_after_sale(held_gross(row), row.shares, qty);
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
        remember_cycle_close(ctx, bot, d.fill_id);
        start_next_cycle(ctx, bot, known, nav, s);
        ctx.db().cancel_compensation_orders_for_bot(bot.id, "第 " + std::to_string(prev_cycle) + " 輪已清倉換輪，自動取消舊輪排隊補償單", ctx.now_iso());
        r.cycle_reset_prev = prev_cycle;
        for (const auto& [buy, delta] : reopening) {
            const auto index = buy.leg_type == storage::LegType::Tranche ? std::optional(buy.leg_index) : std::nullopt;
            apply_basket_position(ctx, bot, index, delta, buy, s, {*delta.gross, *delta.fee});
        }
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

Px corrected_avg(Money total, Shares shares, bool four_dp) {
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
                                       const PriceCorrection& c, CorrectionCapture* corr_cap) {
    require_open_transaction(ctx, "apply_custom_etf_price_correction");
    const bool buy = order.action == core::Action::Buy;
    const std::string cur(ctx.profile().cur());
    const std::string sym = upper_strip(order.symbol);
    const std::string span = cur + fmt4(c.old_price) + "→" + cur + fmt4(c.new_price);
    const std::string buy_label = c.fee_only ? "自組ETF買進手續費校正" : "自組ETF買進均價校正(已實現成本分攤 " + span + ")";
    const std::string sell_label = c.fee_only ? "自組ETF賣出手續費校正" : "自組ETF均價校正 (" + span + ")";
    const Money delta_realized = r2(c.cash_delta);
    const auto save_cf = [&](storage::CashflowEntry e) {
        ctx.db().save_ledger_entry(e);
        if (corr_cap != nullptr) corr_cap->cashflows.push_back(std::move(e));
    };
    pools.broker_cash_usd = r2(pools.broker_cash_usd + c.cash_delta);
    auto etf_opt = get_etf(ctx, order.bot_id.value_or(""));
    if (etf_opt) {
        storage::CustomEtf etf = std::move(*etf_opt);
        storage::EtfConstituent* con = find_constituent(etf, sym);
        etf.fees_paid_usd = r2(etf.fees_paid_usd + c.fee_diff);
        if (con != nullptr) con->fees_paid_usd = r2(con->fees_paid_usd + c.fee_diff);
        if (buy) {
            // R6-P1-05: chronologically split buy cost correction between remaining constituent shares & already-sold P&L!
            const Shares end_sh = con != nullptr ? con->shares : Shares{};
            const BuyReplaySplit split = compute_buy_cost_replay(
                ctx, order, end_sh, r2(-c.cash_delta), c.gross_diff, c.fee_diff,
                storage::LedgerDb::OwnerFillScope::CustomEtf, c.per_fill_diffs, std::nullopt, &c.per_fill_amounts);
            if (split.unreconstructible) throw UnreconstructiblePriceCorrRollback{};
            if (con != nullptr && con->shares.is_positive()) {
                if (corr_cap) corr_cap->held_gross_delta += split.held_gross_diff;
                con->pure_cost = split.exact_remaining_gross.value_or(r2(held_gross(*con) + split.held_gross_diff));
                con->total_cost_basis = r2(max_money(con->total_cost_basis + split.held_cost_diff, Money{}));
                if (!c.fee_only) con->avg_cost = corrected_avg(*con->pure_cost, con->shares, false);
            }
            if (!split.realized_pnl_diff.is_zero()) {
                order.booked_realized_profit_usd = r2(order.booked_realized_profit_usd + split.realized_pnl_diff);
                ctx.db().save_order(order);
                if (con != nullptr) con->realized_pnl_usd = r2(con->realized_pnl_usd + split.realized_pnl_diff);
                etf.realized_pnl_usd = r2(etf.realized_pnl_usd + split.realized_pnl_diff);
                save_cf(correction_row(ctx, etf.id, owner_name(etf), sym, 1, buy_label, c.new_price,
                                       r2(-(c.gross_diff - split.held_gross_diff)),
                                       r2(c.fee_diff - split.held_fee_diff), split.realized_pnl_diff, Money{}));
            }
        } else {
            order.booked_realized_profit_usd = r2(order.booked_realized_profit_usd + delta_realized);
            ctx.db().save_order(order);
            if (con != nullptr) con->realized_pnl_usd = r2(con->realized_pnl_usd + delta_realized);
            etf.realized_pnl_usd = r2(etf.realized_pnl_usd + delta_realized);
            save_cf(correction_row(ctx, etf.id, owner_name(etf), sym, 1, sell_label, c.new_price,
                                   c.gross_diff, c.fee_diff, delta_realized, Money{}));
        }
        ctx.db().save_custom_etf(etf, ctx.now_iso());
        return;
    }
    // P2-2 / R2 P3-2 / R6-P1-05: deleted ETF settled into manual position - replay across remaining vs sold shares!
    auto pos = ctx.db().get_manual_position(sym);
    if (buy) {
        const Shares cur_sh = pos ? pos->shares : Shares{};
        const BuyReplaySplit split = compute_buy_cost_replay(
            ctx, order, cur_sh, r2(-c.cash_delta), c.gross_diff, c.fee_diff,
            storage::LedgerDb::OwnerFillScope::CustomEtf, c.per_fill_diffs, std::nullopt, &c.per_fill_amounts);
        if (split.unreconstructible) throw UnreconstructiblePriceCorrRollback{};
        if (pos && pos->shares.is_positive()) {
            if (corr_cap) corr_cap->held_gross_delta += split.held_gross_diff;
            pos->pure_cost = split.exact_remaining_gross.value_or(r2(held_gross(*pos) + split.held_gross_diff));
            pos->total_cost_basis = r2(max_money(pos->total_cost_basis + split.held_cost_diff, Money{}));
            if (!c.fee_only) pos->avg_cost = corrected_avg(*pos->pure_cost, pos->shares, false);
            ctx.db().save_manual_position(*pos, ctx.now_iso());
        }
        if (!split.realized_pnl_diff.is_zero()) {
            order.booked_realized_profit_usd = r2(order.booked_realized_profit_usd + split.realized_pnl_diff);
            ctx.db().save_order(order);
            ctx.db().add_archived_custom_etf_realized_pnl(split.realized_pnl_diff, ctx.now_iso());
            const std::string name = order.bot_name && !order.bot_name->empty() ? *order.bot_name : std::string("已刪除自組ETF");
            save_cf(correction_row(ctx, order.bot_id.value_or(""), name, sym, 1, buy_label, c.new_price,
                                   r2(-(c.gross_diff - split.held_gross_diff)),
                                   r2(c.fee_diff - split.held_fee_diff), split.realized_pnl_diff, Money{}));
        }
        return;
    }
    order.booked_realized_profit_usd = r2(order.booked_realized_profit_usd + delta_realized);
    ctx.db().save_order(order);
    ctx.db().add_archived_custom_etf_realized_pnl(delta_realized, ctx.now_iso());
    const std::string name = order.bot_name && !order.bot_name->empty() ? *order.bot_name : std::string("已刪除自組ETF");
    save_cf(correction_row(ctx, order.bot_id.value_or(""), name, sym, 1, sell_label, c.new_price,
                           c.gross_diff, c.fee_diff, delta_realized, Money{}));
}

void apply_etf_bot_price_correction(EngineContext& ctx, storage::BotConfig& bot, storage::OrderRecord& order,
                                    storage::AccountPools& pools, const PriceCorrection& c, const std::string& label,
                                    CorrectionCapture* corr_cap) {
    require_open_transaction(ctx, "apply_etf_bot_price_correction");
    const bool buy = order.action == core::Action::Buy;
    storage::EtfConstituent& row = bot_row(bot, order.symbol);
    row.fees_paid_usd = r2(row.fees_paid_usd + c.fee_diff);
    bot.fees_paid_usd = r2(bot.fees_paid_usd + c.fee_diff);
    if (buy) {
        // R6-P1-04 + R7-10: pure price correction NEVER mutates order.cycle_count (preserves past-cycle sell replay)!
        const bool same_cycle = !order.cycle_count || *order.cycle_count == bot.cycle_count;
        const Shares end_sh = same_cycle ? row.shares : Shares{};
        const BuyReplaySplit split = compute_buy_cost_replay(
            ctx, order, end_sh, r2(-c.cash_delta), c.gross_diff, c.fee_diff,
            storage::LedgerDb::OwnerFillScope::EtfBotConstituent, c.per_fill_diffs, std::nullopt, &c.per_fill_amounts);
        if (split.unreconstructible) throw UnreconstructiblePriceCorrRollback{};
        Money total_skim;
        const bool has_sell_delta = std::any_of(split.sell_order_deltas.begin(), split.sell_order_deltas.end(),
                                                [](const auto& kv) { return !kv.second.is_zero(); });
        if (!split.realized_pnl_diff.is_zero() || has_sell_delta) {
            if (!split.sell_order_deltas.empty()) {
                for (const auto& [sell_oid, d_real] : split.sell_order_deltas) {
                    if (d_real.is_zero()) continue;
                    auto so = ctx.db().get_order_by_id(sell_oid);
                    if (!so) continue;
                    const Money pre_r = so->booked_realized_profit_usd;
                    const Money pre_s = so->booked_skimmed_profit_usd;
                    const Money sk = basket_skim_delta(ctx, bot, *so, d_real, pools.skimmed_cash_pool_usd);
                    so->booked_realized_profit_usd = r2(so->booked_realized_profit_usd + d_real);
                    // H22: constituent skim contributions are SIGNED so basket loss offsets (e.g. -$15) stay exact!
                    so->booked_skimmed_profit_usd = r2(so->booked_skimmed_profit_usd + sk);
                    ctx.db().save_order(*so);
                    if (corr_cap != nullptr &&
                        (so->booked_realized_profit_usd != pre_r || so->booked_skimmed_profit_usd != pre_s)) {
                        corr_cap->affected_sell_orders.emplace_back(
                            so->id, pre_r, pre_s, so->booked_realized_profit_usd, so->booked_skimmed_profit_usd);
                    }
                    bot.skimmed_profit_usd = r2(max_money(bot.skimmed_profit_usd + sk, Money{}));
                    pools.skimmed_cash_pool_usd = r2(max_money(pools.skimmed_cash_pool_usd + sk, Money{}));
                    total_skim = r2(total_skim + sk);
                }
            } else if (bot.skim_ratio_pct.is_positive() && !split.realized_pnl_diff.is_zero()) {
                const Money desired = pct_of_2dp(split.realized_pnl_diff, bot.skim_ratio_pct);
                Money sk = desired;
                if (desired.is_negative()) {
                    const Money claw = min_money(bot.skimmed_profit_usd, pools.skimmed_cash_pool_usd);
                    sk = -r2(min_money(abs_money(desired), max_money(claw, Money{})));
                }
                bot.skimmed_profit_usd = r2(max_money(bot.skimmed_profit_usd + sk, Money{}));
                pools.skimmed_cash_pool_usd = r2(max_money(pools.skimmed_cash_pool_usd + sk, Money{}));
                total_skim = sk;
            }
            row.realized_pnl_usd = r2(row.realized_pnl_usd + split.realized_pnl_diff);
            bot.realized_profit_usd = r2(bot.realized_profit_usd + split.realized_pnl_diff);
            if (!split.realized_pnl_diff.is_zero() || !total_skim.is_zero()) {
                storage::CashflowEntry cf = correction_row(ctx, bot.id, bot.name, order.symbol,
                                                           order.cycle_count.value_or(bot.cycle_count), label,
                                                           order.fill_price.value_or(order.limit_price),
                                                           r2(-(c.gross_diff - split.held_gross_diff)),
                                                           r2(c.fee_diff - split.held_fee_diff), split.realized_pnl_diff,
                                                           total_skim);
                ctx.db().save_ledger_entry(cf);
                if (corr_cap != nullptr) corr_cap->cashflows.push_back(std::move(cf));
            }
        }
        pools.broker_cash_usd = r2(pools.broker_cash_usd + c.cash_delta - total_skim);
        if (same_cycle && row.shares.is_positive()) {
            const Money old_basis = bot.total_cost_basis;
            if (corr_cap) corr_cap->held_gross_delta += split.held_gross_diff;
            row.pure_cost = split.exact_remaining_gross.value_or(r2(held_gross(row) + split.held_gross_diff));
            row.total_cost_basis = r2(max_money(row.total_cost_basis + split.held_cost_diff, Money{}));
            if (!c.fee_only) row.avg_cost = corrected_avg(*row.pure_cost, row.shares, true);
            sum_rows(bot);
            if (!c.fee_only && old_basis.is_positive()) {
                bot.avg_cost = Px::from_raw(core::mul_div_or_throw(bot.avg_cost.raw(), bot.total_cost_basis.raw(), old_basis.raw(),
                                                                   core::Round::HalfEven));
            }
            rebuild_etf_tiers(bot);
            refresh_basket_status(ctx, bot);
        }
    } else {
        const Money skim = c.cash_delta.is_zero() ? Money{} : basket_skim_delta(ctx, bot, order, c.cash_delta, pools.skimmed_cash_pool_usd);
        order.booked_realized_profit_usd = r2(order.booked_realized_profit_usd + c.cash_delta);
        order.booked_skimmed_profit_usd = r2(order.booked_skimmed_profit_usd + skim);
        ctx.db().save_order(order);
        pools.broker_cash_usd = r2(pools.broker_cash_usd + c.cash_delta - skim);
        pools.skimmed_cash_pool_usd = r2(pools.skimmed_cash_pool_usd + skim);
        row.realized_pnl_usd = r2(row.realized_pnl_usd + c.cash_delta);
        bot.realized_profit_usd = r2(bot.realized_profit_usd + c.cash_delta);
        bot.skimmed_profit_usd = r2(bot.skimmed_profit_usd + skim);
        storage::CashflowEntry cf = correction_row(ctx, bot.id, bot.name, order.symbol, order.cycle_count.value_or(bot.cycle_count),
                                                   label, order.fill_price.value_or(order.limit_price), c.gross_diff,
                                                   c.fee_diff, c.cash_delta, skim);
        ctx.db().save_ledger_entry(cf);
        if (corr_cap != nullptr) corr_cap->cashflows.push_back(std::move(cf));
    }
    bot = ctx.db().save_bot(bot, ctx.now_iso());
}

}  // namespace gt::engine::etf
