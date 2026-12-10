// GridTrader route C - M4-A exact fixed-point port of the calculator.py grid / tier / skim / preview functions
// (see calculator.hpp).
#include "engine/calculator.hpp"

#include "engine/engine_types.hpp"
#include "market/tick_size.hpp"

#include <algorithm>
#include <map>

namespace gt::engine::calc {
namespace {

using core::Round;
using storage::TakeProfitTierState;
using storage::TrancheState;
using TS = core::TierStatus;

constexpr std::int64_t kPct100 = 100 * Ratio::kScale;  // 100 % in Ratio raw units

Ratio clamp_ratio(Ratio v, Ratio lo, Ratio hi) { return v < lo ? lo : (hi < v ? hi : v); }

// price x num / kPct100 snapped exactly like calculator.py: TW round_tw_price(direction) on the exact value (the
// directional 1e-4 pre-rounding is exact: every tick is a multiple of 1e-4), US round(px, 2) half-even.
Px snap_scaled(Px price, std::int64_t num, core::Market market, std::string_view symbol, bool tw_down) {
    if (market == core::Market::TW) {
        const Round mode = tw_down ? Round::Floor : Round::Ceil;
        const Px raw = Px::from_raw(core::mul_div_or_throw(price.raw(), num, kPct100, mode));
        return market::round_tw_price(raw, symbol, mode);
    }
    const std::int64_t cents = core::mul_div_or_throw(price.raw(), num, core::checked_mul(kPct100, 100), Round::HalfEven);
    return Px::from_raw(core::checked_mul(cents, 100));
}

bool active_lock(TS s) noexcept {
    switch (s) {
        case TS::Staged:
        case TS::Submitted:
        case TS::CancelPending:
        case TS::Unknown: return true;
        case TS::Waiting:
        case TS::Armed:
        case TS::Exiting:
        case TS::PendingApproval:
        case TS::Filled: return false;
    }
    return false;
}

bool in_progress(const TakeProfitTierState* old, Shares filled) {
    return old != nullptr && (active_lock(old->status) || (filled.is_positive() && filled < old->planned_shares));
}

TakeProfitTierState carry_common(const TakeProfitTierState* old, std::int64_t tier) {
    TakeProfitTierState t;
    t.tier = tier;
    if (old == nullptr) return t;
    t.filled_shares = old->filled_shares;
    t.fill_price = old->fill_price;
    t.filled_at = old->filled_at;
    t.user_hold_date = old->user_hold_date;
    // P1-13 defense-in-depth: preserve ETF basket tier metadata even if single-stock helper is invoked
    t.etf_legs = old->etf_legs;
    t.etf_basket_id = old->etf_basket_id;
    t.etf_fired_date = old->etf_fired_date;
    t.etf_fired_nav = old->etf_fired_nav;
    if (active_lock(old->status)) {
        t.staged_order_id = old->staged_order_id;
        t.staged_at = old->staged_at;
    }
    return t;
}

}  // namespace

std::vector<Ratio> normalize_weights(const std::vector<Ratio>& weights) {
    std::vector<Ratio> out;
    if (weights.empty()) return out;
    Ratio total;
    for (const Ratio w : weights) total += w;
    if (!total.is_positive()) {
        const auto n = static_cast<std::int64_t>(weights.size());
        out.assign(weights.size(), Ratio::from_raw(core::div_round_or_throw(kPct100, n, Round::HalfEven)));
        return out;
    }
    out.reserve(weights.size());
    for (const Ratio w : weights) {
        // round(w * 100 / total, 4): one rounding to 1e-4 percent units, re-expressed in 1e-8 Ratio raw
        const std::int64_t q4 = core::mul_div_or_throw(w.raw(), 100 * 10'000, total.raw(), Round::HalfEven);
        out.push_back(Ratio::from_raw(core::checked_mul(q4, 10'000)));
    }
    return out;
}

Ratio effective_buy_fee_rate(core::Market market, const storage::AppSettings& s) {
    if (market == core::Market::TW) {
        const Ratio d = clamp_ratio(s.tw_fee_discount, Ratio{}, Ratio::from_units(1));
        return Ratio::from_raw(core::mul_div_or_throw(kTwStatutoryFeeRate.raw(), d.raw(), Ratio::kScale, Round::HalfEven));
    }
    const Ratio pct = core::max_of(s.fee_rate_pct, Ratio{});
    return Ratio::from_raw(core::div_round_or_throw(pct.raw(), 100, Round::HalfEven));
}

Ratio effective_roundtrip_cost_rate(core::Market market, const storage::AppSettings& s, std::string_view symbol) {
    const Ratio buy = effective_buy_fee_rate(market, s);
    if (market != core::Market::TW) return buy.times(2);
    Ratio tax;
    if (market::is_tw_bond_etf(symbol)) {
        tax = Ratio{};
    } else if (market::is_tw_etf(symbol)) {
        tax = Ratio::from_raw(core::div_round_or_throw(core::max_of(s.tw_etf_tax_rate_pct, Ratio{}).raw(), 100, Round::HalfEven));
    } else {
        tax = Ratio::from_raw(core::div_round_or_throw(core::max_of(s.tw_stock_tax_rate_pct, Ratio{}).raw(), 100, Round::HalfEven));
    }
    return buy.times(2) + tax;
}

Px scale_down_pct(Px price, Ratio pct, core::Market market, std::string_view symbol, bool tw_round_down) {
    return snap_scaled(price, core::checked_sub(kPct100, pct.raw()), market, symbol, tw_round_down);
}

Px scale_up_pct(Px price, Ratio pct, core::Market market, std::string_view symbol, bool tw_round_down) {
    return snap_scaled(price, core::checked_add(kPct100, pct.raw()), market, symbol, tw_round_down);
}

std::vector<TrancheState> compute_tranche_plan(const TranchePlanInput& in) {
    const std::vector<Ratio> norm = normalize_weights(in.tranche_weights);
    const std::size_t n = std::min(norm.size(), in.buy_drops_pct.size());
    const Px cent = Px::from_raw(100);
    const Px base_high = core::max_of(core::max_of(in.reference_high, in.current_price), cent);
    const bool deep_dip = in.anchor_mode == storage::AnchorMode::DeepDip;
    std::vector<TrancheState> out;
    if (n == 0) return out;
    Px planned_t1;
    if (in.t1_anchor_price && in.t1_anchor_price->is_positive()) {
        // _round_px(t1_anchor) == the anchor scaled by exactly 100 %
        planned_t1 = snap_scaled(*in.t1_anchor_price, kPct100, in.market, in.symbol, true);
    } else {
        planned_t1 = scale_down_pct(deep_dip ? in.current_price : base_high, in.buy_drops_pct[0], in.market, in.symbol, true);
    }
    out.reserve(n);
    for (std::size_t idx = 0; idx < n; ++idx) {
        const Ratio weight = norm[idx];
        const Ratio drop = in.buy_drops_pct[idx];
        const Money allocated = mul_frac_2dp(in.budget, weight.raw(), kPct100);
        Px trigger;
        if (deep_dip) {
            trigger = idx == 0 ? planned_t1 : scale_down_pct(planned_t1, drop, in.market, in.symbol, true);
        } else {
            trigger = scale_down_pct(base_high, drop, in.market, in.symbol, true);
        }
        trigger = core::max_of(trigger, cent);
        // floor(allocated / (trigger x (1 + fee_rate))): both amounts carry 1e-4, the fee multiplier 1e-8
        const std::int64_t denom = core::checked_mul(trigger.raw(), core::checked_add(Ratio::kScale, in.fee_rate.raw()));
        const std::int64_t planned = core::mul_div_or_throw(allocated.raw(), Ratio::kScale, denom, Round::Floor);
        TrancheState t;
        t.index = static_cast<std::int64_t>(idx) + 1;
        t.weight_pct = core::round_to(weight, 2, Round::HalfEven);
        t.drop_pct = drop;
        t.trigger_price = trigger;
        t.allocated_usd = allocated;
        t.planned_shares = Shares::of(std::max<std::int64_t>(planned, 0));
        out.push_back(std::move(t));
    }
    return out;
}

std::string tranche_plan_untradable_reason(const std::vector<TrancheState>& tranches, storage::AnchorMode anchor_mode) {
    const bool any = std::any_of(tranches.begin(), tranches.end(), [](const TrancheState& t) { return t.planned_shares.is_positive(); });
    if (!any) return "預算不足以買進任何一批（每批皆不足 1 股），請提高總投入額度";
    if (anchor_mode == storage::AnchorMode::DeepDip && !tranches.front().planned_shares.is_positive()) {
        return "第 1 批資金 " + fmt0(tranches.front().allocated_usd) + " 不足 1 股（觸發價 " + fmt2(tranches.front().trigger_price) +
               "），深跌階梯須先成交第 1 批才會啟動後續批次，此機器人將永遠不會下單；請提高總投入額度或第 1 批權重";
    }
    return "";
}

std::array<Shares, 3> split_whole_shares_three_tiers(Shares total) {
    const std::int64_t n = total.count();
    if (n <= 0) return {Shares{}, Shares{}, Shares{}};
    if (n == 1) return {Shares{}, Shares{}, Shares::of(1)};
    if (n == 2) return {Shares::of(1), Shares{}, Shares::of(1)};
    const std::int64_t t1 = n / 3;
    const std::int64_t t2 = n / 3;
    return {Shares::of(t1), Shares::of(t2), Shares::of(n - t1 - t2)};
}

std::vector<TakeProfitTierState> compute_tp_tiers(const TpTierInput& in) {
    std::map<std::int64_t, const TakeProfitTierState*> prev;  // {t.tier: t}: the last duplicate wins
    if (in.existing != nullptr) {
        for (const auto& t : *in.existing) prev[t.tier] = &t;
    }
    const auto get = [&prev](std::int64_t k) -> const TakeProfitTierState* {
        const auto it = prev.find(k);
        return it == prev.end() ? nullptr : it->second;
    };
    const TakeProfitTierState* old1 = get(1);
    const TakeProfitTierState* old2 = get(2);
    const TakeProfitTierState* old3 = get(3);
    const bool t1_filled = old1 != nullptr && old1->status == TS::Filled;
    const bool t2_filled = old2 != nullptr && old2->status == TS::Filled;
    const Shares f1 = old1 ? old1->filled_shares : Shares{};
    const Shares f2 = old2 ? old2->filled_shares : Shares{};
    const Shares f3 = old3 ? old3->filled_shares : Shares{};
    const Shares total = in.total_shares;
    Shares q1 = f1, q2 = f2, q3 = f3;
    if (!total.is_positive()) {
        // q = filled
    } else if (t1_filled && t2_filled) {
        q3 = f3 + total;
    } else if (t1_filled) {
        const Shares rem2 = in_progress(old2, f2) ? min_shares(max_shares(old2->planned_shares - f2, Shares{}), total)
                                                  : Shares::of(total.count() / 2);
        q2 = f2 + rem2;
        q3 = f3 + (total - rem2);
    } else {
        Shares rem1, rem2, rem3;
        if (in_progress(old1, f1)) {
            rem1 = min_shares(max_shares(old1->planned_shares - f1, Shares{}), total);
            const Shares left = total - rem1;
            rem2 = Shares::of(left.count() / 2);
            rem3 = left - rem2;
        } else {
            const auto s = split_whole_shares_three_tiers(total);
            rem1 = s[0];
            rem2 = s[1];
            rem3 = s[2];
        }
        q1 = f1 + rem1;
        q2 = f2 + rem2;
        q3 = f3 + rem3;
    }
    std::optional<Px> tp1_price, tp2_price, trail_trigger;
    if (in.avg_cost.is_positive()) {
        tp1_price = scale_up_pct(in.avg_cost, in.tp1_pct, in.market, in.symbol, false);
        tp2_price = scale_up_pct(in.avg_cost, in.tp2_pct, in.market, in.symbol, false);
    }
    if (in.trailing_high_price.is_positive()) {
        trail_trigger = scale_down_pct(in.trailing_high_price, in.trailing_stop_pct, in.market, in.symbol, true);
    }
    const auto simple_status = [](const TakeProfitTierState* old) {
        return (old != nullptr && (old->status == TS::Filled || active_lock(old->status))) ? old->status : TS::Waiting;
    };
    std::vector<TakeProfitTierState> tiers;
    tiers.reserve(3);
    TakeProfitTierState t1 = carry_common(old1, 1);
    t1.label = "第 1 階停利 (+" + fmt_g(in.tp1_pct) + "%)";
    t1.target_profit_pct = in.tp1_pct;
    t1.sell_ratio_pct = Ratio::from_raw(3'330'000'000);  // 33.3
    t1.planned_shares = q1;
    t1.target_price = tp1_price;
    t1.status = simple_status(old1);
    tiers.push_back(std::move(t1));

    TakeProfitTierState t2 = carry_common(old2, 2);
    t2.label = "第 2 階停利 (+" + fmt_g(in.tp2_pct) + "%)";
    t2.target_profit_pct = in.tp2_pct;
    t2.sell_ratio_pct = Ratio::from_raw(3'330'000'000);
    t2.planned_shares = q2;
    t2.target_price = tp2_price;
    t2.status = simple_status(old2);
    tiers.push_back(std::move(t2));

    // Tier 3 (trailing stop): a single `exiting` state while the protective exit is in progress (Wave 2 A2)
    const Shares t3_rem = max_shares(q3 - f3, Shares{});
    const bool exit_active = old3 != nullptr && old3->exit_active && t3_rem.is_positive() && total.is_positive();
    TS t3_status = TS::Waiting;
    if (old3 != nullptr && active_lock(old3->status)) {
        t3_status = old3->status;
    } else if (exit_active) {
        t3_status = TS::Exiting;
    } else if (old3 != nullptr && old3->status == TS::Filled) {
        // P1-11: unsold shares re-arm the trailing tier instead of staying `filled` unprotected
        t3_status = (t3_rem.is_positive() && total.is_positive()) ? (in.trailing_armed ? TS::Armed : TS::Waiting) : TS::Filled;
    } else if (in.trailing_armed && t3_rem.is_positive()) {
        t3_status = TS::Armed;
    }
    TakeProfitTierState t3 = carry_common(old3, 3);
    if (old3 != nullptr && exit_active && !active_lock(old3->status)) {
        t3.staged_order_id = old3->staged_order_id;
        t3.staged_at = old3->staged_at;
    }
    t3.label = "第 3 階移動停利 (高點回跌 -" + fmt_g(in.trailing_stop_pct) + "%)";
    t3.trailing_drop_pct = in.trailing_stop_pct;
    t3.sell_ratio_pct = Ratio::from_raw(3'340'000'000);  // 33.4
    t3.planned_shares = q3;
    t3.target_price = trail_trigger;
    if (old3 != nullptr) {
        t3.reprice_attempts = old3->reprice_attempts;
        t3.reprice_anchor_price = old3->reprice_anchor_price;
        t3.pending_reprice = old3->pending_reprice;
        t3.reprice_et_date = old3->reprice_et_date;
        t3.reprice_cooldown_until = old3->reprice_cooldown_until;
    }
    t3.exit_active = exit_active;
    t3.status = t3_status;
    tiers.push_back(std::move(t3));
    return tiers;
}

ProfitSkim compute_profit_skim(Shares shares_sold, Px avg_cost, Px sell_price, Ratio skim_ratio_pct, Ratio fee_rate,
                               std::optional<Money> total_fee_override, std::optional<Money> gross_proceeds_override) {
    ProfitSkim s;
    s.gross_proceeds = gross_proceeds_override ? r2(*gross_proceeds_override) : notional_2dp(sell_price, shares_sold);
    s.fee = total_fee_override ? r2(*total_fee_override) : mul_frac_2dp(s.gross_proceeds, fee_rate.raw(), Ratio::kScale);
    s.net_proceeds = r2(s.gross_proceeds - s.fee);
    s.cost_basis = notional_2dp(avg_cost, shares_sold);
    s.realized_profit = r2(s.net_proceeds - s.cost_basis);
    if (s.realized_profit.is_positive()) {
        s.profit_skimmed = pct_of_2dp(s.realized_profit, skim_ratio_pct);
        s.profit_compounded = r2(s.realized_profit - s.profit_skimmed);
        s.principal_returned = s.cost_basis;
    } else {
        s.principal_returned = s.net_proceeds;
    }
    return s;
}

Preview estimate_preview(const PreviewInput& in) {
    Preview p;
    p.tranches = compute_tranche_plan(in.plan);
    Money deployed;
    for (const auto& t : p.tranches) {
        p.total_planned_shares = p.total_planned_shares + t.planned_shares;
        deployed += core::notional(t.trigger_price, t.planned_shares);
    }
    p.total_deployed = r2(deployed);
    p.total_estimated_fee = mul_frac_2dp(p.total_deployed, in.plan.fee_rate.raw(), Ratio::kScale);
    p.leftover_cash = r2(max_money(in.plan.budget - p.total_deployed - p.total_estimated_fee, Money{}));
    p.blended_avg_cost_all_filled =
        p.total_planned_shares.is_positive() ? per_share_2dp(p.total_deployed, p.total_planned_shares.count()) : Px{};
    const Shares t1_shares = p.tranches.empty() ? Shares{} : p.tranches.front().planned_shares;
    const Px t1_price = p.tranches.empty() ? in.plan.current_price : p.tranches.front().trigger_price;
    TpTierInput tp{t1_shares, t1_price, in.tp1_pct, in.tp2_pct, in.trailing_stop_pct, Px{}, false, nullptr,
                   in.plan.market, in.plan.symbol};
    p.tp_preview_after_t1 = compute_tp_tiers(tp);
    tp.total_shares = p.total_planned_shares;
    tp.avg_cost = p.blended_avg_cost_all_filled;
    p.tp_preview_all_filled = compute_tp_tiers(tp);
    const bool deep_dip = in.plan.anchor_mode == storage::AnchorMode::DeepDip;
    const std::size_t n_cand = deep_dip ? std::min<std::size_t>(1, p.tranches.size()) : p.tranches.size();
    Shares imm_shares;
    for (std::size_t i = 0; i < n_cand; ++i) {
        const auto& t = p.tranches[i];
        if (t.planned_shares.is_positive() && in.plan.current_price <= t.trigger_price) {
            p.immediate_tranches.push_back(t.index);
            imm_shares = imm_shares + t.planned_shares;
        }
    }
    p.immediate_cost = mul_frac_2dp(core::notional(in.plan.current_price, imm_shares),
                                    core::checked_add(Ratio::kScale, in.plan.fee_rate.raw()), Ratio::kScale);
    p.untradable_reason = tranche_plan_untradable_reason(p.tranches, in.plan.anchor_mode);
    p.current_price = r2(in.plan.current_price);
    p.reference_high = r2(core::max_of(in.plan.reference_high, in.plan.current_price));
    return p;
}

}  // namespace gt::engine::calc
