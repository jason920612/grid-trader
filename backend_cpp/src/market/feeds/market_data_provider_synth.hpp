// GridTrader route C - bit-exact Python-float parity for the offline market data (backend/brokers/paper.py
// _fallback_quote, _apply_override_to_quote, set_override, _synthetic_kbars).
//
// Python computes these values with CPython floats (IEEE-754 binary64) and libm sin / cos, then round(x, 2).  To
// reproduce the 2-decimal outputs exactly WITHOUT any binary floating point in C++, Binary64 emulates binary64 in
// pure integer code: every + - * / is computed exactly and rounded to nearest-even exactly like the hardware, decimal
// literals / prices are converted to the nearest binary64 (= Python's float("0.42")), round_cents() is CPython's
// round(x, 2) (half-even on the exact binary value), to_int_trunc() is int(x).
// sin_of / cos_of are correctly rounded: Payne-Hanek reduction with a 256-bit 2/pi, then Taylor series in 124-bit
// fixed point.  CPython's Windows libm (UCRT) is not always correctly rounded (~3 % of results differ by 1 ulp) and
// its pow(x, 2.0) is off by 1 ulp for ~0.05 % of inputs (Python's (i / n) ** 2 is emulated as q * q); a 1-ulp
// difference can only change a 2-decimal output on a ~1e-13-wide band around a half-cent tie (never observed: 0 of
// 1.3 M bars over ~1000 random symbols x 7 lengths in the M4-C2 sweep; tests/golden/synth_kbars.json is bit-exact).
#pragma once

#include "core/fixed.hpp"
#include "market/feeds/feed_types.hpp"

#include <compare>
#include <cstdint>
#include <vector>

namespace gt::feeds::pyfloat {

// A finite binary64 value (-1)^neg * mant * 2^exp, mant in [2^52, 2^53) (or 0, always +0).  No NaN / infinity /
// subnormal results (never reached by the market-data formulas; bits() throws std::domain_error outside the normal
// range).
class Binary64 {
public:
    constexpr Binary64() noexcept = default;
    [[nodiscard]] static Binary64 from_int(std::int64_t v);
    // Nearest binary64 to num / den (den != 0): Python float("<decimal>") for a decimal literal.
    [[nodiscard]] static Binary64 from_ratio(std::int64_t num, std::int64_t den);
    [[nodiscard]] static Binary64 from_px(core::Px p) { return from_ratio(p.raw(), core::Px::kScale); }
    [[nodiscard]] static Binary64 from_cents(std::int64_t cents) { return from_ratio(cents, 100); }
    [[nodiscard]] static Binary64 from_bits(std::uint64_t bits);
    [[nodiscard]] std::uint64_t bits() const;

    [[nodiscard]] bool is_zero() const noexcept { return mant_ == 0; }
    [[nodiscard]] bool is_negative() const noexcept { return neg_; }
    [[nodiscard]] Binary64 abs() const noexcept {
        Binary64 r = *this;
        r.neg_ = false;
        return r;
    }
    [[nodiscard]] Binary64 negated() const noexcept {
        Binary64 r = *this;
        r.neg_ = !is_zero() && !neg_;
        return r;
    }
    // Python round(x, d) * 10^d as an exact integer (half-even on the exact binary value), 0 <= d <= 8; d = 0 is
    // Python round(x) (an int).
    [[nodiscard]] std::int64_t round_scaled(int decimals) const;
    // Python round(x, 2) as an exact number of cents.
    [[nodiscard]] std::int64_t round_cents() const { return round_scaled(2); }
    // The nearest binary64 to a fixed-point decimal (Px / Money / Ratio): Python float(<its decimal text>).
    template <class D>
    [[nodiscard]] static Binary64 from_decimal(D d) {
        return from_ratio(d.raw(), D::kScale);
    }
    // Python int(x) (truncation toward zero).
    [[nodiscard]] std::int64_t to_int_trunc() const;

    friend Binary64 operator+(Binary64 a, Binary64 b);
    friend Binary64 operator-(Binary64 a, Binary64 b) { return a + b.negated(); }
    friend Binary64 operator*(Binary64 a, Binary64 b);
    friend Binary64 operator/(Binary64 a, Binary64 b);  // throws std::domain_error on division by zero
    friend bool operator==(Binary64, Binary64) noexcept = default;
    friend std::strong_ordering operator<=>(Binary64 a, Binary64 b) noexcept;

    // Internal: round (-1)^neg * mag * 2^exp (+ a nonzero tail below mag's last bit when `sticky`) to nearest-even.
    static Binary64 pack(bool neg, std::uint64_t mag_hi, std::uint64_t mag_lo, int exp, bool sticky);
    [[nodiscard]] std::uint64_t mantissa() const noexcept { return mant_; }
    [[nodiscard]] int exponent() const noexcept { return exp_; }

private:
    bool neg_{false};
    std::uint64_t mant_{0};
    int exp_{0};
};

// Python max(a, b) / min(a, b) (the first argument wins ties).
inline Binary64 py_max(Binary64 a, Binary64 b) noexcept { return b > a ? b : a; }
inline Binary64 py_min(Binary64 a, Binary64 b) noexcept { return b < a ? b : a; }

// Correctly rounded sin / cos of a binary64 argument (std::domain_error for |x| >= 2^170).
Binary64 sin_of(Binary64 x);
Binary64 cos_of(Binary64 x);
// Correctly rounded square root (IEEE sqrt = Python math.sqrt); std::domain_error for x < 0.
Binary64 sqrt_of(Binary64 x);

// Python round(x, 2) of a Px seen as a float (the binary64 nearest to the decimal), as a Px.
core::Px py_round2(core::Px p);
// Python round(((a - b) / b) * 100.0, 2) of two float prices as a percent Ratio (0 when b <= 0).
core::Ratio py_pct_change(core::Px a, core::Px b);
// A Px holding an exact number of cents.
core::Px cents_px(std::int64_t cents);

}  // namespace gt::feeds::pyfloat
