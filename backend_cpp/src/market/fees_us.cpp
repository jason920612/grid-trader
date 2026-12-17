// GridTrader route C - US fees (see fees_us.hpp).  Exact integer arithmetic.
#include "market/fees_us.hpp"

namespace gt::market {
namespace {

using core::I128;
using core::Money;
using core::Ratio;
using core::Round;

constexpr std::int64_t kE10 = 10'000'000'000LL;  // Money(1e-4) * pct(1e-8) / 100 -> 1e-14 = Money * 1e-10

Money round2(Money m) { return core::round_to(m, 2, Round::HalfEven); }

I128 mul(std::int64_t a, std::int64_t b) {
    I128 r;
    if (!I128::mul(I128::from_i64(a), I128::from_i64(b), r)) core::throw_fixed_overflow("us fee product");
    return r;
}

I128 add(I128 a, I128 b) {
    I128 r;
    if (!I128::add(a, b, r)) core::throw_fixed_overflow("us fee sum");
    return r;
}

// f"{x:,.0f}" (round half even to whole dollars, thousands separators)
std::string dollars0(Money m) { return core::format_grouped(core::div_round_or_throw(m.raw(), Money::kScale, Round::HalfEven)); }

std::string pct_g(Ratio r) { return core::format_python_g(r.raw(), Ratio::kDecimals); }

}  // namespace

UsFeeBreakdown compute_us_order_fees(core::Action action, core::Shares quantity, core::Px unit_price,
                                     const UsFeeParams& p) {
    UsFeeBreakdown out;
    out.action = action;
    const std::int64_t qty = quantity.count() < 0 ? 0 : quantity.count();
    out.quantity = core::Shares::of(qty);
    const core::Px price = core::max_of(unit_price, core::Px{});
    out.unit_price = core::round_to(price, 2, Round::HalfEven);
    const Money gross = p.gross_override ? round2(core::max_of(*p.gross_override, Money{}))
                                         : round2(core::notional(price, out.quantity));
    const Money used_before = core::max_of(p.monthly_used_before, Money{});
    const Money cap = core::max_of(p.monthly_cap, Money{});
    const Money used_after = round2(used_before + gross);
    out.monthly_used_before = core::Usd{round2(used_before)};
    out.monthly_cap = core::Usd{round2(cap)};
    if (!gross.is_positive() || qty <= 0) {
        out.applied_fee_rate_pct = p.promo_fee_rate_pct;
        out.monthly_used_after = core::Usd{round2(used_before)};
        return out;
    }
    out.gross = core::Usd{gross};
    out.monthly_used_after = core::Usd{used_after};
    const Money promo_remaining = core::max_of(cap - used_before, Money{});
    const Money promo_notional = core::min_of(gross, promo_remaining);
    const Money overflow = core::max_of(gross - promo_notional, Money{});
    out.is_overflow_rate = overflow.is_positive();
    out.overflow_notional = core::Usd{overflow};
    // raw commission in 1e-14 dollars
    I128 raw = add(mul(promo_notional.raw(), p.promo_fee_rate_pct.raw()), mul(overflow.raw(), p.overflow_fee_rate_pct.raw()));
    if (out.is_overflow_rate && p.overflow_min_fee.is_positive()) {
        const I128 min_fee = mul(p.overflow_min_fee.raw(), kE10);
        if (raw < min_fee) raw = min_fee;
    }
    const I128 one_cent = mul(100, kE10);
    if (raw < one_cent) raw = one_cent;
    // round(max(raw, 0.01), 2) in one step (1e-14 -> cents), never double rounding
    const auto commission_cents = core::narrow(raw, kE10 * 100, Round::HalfEven);
    if (!commission_cents) core::throw_fixed_overflow("us commission");
    const Money commission_exact = Money::from_raw(core::checked_mul(*commission_cents, 100));
    out.commission = core::Usd{commission_exact};
    const std::int64_t rate_e4 =
        core::mul_div_or_throw(commission_exact.raw(), 1'000'000, gross.raw(), Round::HalfEven);
    out.applied_fee_rate_pct = Ratio::from_raw(core::checked_mul(rate_e4, 10'000));
    if (action == core::Action::Sell) {
        // ceil(qty * taf * 100) cents: qty * taf(1e-8 $) * 100 / 1e8 = qty * taf / 1e6 cents
        const auto taf_cents = core::mul_div(qty, p.taf_per_share.raw(), 1'000'000, Round::Ceil);
        if (!taf_cents) core::throw_fixed_overflow("taf");
        const Money raw_taf = Money::from_raw(core::checked_mul(*taf_cents, 100));
        out.taf_fee = core::Usd{round2(core::min_of(raw_taf, p.taf_max))};
        // gross(1e-4) * rate(1e-8) / 1e6 -> 1e-18 dollars; round to cents (1e-2) in one step
        const auto sec_cents = core::narrow(mul(gross.raw(), p.sec_rate_per_million.raw()), 10'000'000'000'000'000LL,
                                            Round::HalfEven);
        if (!sec_cents) core::throw_fixed_overflow("sec fee");
        out.sec_fee = core::Usd{Money::from_raw(core::checked_mul(*sec_cents, 100))};
    }
    const Money total = round2(out.commission.money() + out.taf_fee.money() + out.sec_fee.money());
    out.total_fees = core::Usd{total};
    if (action == core::Action::Buy) {
        out.net_settlement = core::Usd{round2(gross + total)};
        out.cash_delta = core::Usd{-out.net_settlement.money()};
    } else {
        out.net_settlement = core::Usd{round2(gross - total)};
        out.cash_delta = out.net_settlement;
    }
    if (out.is_overflow_rate) {
        out.warning = "此筆將使本月累計交易額達 $" + dollars0(used_after) + "，超出 " + pct_g(p.promo_fee_rate_pct) +
                      "% 優惠費率月額度上限 $" + dollars0(cap) + "！超出額度 $" + dollars0(overflow) +
                      " 已改以牌告上限 " + pct_g(p.overflow_fee_rate_pct) + "% 試算（實際依券商約定費率為準）。";
    } else if (cap.is_positive() && core::checked_mul(used_after.raw(), 10) >= core::checked_mul(cap.raw(), 8)) {
        // round((used_after / cap) * 100, 1) printed like a Python float ("85.0")
        const std::int64_t pct_e1 = core::mul_div_or_throw(used_after.raw(), 1'000, cap.raw(), Round::HalfEven);
        const std::string pct = std::to_string(pct_e1 / 10) + "." + std::to_string(pct_e1 % 10);
        out.warning = "成交後本月交易額將達優惠上限 " + pct + "%（$" + dollars0(used_after) + " / $" + dollars0(cap) + "）。";
    }
    return out;
}

}  // namespace gt::market
