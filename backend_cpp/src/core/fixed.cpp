// GridTrader route C - fixed-point decimals (see fixed.hpp).  Integer arithmetic only.
#include "core/fixed.hpp"

#include <algorithm>
#include <limits>

namespace gt::core {
namespace {

constexpr int kMaxParseDecimals = 8;

bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

std::string u64_to_string(std::uint64_t v) { return std::to_string(v); }

std::uint64_t magnitude(std::int64_t v) noexcept {
    return v < 0 ? ~static_cast<std::uint64_t>(v) + 1U : static_cast<std::uint64_t>(v);
}

std::string wide_to_string(bool negative, wide::U128 mag) {
    if (mag == wide::U128{}) return "0";
    std::string digits;
    while (!(mag == wide::U128{})) {
        wide::U128 q{};
        std::uint64_t r = 0;
        wide::divmod(mag, 10, q, r);
        digits.push_back(static_cast<char>('0' + static_cast<int>(r)));
        mag = q;
    }
    if (negative) digits.push_back('-');
    std::reverse(digits.begin(), digits.end());
    return digits;
}

}  // namespace

std::string_view to_string(FixedError e) noexcept {
    switch (e) {
        case FixedError::Empty:
            return "empty decimal";
        case FixedError::Syntax:
            return "invalid decimal syntax";
        case FixedError::TooManyDecimals:
            return "too many fractional digits";
        case FixedError::Overflow:
            return "fixed-point overflow";
        case FixedError::DivideByZero:
            return "division by zero or non-positive divisor";
        case FixedError::InvalidTick:
            return "tick size must be positive";
    }
    return "unknown fixed-point error";
}

void throw_fixed_overflow(const char* what) { throw FixedOverflow(std::string(what) + " overflow"); }

std::string PortableI128::to_string() const { return wide_to_string(neg_, mag_); }

#if defined(GT_HAS_NATIVE_INT128)
std::string NativeI128::to_string() const {
    const bool negative = v_ < 0;
    const native_u128 m = negative ? static_cast<native_u128>(0) - static_cast<native_u128>(v_)
                                   : static_cast<native_u128>(v_);
    return wide_to_string(negative,
                          wide::U128{static_cast<std::uint64_t>(m >> 64), static_cast<std::uint64_t>(m)});
}
#endif

tl::expected<std::int64_t, FixedError> narrow(I128 value, std::int64_t d, Round mode) noexcept {
    if (d <= 0) return tl::make_unexpected(FixedError::DivideByZero);
    I128 q;
    if (!I128::div_round(value, d, mode, q) || !q.fits_i64()) return tl::make_unexpected(FixedError::Overflow);
    return q.to_i64();
}

tl::expected<std::int64_t, FixedError> mul_div(std::int64_t a, std::int64_t b, std::int64_t d, Round mode) noexcept {
    if (d <= 0) return tl::make_unexpected(FixedError::DivideByZero);
    I128 p;
    if (!I128::mul(I128::from_i64(a), I128::from_i64(b), p)) return tl::make_unexpected(FixedError::Overflow);
    return narrow(p, d, mode);
}

tl::expected<std::int64_t, FixedError> div_round(std::int64_t a, std::int64_t d, Round mode) noexcept {
    return narrow(I128::from_i64(a), d, mode);
}

std::int64_t mul_div_or_throw(std::int64_t a, std::int64_t b, std::int64_t d, Round mode) {
    const auto r = mul_div(a, b, d, mode);
    if (!r) {
        if (r.error() == FixedError::DivideByZero) throw std::invalid_argument("mul_div: divisor must be positive");
        throw_fixed_overflow("mul_div");
    }
    return *r;
}

std::int64_t div_round_or_throw(std::int64_t a, std::int64_t d, Round mode) {
    const auto r = div_round(a, d, mode);
    if (!r) {
        if (r.error() == FixedError::DivideByZero) throw std::invalid_argument("div_round: divisor must be positive");
        throw_fixed_overflow("div_round");
    }
    return *r;
}

tl::expected<OrderPx, FixedError> OrderPx::snap(Px raw, Px tick, Round mode) noexcept {
    if (!tick.is_positive()) return tl::make_unexpected(FixedError::InvalidTick);
    const auto steps = div_round(raw.raw(), tick.raw(), mode);
    if (!steps) return tl::make_unexpected(steps.error());
    I128 snapped;
    if (!I128::mul(I128::from_i64(*steps), I128::from_i64(tick.raw()), snapped) || !snapped.fits_i64()) {
        return tl::make_unexpected(FixedError::Overflow);
    }
    return OrderPx(Px::from_raw(snapped.to_i64()));
}

Money notional(Px px, Shares qty) { return Money::from_raw(checked_mul(px.raw(), qty.count())); }

Money mul_ratio(Money m, Ratio r, Round mode) {
    return Money::from_raw(mul_div_or_throw(m.raw(), r.raw(), Ratio::kScale, mode));
}

Money mul_pct(Money m, Ratio pct, Round mode) {
    I128 p;
    if (!I128::mul(I128::from_i64(m.raw()), I128::from_i64(pct.raw()), p)) throw_fixed_overflow("mul_pct");
    const auto r = narrow(p, Ratio::kScale * 100, mode);
    if (!r) throw_fixed_overflow("mul_pct");
    return Money::from_raw(*r);
}

// ---------------------------------------------------------------------------------------------------------
// Parsing
// ---------------------------------------------------------------------------------------------------------
tl::expected<std::int64_t, FixedError> parse_scaled(std::string_view text, int decimals,
                                                    std::optional<Round> mode) noexcept {
    if (decimals < 0 || decimals > kMaxParseDecimals) return tl::make_unexpected(FixedError::Syntax);
    if (text.empty()) return tl::make_unexpected(FixedError::Empty);
    std::size_t i = 0;
    bool negative = false;
    if (text[0] == '+' || text[0] == '-') {
        negative = text[0] == '-';
        i = 1;
    }
    const std::size_t int_begin = i;
    while (i < text.size() && is_digit(text[i])) ++i;
    if (i == int_begin) return tl::make_unexpected(FixedError::Syntax);
    const std::string_view int_digits = text.substr(int_begin, i - int_begin);
    std::string_view frac_digits;
    if (i < text.size()) {
        if (text[i] != '.') return tl::make_unexpected(FixedError::Syntax);
        const std::size_t frac_begin = ++i;
        while (i < text.size() && is_digit(text[i])) ++i;
        if (i != text.size() || i == frac_begin) return tl::make_unexpected(FixedError::Syntax);
        frac_digits = text.substr(frac_begin, i - frac_begin);
    }
    while (!frac_digits.empty() && frac_digits.back() == '0') frac_digits.remove_suffix(1);
    // Digits beyond the target precision: an error for the exact overloads, otherwise rounded exactly from the
    // FULL digit string (red-team P1-4: a 17-digit float repr such as "0.30000000000000004" is accepted).  Only
    // two facts about the dropped tail matter: its first digit and whether anything non-zero follows it (sticky
    // bit) — trailing zeros were stripped above, so a tail longer than one digit always has a non-zero last digit.
    const auto keep = static_cast<std::size_t>(decimals);
    const bool inexact = frac_digits.size() > keep;
    if (inexact && !mode.has_value()) return tl::make_unexpected(FixedError::TooManyDecimals);
    std::uint64_t whole = 0;
    for (const char c : int_digits) {
        const auto digit = static_cast<std::uint64_t>(c - '0');
        if (whole > (static_cast<std::uint64_t>(INT64_MAX) - digit) / 10U) return tl::make_unexpected(FixedError::Overflow);
        whole = whole * 10U + digit;
    }
    std::int64_t kept = 0;
    for (std::size_t k = 0; k < keep; ++k) kept = kept * 10 + (k < frac_digits.size() ? frac_digits[k] - '0' : 0);
    // |value| truncated to `decimals` digits, exact in 128 bits (< 2^63 * 10^8).
    I128 magnitude;
    if (!I128::mul(I128::from_i64(static_cast<std::int64_t>(whole)), I128::from_i64(pow10(decimals)), magnitude) ||
        !I128::add(magnitude, I128::from_i64(kept), magnitude)) {
        return tl::make_unexpected(FixedError::Overflow);
    }
    if (inexact) {
        const int first_dropped = frac_digits[keep] - '0';
        const bool sticky = frac_digits.size() > keep + 1;
        const bool truncated_odd = (decimals > 0 ? kept % 2 : static_cast<std::int64_t>(whole % 2U)) != 0;
        bool away = false;  // increment the magnitude (away from zero)
        switch (*mode) {
            case Round::Floor:
                away = negative;
                break;
            case Round::Ceil:
                away = !negative;
                break;
            case Round::HalfUp:
                away = first_dropped >= 5;
                break;
            case Round::HalfEven:
                away = first_dropped > 5 || (first_dropped == 5 && (sticky || truncated_odd));
                break;
        }
        if (away && !I128::add(magnitude, I128::from_i64(1), magnitude)) return tl::make_unexpected(FixedError::Overflow);
    }
    if (negative && !I128::sub(I128{}, magnitude, magnitude)) return tl::make_unexpected(FixedError::Overflow);
    if (!magnitude.fits_i64()) return tl::make_unexpected(FixedError::Overflow);
    return magnitude.to_i64();
}

namespace {
template <class D>
tl::expected<D, FixedError> parse_as(std::string_view text, std::optional<Round> mode) noexcept {
    const auto raw = parse_scaled(text, D::kDecimals, mode);
    if (!raw) return tl::make_unexpected(raw.error());
    return D::from_raw(*raw);
}
}  // namespace

tl::expected<Px, FixedError> parse_px(std::string_view text) noexcept { return parse_as<Px>(text, std::nullopt); }
tl::expected<Px, FixedError> parse_px(std::string_view text, Round mode) noexcept { return parse_as<Px>(text, mode); }
tl::expected<Money, FixedError> parse_money(std::string_view text) noexcept {
    return parse_as<Money>(text, std::nullopt);
}
tl::expected<Money, FixedError> parse_money(std::string_view text, Round mode) noexcept {
    return parse_as<Money>(text, mode);
}
tl::expected<Ratio, FixedError> parse_ratio(std::string_view text) noexcept {
    return parse_as<Ratio>(text, std::nullopt);
}
tl::expected<Ratio, FixedError> parse_ratio(std::string_view text, Round mode) noexcept {
    return parse_as<Ratio>(text, mode);
}

// ---------------------------------------------------------------------------------------------------------
// Formatting
// ---------------------------------------------------------------------------------------------------------
std::string format_scaled(std::int64_t raw, int decimals) {
    const std::uint64_t mag = magnitude(raw);
    const auto scale = static_cast<std::uint64_t>(pow10(decimals));
    std::string out = raw < 0 ? "-" : "";
    out += u64_to_string(mag / scale);
    const std::uint64_t frac = mag % scale;
    if (frac != 0) {
        std::string f = u64_to_string(frac);
        f.insert(0, static_cast<std::size_t>(decimals) - f.size(), '0');
        while (!f.empty() && f.back() == '0') f.pop_back();
        out += '.';
        out += f;
    }
    return out;
}

std::string format_scaled_fixed(std::int64_t raw, int decimals, int places, Round mode) {
    std::int64_t v = raw;
    int d = decimals;
    if (places < decimals) {
        v = div_round_or_throw(raw, pow10(decimals - places), mode);
        d = places;
    }
    const std::uint64_t mag = magnitude(v);
    const auto scale = static_cast<std::uint64_t>(pow10(d));
    std::string out = v < 0 ? "-" : "";
    out += u64_to_string(mag / scale);
    if (places > 0) {
        std::string f = d > 0 ? u64_to_string(mag % scale) : std::string();
        if (d > 0) f.insert(0, static_cast<std::size_t>(d) - f.size(), '0');
        f.append(static_cast<std::size_t>(places - d), '0');
        out += '.';
        out += f;
    }
    return out;
}

std::string format_grouped(std::int64_t n) {
    const std::string digits = u64_to_string(magnitude(n));
    std::string out;
    out.reserve(digits.size() + digits.size() / 3 + 1);
    const std::size_t lead = digits.size() % 3 == 0 ? 3 : digits.size() % 3;
    out.append(digits, 0, lead);
    for (std::size_t i = lead; i < digits.size(); i += 3) {
        out.push_back(',');
        out.append(digits, i, 3);
    }
    return n < 0 ? "-" + out : out;
}

std::string format_python_g(std::int64_t raw, int decimals) {
    constexpr std::size_t kPrecision = 6;
    if (raw == 0) return "0";
    std::string digits = u64_to_string(magnitude(raw));
    // value = 0.d1d2d3... * 10^(point) where point = number of digits before the decimal point
    int point = static_cast<int>(digits.size()) - decimals;
    int exp10 = point - 1;
    if (digits.size() > kPrecision) {
        std::string keep = digits.substr(0, kPrecision);
        const std::string rest = digits.substr(kPrecision);
        const std::string half = "5" + std::string(rest.size() - 1, '0');
        const int c = rest.compare(half);
        const bool up = c > 0 || (c == 0 && ((keep.back() - '0') % 2 == 1));
        if (up) {
            int k = static_cast<int>(keep.size()) - 1;
            while (k >= 0 && keep[static_cast<std::size_t>(k)] == '9') keep[static_cast<std::size_t>(k--)] = '0';
            if (k < 0) {
                keep.insert(keep.begin(), '1');
                keep.pop_back();
                ++exp10;
            } else {
                keep[static_cast<std::size_t>(k)] = static_cast<char>(keep[static_cast<std::size_t>(k)] + 1);
            }
        }
        digits = keep;
    }
    while (digits.size() > 1 && digits.back() == '0') digits.pop_back();
    std::string out = raw < 0 ? "-" : "";
    if (exp10 >= -4 && exp10 < static_cast<int>(kPrecision)) {
        const int before = exp10 + 1;
        if (before <= 0) {
            out += "0." + std::string(static_cast<std::size_t>(-before), '0') + digits;
        } else if (static_cast<std::size_t>(before) >= digits.size()) {
            out += digits + std::string(static_cast<std::size_t>(before) - digits.size(), '0');
        } else {
            out += digits.substr(0, static_cast<std::size_t>(before)) + "." + digits.substr(static_cast<std::size_t>(before));
        }
        return out;
    }
    out += digits.substr(0, 1);
    if (digits.size() > 1) out += "." + digits.substr(1);
    const int e = exp10 < 0 ? -exp10 : exp10;
    out += exp10 < 0 ? "e-" : "e+";
    if (e < 10) out += '0';
    out += std::to_string(e);
    return out;
}

}  // namespace gt::core
