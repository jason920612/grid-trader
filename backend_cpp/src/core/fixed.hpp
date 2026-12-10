// GridTrader route C - strongly typed fixed-point decimals (no binary floating point anywhere).
//
//   Px     price,          int64 in units of 1e-4     (612.5      -> 6'125'000)
//   Money  amount,         int64 in units of 1e-4     (NT$20      -> 200'000)
//   Ratio  rate / percent, int64 in units of 1e-8     (0.1425 %   -> 14'250'000 as a percent value)
//   Shares share count,    int64, always single shares ("股"; a TW lot is 1'000 shares)
//   OrderPx a Px that sits exactly on a tick grid; ONLY OrderPx::snap(...) can create one
//   Usd / Twd currency-tagged Money (no accidental USD + TWD arithmetic)
//
// Px, Money and Ratio are distinct types (no implicit conversion, no cross-type comparison).  Arithmetic is
// overflow-checked: an int64 overflow throws gt::core::FixedOverflow instead of wrapping.  Every narrowing
// (multiply then divide, re-scaling, parsing beyond the type's precision) takes an explicit gt::core::Round.
#pragma once

#include "core/int128.hpp"

#include <compare>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include <tl/expected.hpp>

namespace gt::core {

enum class FixedError : std::uint8_t { Empty, Syntax, TooManyDecimals, Overflow, DivideByZero, InvalidTick };
std::string_view to_string(FixedError e) noexcept;

class FixedOverflow : public std::overflow_error {
public:
    using std::overflow_error::overflow_error;
};

[[noreturn]] void throw_fixed_overflow(const char* what);

constexpr std::int64_t checked_add(std::int64_t a, std::int64_t b) {
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) throw_fixed_overflow("fixed-point add");
    return a + b;
}
constexpr std::int64_t checked_sub(std::int64_t a, std::int64_t b) {
    if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b)) throw_fixed_overflow("fixed-point sub");
    return a - b;
}
constexpr std::int64_t checked_mul(std::int64_t a, std::int64_t b) {
    if (a == 0 || b == 0) return 0;
    if ((a == -1 && b == INT64_MIN) || (b == -1 && a == INT64_MIN)) throw_fixed_overflow("fixed-point mul");
    const std::int64_t r = static_cast<std::int64_t>(static_cast<std::uint64_t>(a) * static_cast<std::uint64_t>(b));
    if (r / b != a) throw_fixed_overflow("fixed-point mul");
    return r;
}

// Exact (a * b) / d with rounding (d > 0).  128-bit intermediate: never overflows unless the result itself does.
tl::expected<std::int64_t, FixedError> mul_div(std::int64_t a, std::int64_t b, std::int64_t d, Round mode) noexcept;
// Exact a / d with rounding (d > 0).
tl::expected<std::int64_t, FixedError> div_round(std::int64_t a, std::int64_t d, Round mode) noexcept;
// Throwing conveniences (FixedOverflow / std::invalid_argument for d <= 0).
std::int64_t mul_div_or_throw(std::int64_t a, std::int64_t b, std::int64_t d, Round mode);
std::int64_t div_round_or_throw(std::int64_t a, std::int64_t d, Round mode);
// Exact I128 -> int64 with rounding by d (> 0).
tl::expected<std::int64_t, FixedError> narrow(I128 value, std::int64_t d, Round mode) noexcept;
// 10^n for 0 <= n <= 18.
constexpr std::int64_t pow10(int n) noexcept {
    std::int64_t r = 1;
    for (int i = 0; i < n; ++i) r *= 10;
    return r;
}

template <class Tag, int Decimals>
class Decimal {
public:
    static constexpr int kDecimals = Decimals;
    static constexpr std::int64_t kScale = pow10(Decimals);

    constexpr Decimal() noexcept = default;
    [[nodiscard]] static constexpr Decimal from_raw(std::int64_t raw) noexcept { return Decimal(raw); }
    [[nodiscard]] static constexpr Decimal from_units(std::int64_t whole) { return Decimal(checked_mul(whole, kScale)); }
    [[nodiscard]] constexpr std::int64_t raw() const noexcept { return raw_; }

    [[nodiscard]] constexpr bool is_zero() const noexcept { return raw_ == 0; }
    [[nodiscard]] constexpr bool is_positive() const noexcept { return raw_ > 0; }
    [[nodiscard]] constexpr bool is_negative() const noexcept { return raw_ < 0; }

    friend constexpr bool operator==(Decimal, Decimal) noexcept = default;
    friend constexpr std::strong_ordering operator<=>(Decimal, Decimal) noexcept = default;
    friend constexpr Decimal operator+(Decimal a, Decimal b) { return Decimal(checked_add(a.raw_, b.raw_)); }
    friend constexpr Decimal operator-(Decimal a, Decimal b) { return Decimal(checked_sub(a.raw_, b.raw_)); }
    constexpr Decimal operator-() const { return Decimal(checked_sub(0, raw_)); }
    constexpr Decimal& operator+=(Decimal o) { return *this = *this + o; }
    constexpr Decimal& operator-=(Decimal o) { return *this = *this - o; }
    // Scaling by an integer count is exact (checked).
    [[nodiscard]] constexpr Decimal times(std::int64_t k) const { return Decimal(checked_mul(raw_, k)); }

private:
    explicit constexpr Decimal(std::int64_t raw) noexcept : raw_(raw) {}
    std::int64_t raw_{0};
};

struct PxTag;
struct MoneyTag;
struct RatioTag;
using Px = Decimal<PxTag, 4>;
using Money = Decimal<MoneyTag, 4>;
using Ratio = Decimal<RatioTag, 8>;

template <class D>
constexpr D max_of(D a, D b) noexcept { return a < b ? b : a; }
template <class D>
constexpr D min_of(D a, D b) noexcept { return b < a ? b : a; }

// Whole share counts.
class Shares {
public:
    static constexpr std::int64_t kTwLot = 1'000;
    constexpr Shares() noexcept = default;
    [[nodiscard]] static constexpr Shares of(std::int64_t n) noexcept { return Shares(n); }
    [[nodiscard]] static constexpr Shares tw_lots(std::int64_t lots) { return Shares(checked_mul(lots, kTwLot)); }
    [[nodiscard]] constexpr std::int64_t count() const noexcept { return n_; }
    [[nodiscard]] constexpr bool is_positive() const noexcept { return n_ > 0; }
    friend constexpr bool operator==(Shares, Shares) noexcept = default;
    friend constexpr std::strong_ordering operator<=>(Shares, Shares) noexcept = default;
    friend constexpr Shares operator+(Shares a, Shares b) { return Shares(checked_add(a.n_, b.n_)); }
    friend constexpr Shares operator-(Shares a, Shares b) { return Shares(checked_sub(a.n_, b.n_)); }

private:
    explicit constexpr Shares(std::int64_t n) noexcept : n_(n) {}
    std::int64_t n_{0};
};

// A price snapped onto a tick grid.  The constructor is private: OrderPx::snap is the only factory, so any
// OrderPx in the program is by construction a multiple of the tick it was snapped to.
class OrderPx {
public:
    // raw rounded to a multiple of `tick` (> 0) with `mode`.
    [[nodiscard]] static tl::expected<OrderPx, FixedError> snap(Px raw, Px tick, Round mode) noexcept;
    [[nodiscard]] constexpr Px px() const noexcept { return px_; }
    friend constexpr bool operator==(OrderPx, OrderPx) noexcept = default;
    friend constexpr std::strong_ordering operator<=>(OrderPx, OrderPx) noexcept = default;

private:
    explicit constexpr OrderPx(Px p) noexcept : px_(p) {}
    Px px_;
};

// Currency-tagged money: Usd + Usd is fine, Usd + Twd does not compile.
template <class CurrencyTag>
class Amount {
public:
    constexpr Amount() noexcept = default;
    explicit constexpr Amount(Money m) noexcept : m_(m) {}
    [[nodiscard]] constexpr Money money() const noexcept { return m_; }
    friend constexpr bool operator==(Amount, Amount) noexcept = default;
    friend constexpr std::strong_ordering operator<=>(Amount, Amount) noexcept = default;
    friend constexpr Amount operator+(Amount a, Amount b) { return Amount(a.m_ + b.m_); }
    friend constexpr Amount operator-(Amount a, Amount b) { return Amount(a.m_ - b.m_); }

private:
    Money m_;
};
struct UsdTag;
struct TwdTag;
using Usd = Amount<UsdTag>;
using Twd = Amount<TwdTag>;

// ---------------------------------------------------------------------------------------------------------
// Exact cross-type arithmetic
// ---------------------------------------------------------------------------------------------------------
// price * shares: exact (Px and Money share the 1e-4 scale); throws FixedOverflow on overflow.
Money notional(Px px, Shares qty);
// money * ratio (ratio as a plain multiplier, 1e-8 units) rounded to 1e-4.
Money mul_ratio(Money m, Ratio r, Round mode);
// money * (pct / 100) rounded to 1e-4 (pct as a percent value in Ratio units).
Money mul_pct(Money m, Ratio pct, Round mode);
// Re-quantise to `decimals` fractional digits (0 <= decimals <= kDecimals).
template <class D>
D round_to(D value, int decimals, Round mode) {
    const std::int64_t unit = pow10(D::kDecimals - decimals);
    return D::from_raw(checked_mul(div_round_or_throw(value.raw(), unit, mode), unit));
}

// ---------------------------------------------------------------------------------------------------------
// Strict text <-> fixed point.  Grammar: [+-]?[0-9]+(\.[0-9]+)?  (no exponent, no whitespace, no nan/inf,
// no thousands separators, no leading '.' or trailing '.').  Fractional digits beyond the type's precision are
// rejected (TooManyDecimals) by the exact overloads; with an explicit Round they may be arbitrarily many (e.g. the
// 17-digit repr "0.30000000000000004") and are rounded exactly from the full digit string (first dropped digit +
// sticky bit), never via an intermediate truncation.
// ---------------------------------------------------------------------------------------------------------
tl::expected<std::int64_t, FixedError> parse_scaled(std::string_view text, int decimals,
                                                    std::optional<Round> mode) noexcept;
tl::expected<Px, FixedError> parse_px(std::string_view text) noexcept;
tl::expected<Px, FixedError> parse_px(std::string_view text, Round mode) noexcept;
tl::expected<Money, FixedError> parse_money(std::string_view text) noexcept;
tl::expected<Money, FixedError> parse_money(std::string_view text, Round mode) noexcept;
tl::expected<Ratio, FixedError> parse_ratio(std::string_view text) noexcept;
tl::expected<Ratio, FixedError> parse_ratio(std::string_view text, Round mode) noexcept;

// Minimal exact decimal ("612.5", "0.0001", "-1.25", "0").
std::string format_scaled(std::int64_t raw, int decimals);
// Exactly `places` fractional digits (rounded with `mode` when needed): ("612.50", "20.00").
std::string format_scaled_fixed(std::int64_t raw, int decimals, int places, Round mode);
template <class Tag, int N>
std::string to_string(Decimal<Tag, N> v) { return format_scaled(v.raw(), N); }
inline std::string to_string(Shares s) { return std::to_string(s.count()); }
inline std::string to_string(OrderPx p) { return to_string(p.px()); }
template <class C>
std::string to_string(Amount<C> a) { return to_string(a.money()); }

// Python-compatible number formatting used by user-facing labels:
//   format_grouped(1234567) -> "1,234,567"               (f"{n:,}")
//   format_python_g(raw, decimals) -> f"{x:g}"           (6 significant digits, trailing zeros removed)
std::string format_grouped(std::int64_t n);
std::string format_python_g(std::int64_t raw, int decimals);

}  // namespace gt::core
