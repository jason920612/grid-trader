// GridTrader route C - integer-only binary64 emulation, correctly rounded sin / cos and the exact port of Python
// MarketDataProvider._synthetic_kbars (paper.py PP:1325).  See market_data_provider_synth.hpp.
#include "market/feeds/market_data_provider_synth.hpp"

#include "core/civil_time.hpp"
#include "core/crypto.hpp"
#include "core/int128.hpp"
#include "market/feeds/market_data_provider.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <utility>

namespace gt::feeds {
namespace pyfloat {
namespace {

using core::wide::U128;
using u64 = std::uint64_t;

int bit_len(U128 v) noexcept {
    return v.hi != 0 ? 64 + static_cast<int>(std::bit_width(v.hi)) : static_cast<int>(std::bit_width(v.lo));
}

U128 shr(U128 v, int n) noexcept {
    if (n <= 0) return v;
    if (n >= 128) return U128{};
    if (n >= 64) return U128{0, v.hi >> (n - 64)};
    return U128{v.hi >> n, (v.lo >> n) | (v.hi << (64 - n))};
}

U128 shl(U128 v, int n) noexcept {
    if (n <= 0) return v;
    if (n >= 128) return U128{};
    if (n >= 64) return U128{v.lo << (n - 64), 0};
    return U128{(v.hi << n) | (v.lo >> (64 - n)), v.lo << n};
}

// Any of the n lowest bits set.
bool any_low_bits(U128 v, int n) noexcept {
    if (n <= 0) return false;
    if (n >= 128) return v.hi != 0 || v.lo != 0;
    if (n >= 64) return v.lo != 0 || (n > 64 && (v.hi & ((u64{1} << (n - 64)) - 1U)) != 0);
    return (v.lo & ((u64{1} << n) - 1U)) != 0;
}

bool bit_at(U128 v, int n) noexcept {
    if (n < 0 || n >= 128) return false;
    return n < 64 ? ((v.lo >> n) & 1U) != 0 : ((v.hi >> (n - 64)) & 1U) != 0;
}

U128 plus(U128 a, U128 b) noexcept {
    U128 out{};
    (void)core::wide::add(a, b, out);
    return out;
}

U128 div_small(U128 v, u64 d) noexcept {
    U128 q{};
    u64 r = 0;
    core::wide::divmod(v, d, q, r);
    return q;
}

// ------------------------------------------------------------------------------------------- fixed-point trig
// floor(2/pi * 2^256), little-endian 64-bit limbs.
constexpr std::array<u64, 4> kTwoOverPi{0xFE5163ABDEBBC561ULL, 0xDB6295993C439041ULL, 0xFC2757D1F534DDC0ULL,
                                        0xA2F9836E4E441529ULL};
constexpr int kFrac = 124;                                              // series fixed point: 2^-124 units
constexpr U128 kHalfPi{0x1921FB54442D1846ULL, 0x9898CC51701B839AULL};  // floor(pi/2 * 2^124)
constexpr U128 kOne{u64{1} << 60, 0};                                   // 1.0 * 2^124

// 128 bits [pos, pos + 128) of a little-endian limb array (zero beyond its end), pos >= 0.
template <std::size_t N>
U128 window(const std::array<u64, N>& limbs, int pos) noexcept {
    const auto word = [&](int p) -> u64 {
        const auto idx = static_cast<std::size_t>(p / 64);
        const int off = p % 64;
        const u64 lo = idx < N ? limbs[idx] : 0;
        const u64 hi = idx + 1 < N ? limbs[idx + 1] : 0;
        return off == 0 ? lo : (lo >> off) | (hi << (64 - off));
    };
    return U128{word(pos + 64), word(pos)};
}

std::array<u64, 4> mul_full(U128 a, U128 b) noexcept {
    std::array<u64, 4> out{};
    const std::array<u64, 2> av{a.lo, a.hi};
    const std::array<u64, 2> bv{b.lo, b.hi};
    for (std::size_t i = 0; i < 2; ++i) {
        u64 carry = 0;
        for (std::size_t j = 0; j < 2; ++j) {
            U128 t = core::wide::mul_64x64(av[i], bv[j]);
            t = plus(t, U128{0, out[i + j]});
            t = plus(t, U128{0, carry});
            out[i + j] = t.lo;
            carry = t.hi;
        }
        out[i + 2] = carry;
    }
    return out;
}

U128 mul_shift(U128 a, U128 b, int shift) noexcept { return window(mul_full(a, b), shift); }

struct Reduced {
    U128 r;  // |reduced argument| in 2^-124 units, <= pi/4
    bool r_neg{false};
    unsigned quadrant{0};
};

// Payne-Hanek: |x| * 2/pi = k + f (f in [-1/2, 1/2)), r = f * pi/2, quadrant = k mod 4.
Reduced reduce(u64 mant, int exp) noexcept {
    std::array<u64, 5> p{};
    u64 carry = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        U128 t = core::wide::mul_64x64(kTwoOverPi[i], mant);
        t = plus(t, U128{0, carry});
        p[i] = t.lo;
        carry = t.hi;
    }
    p[4] = carry;
    const int frac_bits = 256 - exp;  // |x| * 2/pi = p * 2^-frac_bits; callers guarantee 136 <= frac_bits <= 336
    U128 f = window(p, frac_bits - 128);
    Reduced out;
    out.quadrant = static_cast<unsigned>(window(p, frac_bits).lo & 3U);
    if ((f.hi >> 63) != 0) {
        out.quadrant = (out.quadrant + 1U) & 3U;
        f = plus(U128{~f.hi, ~f.lo}, U128{0, 1});  // 1 - f
        out.r_neg = true;
    }
    out.r = mul_shift(f, kHalfPi, 128);
    return out;
}

U128 sin_series(U128 r) noexcept {
    const U128 r2 = mul_shift(r, r, kFrac);
    U128 term = r, pos = r, neg{};
    for (u64 n = 1;; ++n) {
        term = div_small(mul_shift(term, r2, kFrac), (2 * n) * (2 * n + 1));
        if (term.hi == 0 && term.lo == 0) break;
        if ((n & 1U) != 0) neg = plus(neg, term);
        else pos = plus(pos, term);
    }
    return core::wide::sub(pos, neg);
}

U128 cos_series(U128 r) noexcept {
    const U128 r2 = mul_shift(r, r, kFrac);
    U128 term = kOne, pos = kOne, neg{};
    for (u64 n = 1;; ++n) {
        term = div_small(mul_shift(term, r2, kFrac), (2 * n - 1) * (2 * n));
        if (term.hi == 0 && term.lo == 0) break;
        if ((n & 1U) != 0) neg = plus(neg, term);
        else pos = plus(pos, term);
    }
    return core::wide::sub(pos, neg);
}

Binary64 trig(Binary64 x, bool want_sin) {
    if (x.is_zero()) return want_sin ? Binary64{} : Binary64::from_int(1);
    if (x.exponent() < -80) return want_sin ? x : Binary64::from_int(1);  // |x| < 2^-27: rounds to x / 1
    if (x.exponent() > 116) throw std::domain_error("sin / cos argument out of the supported range");
    const Reduced red = reduce(x.mantissa(), x.exponent());
    // quadrant q: sin = (s, c, -s, -c)[q], cos = (c, -s, -c, s)[q] with s = sin r, c = cos r
    const unsigned q = red.quadrant;
    const bool use_cos = want_sin ? (q & 1U) != 0 : (q & 1U) == 0;
    bool neg = want_sin ? q >= 2U : (q == 1U || q == 2U);
    if (!use_cos && red.r_neg) neg = !neg;           // sin r is odd
    if (want_sin && x.is_negative()) neg = !neg;     // sin(-x) = -sin x; cos is even
    const U128 v = use_cos ? cos_series(red.r) : sin_series(red.r);
    return Binary64::pack(neg, v.hi, v.lo, -kFrac, true);  // the true value is irrational: sticky tail
}

}  // namespace

// ------------------------------------------------------------------------------------------------ Binary64
Binary64 Binary64::pack(bool neg, std::uint64_t mag_hi, std::uint64_t mag_lo, int exp, bool sticky) {
    const U128 mag{mag_hi, mag_lo};
    Binary64 r;
    if (mag_hi == 0 && mag_lo == 0) return r;
    const int len = bit_len(mag);
    if (len <= 53) {
        r.mant_ = shl(mag, 53 - len).lo;
        r.exp_ = exp - (53 - len);
    } else {
        int s = len - 53;
        u64 q = shr(mag, s).lo;
        const bool half = bit_at(mag, s - 1);
        const bool rest = sticky || any_low_bits(mag, s - 1);
        if (half && (rest || (q & 1U) != 0)) ++q;
        if (q == (u64{1} << 53)) {
            q >>= 1;
            ++s;
        }
        r.mant_ = q;
        r.exp_ = exp + s;
    }
    r.neg_ = neg;
    return r;
}

Binary64 Binary64::from_int(std::int64_t v) {
    const bool neg = v < 0;
    const u64 mag = neg ? ~static_cast<u64>(v) + 1U : static_cast<u64>(v);
    return pack(neg, 0, mag, 0, false);
}

Binary64 Binary64::from_ratio(std::int64_t num, std::int64_t den) {
    if (den == 0) throw std::domain_error("Binary64::from_ratio: zero denominator");
    const bool neg = (num < 0) != (den < 0);
    const u64 n = num < 0 ? ~static_cast<u64>(num) + 1U : static_cast<u64>(num);
    const u64 d = den < 0 ? ~static_cast<u64>(den) + 1U : static_cast<u64>(den);
    if (n == 0) return Binary64{};
    const int shift = 127 - static_cast<int>(std::bit_width(n));
    U128 q{};
    u64 rem = 0;
    core::wide::divmod(shl(U128{0, n}, shift), d, q, rem);
    return pack(neg, q.hi, q.lo, -shift, rem != 0);
}

Binary64 Binary64::from_bits(std::uint64_t bits) {
    const bool neg = (bits >> 63) != 0;
    const auto biased = static_cast<int>((bits >> 52) & 0x7FFU);
    const u64 frac = bits & ((u64{1} << 52) - 1U);
    if (biased == 0x7FF) throw std::domain_error("Binary64::from_bits: NaN / infinity");
    if (biased == 0) return frac == 0 ? Binary64{} : pack(neg, 0, frac, -1074, false);
    Binary64 r;
    r.neg_ = neg;
    r.mant_ = frac | (u64{1} << 52);
    r.exp_ = biased - 1075;
    return r;
}

std::uint64_t Binary64::bits() const {
    if (is_zero()) return 0;
    const int biased = exp_ + 1075;
    if (biased < 1 || biased > 2046) throw std::domain_error("Binary64::bits: outside the normal binary64 range");
    return (neg_ ? u64{1} << 63 : 0) | (static_cast<u64>(biased) << 52) | (mant_ & ((u64{1} << 52) - 1U));
}

std::int64_t Binary64::round_scaled(int decimals) const {
    if (decimals < 0 || decimals > 8) throw std::domain_error("Binary64::round_scaled: 0..8 decimals");
    if (is_zero()) return 0;
    const U128 n = core::wide::mul_64x64(mant_, static_cast<u64>(core::pow10(decimals)));
    U128 q{};
    if (exp_ >= 0) {
        if (exp_ > 8) throw std::domain_error("Binary64::round_cents: value too large");
        q = shl(n, exp_);
    } else {
        const int s = -exp_;
        q = shr(n, s);
        const bool half = bit_at(n, s - 1);
        if (half && (any_low_bits(n, s - 1) || (q.lo & 1U) != 0)) q = plus(q, U128{0, 1});
    }
    if (q.hi != 0 || q.lo > static_cast<u64>(INT64_MAX)) throw std::domain_error("Binary64::round_cents: overflow");
    const auto v = static_cast<std::int64_t>(q.lo);
    return neg_ ? -v : v;
}

std::int64_t Binary64::to_int_trunc() const {
    if (is_zero()) return 0;
    if (exp_ > 10) throw std::domain_error("Binary64::to_int_trunc: value too large");
    const U128 q = exp_ >= 0 ? shl(U128{0, mant_}, exp_) : shr(U128{0, mant_}, -exp_);
    const auto v = static_cast<std::int64_t>(q.lo);
    return neg_ ? -v : v;
}

Binary64 operator+(Binary64 a, Binary64 b) {
    if (a.is_zero()) return b;
    if (b.is_zero()) return a;
    if (a.exp_ < b.exp_ || (a.exp_ == b.exp_ && a.mant_ < b.mant_)) std::swap(a, b);  // |a| >= |b|
    const U128 big{a.mant_, 0};
    const U128 full{b.mant_, 0};
    const int d = a.exp_ - b.exp_;
    const U128 small = shr(full, d);
    const bool sticky = any_low_bits(full, std::min(d, 128));
    U128 sum{};
    if (a.neg_ == b.neg_) {
        sum = plus(big, small);
    } else {
        sum = core::wide::sub(big, small);
        if (sticky) sum = core::wide::sub(sum, U128{0, 1});
        if (sum.hi == 0 && sum.lo == 0 && !sticky) return Binary64{};
    }
    return Binary64::pack(a.neg_, sum.hi, sum.lo, a.exp_ - 64, sticky);
}

Binary64 operator*(Binary64 a, Binary64 b) {
    if (a.is_zero() || b.is_zero()) return Binary64{};
    const U128 p = core::wide::mul_64x64(a.mant_, b.mant_);
    return Binary64::pack(a.neg_ != b.neg_, p.hi, p.lo, a.exp_ + b.exp_, false);
}

Binary64 operator/(Binary64 a, Binary64 b) {
    if (b.is_zero()) throw std::domain_error("Binary64: division by zero");
    if (a.is_zero()) return Binary64{};
    U128 q{};
    u64 rem = 0;
    core::wide::divmod(U128{a.mant_, 0}, b.mant_, q, rem);
    return Binary64::pack(a.neg_ != b.neg_, q.hi, q.lo, a.exp_ - 64 - b.exp_, rem != 0);
}

std::strong_ordering operator<=>(Binary64 a, Binary64 b) noexcept {
    const int sa = a.is_zero() ? 0 : (a.neg_ ? -1 : 1);
    const int sb = b.is_zero() ? 0 : (b.neg_ ? -1 : 1);
    if (sa != sb) return sa <=> sb;
    if (sa == 0) return std::strong_ordering::equal;
    const std::strong_ordering mag = a.exp_ != b.exp_ ? a.exp_ <=> b.exp_ : a.mant_ <=> b.mant_;
    return sa > 0 ? mag : 0 <=> mag;
}

Binary64 sqrt_of(Binary64 x) {
    if (x.is_zero()) return Binary64{};
    if (x.is_negative()) throw std::domain_error("sqrt_of: negative argument");
    // x = m * 2^e; make e even, then scale m by 2^(2k) so the integer root has >= 62 bits: sqrt(x) = isqrt(M) * 2^(e'/2)
    U128 m{0, x.mantissa()};
    int e = x.exponent();
    if ((e & 1) != 0) {
        m = shl(m, 1);
        --e;
    }
    const int k = (126 - bit_len(m)) / 2;
    m = shl(m, 2 * k);
    e -= 2 * k;
    // bit-by-bit integer square root of a 128-bit value
    U128 rem = m, root{};
    U128 bit = shl(U128{0, 1}, (bit_len(m) - 1) & ~1);
    while (bit.hi != 0 || bit.lo != 0) {
        const U128 trial = plus(root, bit);
        if (core::wide::cmp(rem, trial) >= 0) {
            rem = core::wide::sub(rem, trial);
            root = plus(shr(root, 1), bit);
        } else {
            root = shr(root, 1);
        }
        bit = shr(bit, 2);
    }
    return Binary64::pack(false, root.hi, root.lo, e / 2, rem.hi != 0 || rem.lo != 0);
}

Binary64 sin_of(Binary64 x) { return trig(x, true); }
Binary64 cos_of(Binary64 x) { return trig(x, false); }

core::Px cents_px(std::int64_t cents) { return core::Px::from_raw(core::checked_mul(cents, 100)); }

core::Px py_round2(core::Px p) { return cents_px(Binary64::from_px(p).round_cents()); }

core::Ratio py_pct_change(core::Px a, core::Px b) {
    if (!b.is_positive()) return core::Ratio{};
    const Binary64 fa = Binary64::from_px(a), fb = Binary64::from_px(b);
    const std::int64_t c = (((fa - fb) / fb) * Binary64::from_int(100)).round_cents();
    return core::Ratio::from_raw(core::checked_mul(c, 1'000'000));
}

}  // namespace pyfloat

namespace {

using pyfloat::Binary64;

struct Literals {  // the Python float literals of _synthetic_kbars, parsed like CPython (nearest binary64)
    Binary64 k1_05 = Binary64::from_ratio(105, 100);
    Binary64 k0_85 = Binary64::from_ratio(85, 100);
    Binary64 k0_62 = Binary64::from_ratio(62, 100);
    Binary64 k0_25 = Binary64::from_ratio(25, 100);
    Binary64 k0_75 = Binary64::from_ratio(75, 100);
    Binary64 k0_42 = Binary64::from_ratio(42, 100);
    Binary64 k0_055 = Binary64::from_ratio(55, 1000);
    Binary64 k1_13 = Binary64::from_ratio(113, 100);
    Binary64 k0_025 = Binary64::from_ratio(25, 1000);
    Binary64 k0_92 = Binary64::from_ratio(92, 100);
    Binary64 k0_995 = Binary64::from_ratio(995, 1000);
    Binary64 k0_6 = Binary64::from_ratio(6, 10);
    Binary64 k0_008 = Binary64::from_ratio(8, 1000);
    Binary64 k0_1 = Binary64::from_ratio(1, 10);
    Binary64 pi = Binary64::from_bits(0x400921FB54442D18ULL);  // math.pi
    Binary64 two = Binary64::from_int(2);
    Binary64 vol_base = Binary64::from_int(2'000'000);
    Binary64 vol_span = Binary64::from_int(6'500'000);
};

const Literals& lits() {
    static const Literals l;
    return l;
}

}  // namespace

std::vector<KBar> synthetic_kbars(const Quote& q, int days_in, std::int64_t now_utc_ms) {
    using pyfloat::py_max;
    using pyfloat::py_min;
    const Literals& k = lits();
    const std::int64_t days = std::max(days_in, 1);
    const Binary64 target = Binary64::from_px(q.price);
    const Binary64 peak = py_max(Binary64::from_px(q.high_52w), target * k.k1_05);
    const Binary64 trough = py_min(Binary64::from_px(q.low_52w), target * k.k0_85);
    const core::crypto::Digest dg = core::crypto::sha256(core::crypto::bytes_of(q.symbol));  // int(sha256(symbol)[:8 hex], 16)
    const std::int64_t seed = (std::int64_t{dg[0]} << 24) | (std::int64_t{dg[1]} << 16) | (std::int64_t{dg[2]} << 8) |
                              std::int64_t{dg[3]};

    std::vector<std::string> dates;  // UTC today backwards, weekends skipped (no holiday calendar)
    core::CivilDate d = core::civil_from_utc_ms(now_utc_ms, 0).date;
    while (static_cast<std::int64_t>(dates.size()) < days) {
        if (core::weekday(d) < 5) dates.push_back(core::to_iso(d));
        d = core::add_days(d, -1);
    }
    std::reverse(dates.begin(), dates.end());

    const std::int64_t peak_idx = (Binary64::from_int(days) * k.k0_62).to_int_trunc();
    const Binary64 swing = peak - trough;
    std::vector<Binary64> prices;
    prices.reserve(static_cast<std::size_t>(days));
    for (std::int64_t i = 0; i < days; ++i) {
        const Binary64 fi = Binary64::from_int(i);
        Binary64 base;
        if (i <= peak_idx) {
            const Binary64 t = fi / Binary64::from_int(std::max<std::int64_t>(peak_idx, 1));
            base = trough + swing * (k.k0_25 + k.k0_75 * pyfloat::sin_of(t * k.pi / k.two));
        } else {
            const Binary64 t =
                Binary64::from_int(i - peak_idx) / Binary64::from_int(std::max<std::int64_t>(days - 1 - peak_idx, 1));
            base = peak + (target - peak) * t;
        }
        const Binary64 wave = pyfloat::sin_of(fi * k.k0_42 + Binary64::from_int(seed % 17)) * swing * k.k0_055;
        const Binary64 jitter = pyfloat::cos_of(fi * k.k1_13 + Binary64::from_int(seed % 31)) * swing * k.k0_025;
        prices.push_back(py_max(base + wave + jitter, trough * k.k0_92));
    }

    // smoothly pin the final close to the target: round(p + diff * (i / (n - 1)) ** 2, 2), floored at 0.5
    const Binary64 diff = target - prices.back();
    const Binary64 den = Binary64::from_int(std::max<std::int64_t>(days - 1, 1));
    std::vector<std::int64_t> cents(static_cast<std::size_t>(days));
    for (std::int64_t i = 0; i < days; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const Binary64 t = Binary64::from_int(i) / den;
        cents[ui] = std::max<std::int64_t>((prices[ui] + diff * (t * t)).round_cents(), 50);
    }
    cents.back() = target.round_cents();

    std::vector<KBar> out;
    out.reserve(static_cast<std::size_t>(days));
    for (std::int64_t i = 0; i < days; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const std::int64_t close_c = cents[ui];
        const Binary64 close_p = Binary64::from_cents(close_c);
        const std::int64_t open_c = i > 0 ? cents[ui - 1] : (close_p * k.k0_995).round_cents();
        const Binary64 open_p = Binary64::from_cents(open_c);
        const Binary64 spread = py_max((close_p - open_p).abs() * k.k0_6, close_p * k.k0_008);
        const std::int64_t high_c = (py_max(open_p, close_p) + spread).round_cents();
        const std::int64_t low_c = py_max(py_min(open_p, close_p) - spread, k.k0_1).round_cents();
        const std::int64_t vol =
            (k.vol_base + pyfloat::sin_of(Binary64::from_int(i + seed)).abs() * k.vol_span).to_int_trunc();
        out.push_back(KBar{dates[ui], pyfloat::cents_px(open_c), pyfloat::cents_px(high_c), pyfloat::cents_px(low_c),
                           pyfloat::cents_px(close_c), vol});
    }
    return out;
}

}  // namespace gt::feeds
