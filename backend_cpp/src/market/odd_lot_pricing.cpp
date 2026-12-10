// GridTrader route C - odd-lot pricing (see odd_lot_pricing.hpp).  Exact arithmetic in 1e-14 price units.
#include "market/odd_lot_pricing.hpp"

#include "market/tick_size.hpp"

namespace gt::market {
namespace {

using core::I128;
using core::Px;
using core::Round;

constexpr std::int64_t kE10 = 10'000'000'000LL;  // Px(1e-4) -> 1e-14

I128 scaled(Px p) {
    I128 r;
    if (!I128::mul(I128::from_i64(p.raw()), I128::from_i64(kE10), r)) core::throw_fixed_overflow("odd lot scale");
    return r;
}

I128 times(Px p, std::int64_t factor_e10) {
    I128 r;
    if (!I128::mul(I128::from_i64(p.raw()), I128::from_i64(factor_e10), r)) core::throw_fixed_overflow("odd lot product");
    return r;
}

const I128& max_i(const I128& a, const I128& b) { return a < b ? b : a; }
const I128& min_i(const I128& a, const I128& b) { return b < a ? b : a; }

bool positive(const std::optional<Px>& p) { return p.has_value() && p->is_positive(); }

// red-team P1-3: an age is usable only when known, NON-NEGATIVE and within the limit.  A negative age (clock skew,
// a naive timestamp read in the wrong zone, a future-dated print) is invalid: the book / print is treated as stale.
bool fresh(const std::optional<std::int64_t>& age_ms, std::int64_t max_ms) {
    return age_ms.has_value() && *age_ms >= 0 && *age_ms <= max_ms;
}

// Unrounded odd_lot_limit_price in 1e-14 units.
I128 raw_limit(core::Action action, Px intended, Px common_ref, const std::optional<OddLotQuote>& odd,
               const OddLotParams& params) {
    const I128 intended_s = scaled(intended);
    if (!odd || !common_ref.is_positive() || !intended.is_positive()) return intended_s;
    if (params.require_marketable) {
        if (action == core::Action::Buy && intended < common_ref) return intended_s;
        if (action == core::Action::Sell && intended > common_ref) return intended_s;
    }
    const bool book_ok = fresh(odd->book_age_ms, params.max_book_age_ms);
    const bool trade_ok = fresh(odd->trade_age_ms, params.max_book_age_ms);
    if (action == core::Action::Buy) {
        std::optional<Px> ref;
        if (book_ok && positive(odd->ask1)) ref = odd->ask1;
        else if (trade_ok && positive(odd->last)) ref = odd->last;
        if (!ref) return intended_s;
        const std::int64_t pct = params.max_buy_premium_pct.is_negative() ? 0 : params.max_buy_premium_pct.raw();
        const I128 cap = max_i(intended_s, times(common_ref, kE10 + pct));  // 1 + pct/100 in 1e-10 units (pct 1e-8 / 100)
        const I128 lifted = max_i(intended_s, scaled(*ref));
        return min_i(lifted, cap);
    }
    if (!(book_ok && positive(odd->bid1))) return intended_s;
    const I128 floor = min_i(intended_s, times(common_ref, params.sell_floor_ratio.raw() * 100));
    return max_i(min_i(intended_s, scaled(*odd->bid1)), floor);
}

}  // namespace

std::string odd_lot_limit_price_exact(core::Action action, Px intended, Px common_ref,
                                      const std::optional<OddLotQuote>& odd, const OddLotParams& params) {
    const I128 r = raw_limit(action, intended, common_ref, odd, params);
    std::string digits = r.to_string();
    const bool negative = !digits.empty() && digits[0] == '-';
    if (negative) digits.erase(0, 1);
    if (digits.size() <= 14) digits.insert(0, 15 - digits.size(), '0');
    std::string out = digits.substr(0, digits.size() - 14);
    std::string frac = digits.substr(digits.size() - 14);
    while (!frac.empty() && frac.back() == '0') frac.pop_back();
    if (!frac.empty()) out += "." + frac;
    return negative ? "-" + out : out;
}

Px tw_odd_lot_adjusted_limit(core::Action action, Px intended, Px common_ref, const std::optional<OddLotQuote>& odd,
                             std::string_view symbol, std::optional<Px> limit_down, std::optional<Px> limit_up,
                             const OddLotParams& params) {
    const I128 raw = raw_limit(action, intended, common_ref, odd, params);
    I128 diff;
    if (!I128::sub(raw, scaled(intended), diff)) core::throw_fixed_overflow("odd lot diff");
    const I128 eps = I128::from_i64(100'000);  // 1e-9 in 1e-14 units
    I128 neg_eps;
    (void)I128::sub(I128{}, eps, neg_eps);
    if (diff < eps && neg_eps < diff) return intended;  // abs(raw - intended) < 1e-9
    // round_tw_price quantises the float to 6 decimals first; a directed 1e-4 rounding then preserves the
    // up / down tick snap exactly (ticks are multiples of 1e-4).
    const auto six = core::narrow(raw, 100'000'000, Round::HalfEven);
    if (!six) core::throw_fixed_overflow("odd lot quantise");
    const Round dir = action == core::Action::Buy ? Round::Ceil : Round::Floor;
    const Px raw_px = Px::from_raw(core::div_round_or_throw(*six, 100, dir));
    TwRoundOptions opts;
    opts.limit_down = limit_down;
    opts.limit_up = limit_up;
    opts.clamp_action = action;
    return round_tw_price(raw_px, symbol, dir, opts);
}

}  // namespace gt::market
