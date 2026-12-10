// GridTrader route C - exact signed 128-bit intermediate arithmetic for fixed-point math (no floating point).
//
// I128 is the type every fixed-point product / quotient goes through:
//   * Clang / GCC: a thin wrapper over the native __int128 (overflow via __builtin_*_overflow);
//   * MSVC (no __int128): PortableI128, sign-magnitude over two uint64 limbs, pure integer code.
// PortableI128 is compiled on every platform so the unit tests cross-check it against __int128 where both exist.
//
// Supported operations are exactly what fixed-point code needs: checked add / sub / multiply by int64 (and by
// another I128), division by a positive int64 with an explicit rounding mode, comparison, int64 narrowing.
#pragma once

#include <compare>
#include <cstdint>
#include <string>

namespace gt::core {

// Rounding modes for every fixed-point narrowing.
//   Floor    toward -infinity            Ceil   toward +infinity
//   HalfEven nearest, ties to even (banker's; Python round())
//   HalfUp   nearest, ties away from zero (Python Decimal ROUND_HALF_UP)
enum class Round : std::uint8_t { Floor, Ceil, HalfEven, HalfUp };

namespace wide {

struct U128 {
    std::uint64_t hi{0};
    std::uint64_t lo{0};
    friend constexpr bool operator==(U128, U128) noexcept = default;
};

constexpr int cmp(U128 a, U128 b) noexcept {
    if (a.hi != b.hi) return a.hi < b.hi ? -1 : 1;
    if (a.lo != b.lo) return a.lo < b.lo ? -1 : 1;
    return 0;
}

// Full 64 x 64 -> 128 product from 32-bit limbs (portable, constexpr).
constexpr U128 mul_64x64(std::uint64_t a, std::uint64_t b) noexcept {
    const std::uint64_t a_lo = a & 0xFFFF'FFFFULL, a_hi = a >> 32;
    const std::uint64_t b_lo = b & 0xFFFF'FFFFULL, b_hi = b >> 32;
    const std::uint64_t p0 = a_lo * b_lo;
    const std::uint64_t p1 = a_lo * b_hi;
    const std::uint64_t p2 = a_hi * b_lo;
    const std::uint64_t p3 = a_hi * b_hi;
    const std::uint64_t mid = (p0 >> 32) + (p1 & 0xFFFF'FFFFULL) + (p2 & 0xFFFF'FFFFULL);
    return U128{p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32), (mid << 32) | (p0 & 0xFFFF'FFFFULL)};
}

// a + b; false on unsigned 128-bit overflow.
constexpr bool add(U128 a, U128 b, U128& out) noexcept {
    const std::uint64_t lo = a.lo + b.lo;
    const std::uint64_t carry = lo < a.lo ? 1U : 0U;
    const std::uint64_t hi = a.hi + b.hi;
    if (hi < a.hi) return false;
    const std::uint64_t hi2 = hi + carry;
    if (hi2 < hi) return false;
    out = U128{hi2, lo};
    return true;
}

// a - b for a >= b.
constexpr U128 sub(U128 a, U128 b) noexcept {
    const std::uint64_t borrow = a.lo < b.lo ? 1U : 0U;
    return U128{a.hi - b.hi - borrow, a.lo - b.lo};
}

// a * b; false on unsigned 128-bit overflow.
constexpr bool mul(U128 a, std::uint64_t b, U128& out) noexcept {
    const U128 low = mul_64x64(a.lo, b);
    const U128 high = mul_64x64(a.hi, b);
    if (high.hi != 0) return false;
    const std::uint64_t hi = low.hi + high.lo;
    if (hi < low.hi) return false;
    out = U128{hi, low.lo};
    return true;
}

// a * b (128 x 128); false on overflow.
constexpr bool mul(U128 a, U128 b, U128& out) noexcept {
    if (a.hi != 0 && b.hi != 0) return false;
    if (a.hi == 0) return mul(b, a.lo, out);
    return mul(a, b.lo, out);
}

// n = q * d + r, 0 <= r < d (d != 0): restoring binary long division.
constexpr void divmod(U128 n, std::uint64_t d, U128& q, std::uint64_t& r) noexcept {
    if (n.hi == 0) {
        q = U128{0, n.lo / d};
        r = n.lo % d;
        return;
    }
    U128 quot{};
    std::uint64_t rem = 0;
    for (int bit = 127; bit >= 0; --bit) {
        const std::uint64_t top = rem >> 63;  // remainder would overflow 64 bits after the shift
        const std::uint64_t in = bit >= 64 ? (n.hi >> (bit - 64)) & 1U : (n.lo >> bit) & 1U;
        rem = (rem << 1) | in;
        if (top != 0 || rem >= d) {
            rem -= d;
            if (bit >= 64) quot.hi |= (std::uint64_t{1} << (bit - 64));
            else quot.lo |= (std::uint64_t{1} << bit);
        }
    }
    q = quot;
    r = rem;
}

// Rounds the magnitude quotient q (remainder r of divisor d) for a value whose sign is `negative`.
constexpr bool round_increment(bool negative, std::uint64_t q_lo_bit, std::uint64_t r, std::uint64_t d,
                               Round mode) noexcept {
    if (r == 0) return false;
    switch (mode) {
        case Round::Floor:
            return negative;
        case Round::Ceil:
            return !negative;
        case Round::HalfUp:
            return r >= d - r;
        case Round::HalfEven:
            return r > d - r || (r == d - r && q_lo_bit != 0);
    }
    return false;
}

inline constexpr U128 kI128MaxMag{0x7FFF'FFFF'FFFF'FFFFULL, 0xFFFF'FFFF'FFFF'FFFFULL};  // 2^127 - 1
inline constexpr U128 kI128MinMag{0x8000'0000'0000'0000ULL, 0};                       // 2^127

}  // namespace wide

// Sign-magnitude signed 128-bit integer, pure integer code (all platforms).
class PortableI128 {
public:
    constexpr PortableI128() noexcept = default;
    static constexpr PortableI128 from_i64(std::int64_t v) noexcept {
        PortableI128 r;
        r.neg_ = v < 0;
        r.mag_ = wide::U128{0, r.neg_ ? ~static_cast<std::uint64_t>(v) + 1U : static_cast<std::uint64_t>(v)};
        return r;
    }
    [[nodiscard]] constexpr bool is_negative() const noexcept { return neg_; }
    [[nodiscard]] constexpr bool is_zero() const noexcept { return mag_ == wide::U128{}; }
    [[nodiscard]] constexpr int sign() const noexcept { return is_zero() ? 0 : (neg_ ? -1 : 1); }

    [[nodiscard]] static constexpr bool add(PortableI128 a, PortableI128 b, PortableI128& out) noexcept {
        if (a.neg_ == b.neg_) {
            wide::U128 m{};
            if (!wide::add(a.mag_, b.mag_, m)) return false;
            return make(a.neg_, m, out);
        }
        const int c = wide::cmp(a.mag_, b.mag_);
        if (c == 0) {
            out = PortableI128{};
            return true;
        }
        return c > 0 ? make(a.neg_, wide::sub(a.mag_, b.mag_), out) : make(b.neg_, wide::sub(b.mag_, a.mag_), out);
    }
    [[nodiscard]] static constexpr bool sub(PortableI128 a, PortableI128 b, PortableI128& out) noexcept {
        if (!b.is_zero()) b.neg_ = !b.neg_;
        return add(a, b, out);
    }
    [[nodiscard]] static constexpr bool mul(PortableI128 a, PortableI128 b, PortableI128& out) noexcept {
        wide::U128 m{};
        if (!wide::mul(a.mag_, b.mag_, m)) return false;
        return make(a.neg_ != b.neg_, m, out);
    }
    // a / d rounded with `mode`; d must be > 0.
    [[nodiscard]] static constexpr bool div_round(PortableI128 a, std::int64_t d, Round mode, PortableI128& out) noexcept {
        if (d <= 0) return false;
        const auto ud = static_cast<std::uint64_t>(d);
        wide::U128 q{};
        std::uint64_t r = 0;
        wide::divmod(a.mag_, ud, q, r);
        if (wide::round_increment(a.neg_, q.lo & 1U, r, ud, mode)) {
            if (!wide::add(q, wide::U128{0, 1}, q)) return false;
        }
        return make(a.neg_, q, out);
    }
    [[nodiscard]] constexpr bool fits_i64() const noexcept {
        if (mag_.hi != 0) return false;
        return neg_ ? mag_.lo <= 0x8000'0000'0000'0000ULL : mag_.lo <= 0x7FFF'FFFF'FFFF'FFFFULL;
    }
    // Precondition: fits_i64().
    [[nodiscard]] constexpr std::int64_t to_i64() const noexcept {
        if (!neg_) return static_cast<std::int64_t>(mag_.lo);
        if (mag_.lo == 0x8000'0000'0000'0000ULL) return INT64_MIN;
        return -static_cast<std::int64_t>(mag_.lo);
    }
    friend constexpr bool operator==(PortableI128 a, PortableI128 b) noexcept {
        return a.neg_ == b.neg_ && a.mag_ == b.mag_;
    }
    friend constexpr std::strong_ordering operator<=>(PortableI128 a, PortableI128 b) noexcept {
        if (a.neg_ != b.neg_) return a.neg_ ? std::strong_ordering::less : std::strong_ordering::greater;
        const int c = wide::cmp(a.mag_, b.mag_);
        if (c == 0) return std::strong_ordering::equal;
        return (c < 0) != a.neg_ ? std::strong_ordering::less : std::strong_ordering::greater;
    }
    [[nodiscard]] std::string to_string() const;
    [[nodiscard]] constexpr wide::U128 magnitude() const noexcept { return mag_; }

private:
    static constexpr bool make(bool negative, wide::U128 mag, PortableI128& out) noexcept {
        if (wide::cmp(mag, negative ? wide::kI128MinMag : wide::kI128MaxMag) > 0) return false;
        out.mag_ = mag;
        out.neg_ = negative && !(mag == wide::U128{});
        return true;
    }
    bool neg_{false};
    wide::U128 mag_{};
};

#if defined(__SIZEOF_INT128__)
#define GT_HAS_NATIVE_INT128 1
__extension__ typedef __int128 native_i128;
__extension__ typedef unsigned __int128 native_u128;

// Native __int128 wrapper with the same API as PortableI128.
class NativeI128 {
public:
    constexpr NativeI128() noexcept = default;
    static constexpr NativeI128 from_i64(std::int64_t v) noexcept { return NativeI128(v); }
    [[nodiscard]] constexpr bool is_negative() const noexcept { return v_ < 0; }
    [[nodiscard]] constexpr bool is_zero() const noexcept { return v_ == 0; }
    [[nodiscard]] constexpr int sign() const noexcept { return v_ == 0 ? 0 : (v_ < 0 ? -1 : 1); }
    [[nodiscard]] static constexpr bool add(NativeI128 a, NativeI128 b, NativeI128& out) noexcept {
        return !__builtin_add_overflow(a.v_, b.v_, &out.v_);
    }
    [[nodiscard]] static constexpr bool sub(NativeI128 a, NativeI128 b, NativeI128& out) noexcept {
        return !__builtin_sub_overflow(a.v_, b.v_, &out.v_);
    }
    [[nodiscard]] static constexpr bool mul(NativeI128 a, NativeI128 b, NativeI128& out) noexcept {
        return !__builtin_mul_overflow(a.v_, b.v_, &out.v_);
    }
    [[nodiscard]] static constexpr bool div_round(NativeI128 a, std::int64_t d, Round mode, NativeI128& out) noexcept {
        if (d <= 0) return false;
        const bool negative = a.v_ < 0;
        const native_u128 mag = negative ? static_cast<native_u128>(0) - static_cast<native_u128>(a.v_)
                                         : static_cast<native_u128>(a.v_);
        const auto ud = static_cast<std::uint64_t>(d);
        native_u128 q = mag / ud;
        const auto r = static_cast<std::uint64_t>(mag % ud);
        if (wide::round_increment(negative, static_cast<std::uint64_t>(q & 1U), r, ud, mode)) q += 1U;
        const native_u128 limit = negative ? (static_cast<native_u128>(1) << 127)
                                           : (static_cast<native_u128>(1) << 127) - 1U;
        if (q > limit) return false;
        out.v_ = negative ? static_cast<native_i128>(static_cast<native_u128>(0) - q) : static_cast<native_i128>(q);
        return true;
    }
    [[nodiscard]] constexpr bool fits_i64() const noexcept { return v_ >= INT64_MIN && v_ <= INT64_MAX; }
    [[nodiscard]] constexpr std::int64_t to_i64() const noexcept { return static_cast<std::int64_t>(v_); }
    friend constexpr bool operator==(NativeI128, NativeI128) noexcept = default;
    friend constexpr std::strong_ordering operator<=>(NativeI128 a, NativeI128 b) noexcept {
        return a.v_ < b.v_ ? std::strong_ordering::less
                           : (a.v_ > b.v_ ? std::strong_ordering::greater : std::strong_ordering::equal);
    }
    [[nodiscard]] std::string to_string() const;
    [[nodiscard]] constexpr native_i128 value() const noexcept { return v_; }

private:
    explicit constexpr NativeI128(native_i128 v) noexcept : v_(v) {}
    native_i128 v_{0};
};
using I128 = NativeI128;
#else
using I128 = PortableI128;
#endif

}  // namespace gt::core
