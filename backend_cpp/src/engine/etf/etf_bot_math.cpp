// GridTrader route C - M4-C1 custom-ETF basket math (see etf_bot_math.hpp).
#include "engine/etf/etf_bot_math.hpp"

#include "engine/etf/etf_common.hpp"
#include "engine/order_guards.hpp"

#include <algorithm>

namespace gt::engine::etf {
namespace {

constexpr std::int64_t kE8 = 100'000'000;
constexpr std::int64_t kE9 = 1'000'000'000;

std::int64_t sum_raw(const std::vector<std::pair<std::size_t, Money>>& v) {
    std::int64_t s = 0;
    for (const auto& kv : v) s = core::checked_add(s, kv.second.raw());
    return s;
}

}  // namespace

Money buy_cost(Shares qty, Px unit_price, Ratio fee_rate, Money min_fee) {
    if (!qty.is_positive()) return Money{};
    const Money gross = core::notional(unit_price, qty);
    // gross + max(gross x rate, min_fee) in 1e-12 units, then ceil to the cent (1e-12 -> cents = / 1e10)
    const std::int64_t fee_e12 = core::max_of(core::checked_mul(gross.raw(), fee_rate.raw()), core::checked_mul(min_fee.raw(), kE8));
    WideAcc acc;
    acc.add_product(gross.raw(), kE8);
    acc.add(fee_e12);
    return Money::from_raw(core::checked_mul(acc.narrow(10'000'000'000, core::Round::Ceil), 100));
}

Shares affordable_shares(Money budget, Px unit_price, Ratio fee_rate, Money min_fee) {
    if (!budget.is_positive() || !unit_price.is_positive()) return Shares{};
    std::int64_t hi = core::div_round_or_throw(budget.raw(), unit_price.raw(), core::Round::Floor);  // budget // price
    std::int64_t lo = 0;
    if (buy_cost(Shares::of(hi), unit_price, fee_rate, min_fee) <= budget) return Shares::of(hi);
    // cost is monotonic in qty: the largest qty in [lo, hi) whose cost fits
    while (hi - lo > 1) {
        const std::int64_t mid = lo + (hi - lo) / 2;
        if (buy_cost(Shares::of(mid), unit_price, fee_rate, min_fee) <= budget) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return Shares::of(lo);
}

Money leg_budget(Money budget, const LegSpec& s) {
    if (s.w_den <= 0) return Money{};
    return Money::from_raw(core::mul_div_or_throw(budget.raw(), s.w_num, s.w_den, core::Round::Floor));
}

std::vector<storage::EtfBasketLeg> plan_basket_buy(Money budget, const std::vector<LegSpec>& specs, Ratio fee_rate,
                                                   Money min_fee, bool keep_every_leg) {
    std::vector<Shares> qty;
    qty.reserve(specs.size());
    for (const auto& s : specs) qty.push_back(affordable_shares(leg_budget(budget, s), s.limit_price, fee_rate, min_fee));
    const auto cost = [&](std::size_t i) { return buy_cost(qty[i], specs[i].limit_price, fee_rate, min_fee); };
    const auto total = [&] {
        Money t;
        for (std::size_t i = 0; i < specs.size(); ++i) t = t + cost(i);
        return t;
    };
    if (keep_every_leg) {
        std::vector<std::size_t> order(specs.size());
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return specs[a].limit_price < specs[b].limit_price; });
        for (const std::size_t i : order) {
            if (qty[i].is_positive() || !specs[i].limit_price.is_positive()) continue;
            const auto saved = qty;
            qty[i] = Shares::of(1);
            while (total() > budget) {
                // donor = the multi-share leg most above its own budget share
                std::optional<std::size_t> donor;
                Money best;
                for (std::size_t k = 0; k < specs.size(); ++k) {
                    if (qty[k] <= Shares::of(1)) continue;
                    const Money over = cost(k) - leg_budget(budget, specs[k]);
                    if (!donor || over > best) {
                        donor = k;
                        best = over;
                    }
                }
                if (!donor) break;
                qty[*donor] = qty[*donor] - Shares::of(1);
            }
            if (total() > budget) qty = saved;  // cannot fit without overspending the batch
        }
    }
    std::vector<storage::EtfBasketLeg> legs;
    for (std::size_t i = 0; i < specs.size(); ++i) {
        const auto& s = specs[i];
        storage::EtfBasketLeg l;
        l.symbol = s.symbol;
        l.name_zh = s.name_zh;
        // round(weight x 100, 2) as a percent
        l.target_weight_pct = s.w_den > 0 ? Ratio::from_raw(core::checked_mul(
                                                core::mul_div_or_throw(s.w_num, 10'000, s.w_den, core::Round::HalfEven), 1'000'000))
                                          : Ratio{};
        l.est_price = s.price;
        l.est_cost_usd = cost(i);
        l.planned_shares = qty[i];
        legs.push_back(std::move(l));
    }
    return legs;
}

Money round_up_budget(Money amount, bool twd) {
    const std::int64_t step = twd ? 100 : 10;
    const std::int64_t units = core::mul_div_or_throw(amount.raw(), 102, core::checked_mul(100, Money::from_units(step).raw()), core::Round::Ceil);
    return Money::from_units(core::checked_mul(units, step));
}

std::vector<std::pair<std::string, Shares>> allocate_rebalancing_sell(const std::vector<SellHolding>& holdings, Ratio sell_ratio_pct) {
    struct Row {
        std::string sym;
        std::int64_t held, free;
        Px price;
        Ratio w;
        Money value;  // held x price
    };
    std::vector<Row> rows;
    for (const auto& h : holdings) {
        if (!h.held.is_positive() || !h.price.is_positive()) continue;
        const std::int64_t f = std::max<std::int64_t>(std::min(h.sellable.count(), h.held.count()), 0);
        rows.push_back({h.symbol, h.held.count(), f, h.price, core::max_of(h.target_weight_pct, Ratio{}), core::notional(h.price, h.held)});
    }
    std::vector<std::pair<std::string, Shares>> out;
    Money total_value;
    std::int64_t total_shares = 0;
    for (const auto& r : rows) {
        total_value = total_value + r.value;
        total_shares += r.held;
    }
    const Ratio ratio = core::min_of(core::max_of(sell_ratio_pct, Ratio{}), Ratio::from_units(100));
    if (!total_value.is_positive() || !ratio.is_positive()) return out;
    if (ratio >= Ratio::from_units(100)) {
        for (const auto& r : rows) {
            if (r.free > 0) out.emplace_back(r.sym, Shares::of(r.free));
        }
        return out;
    }
    const Money target = Money::from_raw(core::mul_div_or_throw(total_value.raw(), ratio.raw(), 100 * kE8, core::Round::HalfEven));
    const Money remaining_value = total_value - target;
    const std::size_t n = rows.size();
    std::vector<Money> cap(n), want(n);
    for (std::size_t i = 0; i < n; ++i) cap[i] = core::notional(rows[i].price, Shares::of(rows[i].free));
    // Distribute `amount` by `weights` respecting caps; returns what could not be placed.
    const auto take = [&](const std::vector<std::pair<std::size_t, Money>>& weights, Money amount) {
        Money left = amount;
        for (int round = 0; round < 64 && left.is_positive(); ++round) {
            std::vector<std::pair<std::size_t, Money>> live;
            for (const auto& [i, v] : weights) {
                if (v.is_positive() && cap[i] - want[i] > Money{}) live.emplace_back(i, v);
            }
            if (live.empty()) break;
            const std::int64_t pool = sum_raw(live);
            Money placed;
            for (const auto& [i, v] : live) {
                const Money share = Money::from_raw(core::mul_div_or_throw(left.raw(), v.raw(), pool, core::Round::Floor));
                const Money add = core::min_of(share, cap[i] - want[i]);
                want[i] = want[i] + add;
                placed = placed + add;
            }
            if (!placed.is_positive()) break;
            left = left - placed;
        }
        return left;
    };
    std::vector<std::pair<std::size_t, Money>> dropped, excess, rest;
    Money dropped_sum, total_excess;
    for (std::size_t i = 0; i < n; ++i) {
        if (!rows[i].w.is_positive()) {
            dropped.emplace_back(i, rows[i].value);
            dropped_sum = dropped_sum + rows[i].value;
        }
    }
    const Money first = core::min_of(dropped_sum, target);
    Money left = take(dropped, first) + (target - first);
    for (std::size_t i = 0; i < n; ++i) {
        if (!rows[i].w.is_positive()) continue;
        const Money goal = Money::from_raw(core::mul_div_or_throw(remaining_value.raw(), rows[i].w.raw(), 100 * kE8, core::Round::HalfEven));
        const Money ex = core::max_of(rows[i].value - goal, Money{});
        excess.emplace_back(i, ex);
        total_excess = total_excess + ex;
    }
    if (left.is_positive() && total_excess.is_positive()) {
        left = take(excess, core::min_of(left, total_excess)) + core::max_of(left - total_excess, Money{});
    }
    if (left.is_positive()) {
        for (std::size_t i = 0; i < n; ++i) rest.emplace_back(i, rows[i].value - want[i]);
        take(rest, left);
    }
    // whole shares: floor(want / price + 1e-9), capped by the free shares
    std::vector<std::int64_t> units_e9(n), qty(n);
    Money sold;
    for (std::size_t i = 0; i < n; ++i) {
        units_e9[i] = core::mul_div_or_throw(want[i].raw(), kE9, rows[i].price.raw(), core::Round::Floor);
        qty[i] = std::min<std::int64_t>((units_e9[i] + 1) / kE9, rows[i].free);
        sold = sold + core::notional(rows[i].price, Shares::of(qty[i]));
    }
    Money shortfall = target - sold;
    std::vector<std::size_t> order(n);
    for (std::size_t i = 0; i < n; ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return units_e9[a] % kE9 > units_e9[b] % kE9; });
    for (const std::size_t i : order) {
        const Money held_val = core::notional(rows[i].price, Shares::of(qty[i]));
        if (want[i] > held_val && qty[i] < rows[i].free && core::checked_mul(shortfall.raw(), 2) >= rows[i].price.raw()) {
            ++qty[i];
            shortfall = shortfall - Money::from_raw(rows[i].price.raw());
        }
    }
    std::int64_t total_qty = 0;
    for (const auto q : qty) total_qty += q;
    if (total_qty == 0 && total_shares >= 3) {
        std::optional<std::size_t> best;
        for (std::size_t i = 0; i < n; ++i) {
            if (!want[i].is_positive() || rows[i].free <= 0) continue;
            if (!best || units_e9[i] > units_e9[*best]) best = i;
        }
        if (best) {
            qty[*best] = 1;
            total_qty = 1;
        }
    }
    if (total_shares > 1 && total_qty >= total_shares) {
        // a partial take-profit must never close the whole position
        std::optional<std::size_t> keep;
        for (std::size_t i = 0; i < n; ++i) {
            if (qty[i] <= 0) continue;
            if (!keep || units_e9[i] - qty[i] * kE9 < units_e9[*keep] - qty[*keep] * kE9) keep = i;
        }
        if (keep) --qty[*keep];
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (qty[i] > 0) out.emplace_back(rows[i].sym, Shares::of(qty[i]));
    }
    return out;
}

Money etf_min_fee(EngineContext& ctx, const storage::AppSettings& s) {
    return ctx.market() == core::Market::TW ? core::max_of(s.tw_odd_lot_min_fee_twd, Money{}) : Money::from_raw(100);
}

std::vector<LegSpec> leg_specs(EngineContext& ctx, const std::vector<storage::EtfConstituent>& constituents,
                               const std::map<std::string, Px>& prices, Ratio slippage_pct, std::int64_t scale_num,
                               std::int64_t scale_den) {
    std::int64_t total_w = 0;
    for (const auto& c : constituents) {
        if (c.target_weight_pct.is_positive()) total_w = core::checked_add(total_w, c.target_weight_pct.raw());
    }
    if (total_w <= 0) total_w = Ratio::from_units(100).raw();
    std::vector<LegSpec> out;
    for (const auto& c : constituents) {
        if (!c.target_weight_pct.is_positive()) continue;
        const auto it = prices.find(c.symbol);
        const Px base = it == prices.end() ? Px{} : it->second;
        const Px scaled = (scale_num == scale_den || scale_den <= 0)
                              ? base
                              : Px::from_raw(core::mul_div_or_throw(base.raw(), scale_num, scale_den, core::Round::HalfEven));
        LegSpec s;
        s.symbol = c.symbol;
        s.name_zh = c.name_zh;
        s.w_num = c.target_weight_pct.raw();
        s.w_den = total_w;
        s.price = scaled;
        s.limit_price = scaled.is_positive() ? round_market_price(ctx, px_scale_pct(scaled, slippage_pct, true), c.symbol,
                                                                  core::Round::Ceil, false, std::nullopt)
                                             : Px{};
        out.push_back(std::move(s));
    }
    return out;
}

}  // namespace gt::engine::etf
