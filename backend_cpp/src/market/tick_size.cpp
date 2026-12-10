// GridTrader route C - tick sizes and price snapping (see tick_size.hpp).
#include "market/tick_size.hpp"

#include "core/text.hpp"

#include <stdexcept>
#include <string>

namespace gt::market {
namespace {

constexpr Px px_of(std::int64_t e4) noexcept { return Px::from_raw(e4); }
constexpr Px kMinTwPrice = px_of(100);  // 0.01

std::string normalize_symbol(std::string_view symbol) {
    return std::string(core::text::py_strip(core::text::ascii_upper(symbol)));
}

// ^00\d{2,4}<suffix>$ ; suffix_mode 0 = [A-Z]?, 1 = B
bool match_tw_etf(const std::string& s, bool bond) noexcept {
    if (s.size() < 4 || s[0] != '0' || s[1] != '0') return false;
    std::size_t i = 2;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
    const std::size_t ndigits = i - 2;
    const std::size_t rest = s.size() - i;
    if (bond) return rest == 1 && s[i] == 'B' && ndigits >= 2 && ndigits <= 4;
    if (rest == 0) return ndigits >= 2 && ndigits <= 4;
    // a trailing letter after 2..4 digits; or 5..6 digits read as 4 digits + ... is impossible (letter required)
    return rest == 1 && s[i] >= 'A' && s[i] <= 'Z' && ndigits >= 2 && ndigits <= 4;
}

OrderPx must(tl::expected<OrderPx, core::FixedError> r) {
    if (!r) throw std::invalid_argument(std::string(core::to_string(r.error())));
    return *r;
}

}  // namespace

bool is_tw_etf(std::string_view symbol) {
    const std::string s = normalize_symbol(symbol);
    // \d{2,4} is greedy with backtracking: "00123" (5 digits) has no letter -> also matched by 00 + "1234"? No:
    // the whole string must match, so 2..4 digits after "00" and an optional final letter.
    return match_tw_etf(s, false);
}

bool is_tw_bond_etf(std::string_view symbol) { return match_tw_etf(normalize_symbol(symbol), true); }

Px tw_tick_size(Px price, bool is_etf) noexcept {
    const std::int64_t p = price.raw() < 0 ? 0 : price.raw();
    if (is_etf) return p < 500'000 ? px_of(100) : px_of(500);
    if (p < 100'000) return px_of(100);
    if (p < 500'000) return px_of(500);
    if (p < 1'000'000) return px_of(1'000);
    if (p < 5'000'000) return px_of(5'000);
    if (p < 10'000'000) return px_of(10'000);
    return px_of(50'000);
}

Px us_tick_size(Px price) noexcept { return price.raw() >= 10'000 ? px_of(100) : px_of(1); }

OrderPx snap_tw_price(Px raw, bool is_etf, Round direction) {
    if (raw <= kMinTwPrice) return must(OrderPx::snap(kMinTwPrice, kMinTwPrice, Round::Floor));
    const Px tick = tw_tick_size(raw, is_etf);
    OrderPx snapped = must(OrderPx::snap(raw, tick, direction));
    const Px new_tick = tw_tick_size(snapped.px(), is_etf);
    if (new_tick != tick && snapped.px() > kMinTwPrice) snapped = must(OrderPx::snap(snapped.px(), new_tick, direction));
    if (snapped.px() < kMinTwPrice) snapped = must(OrderPx::snap(kMinTwPrice, kMinTwPrice, Round::Floor));
    return snapped;
}

OrderPx snap_price(Px raw, Market market, std::string_view symbol, Round direction) {
    switch (market) {
        case Market::TW:
            return snap_tw_price(raw, is_tw_etf(symbol), direction);
        case Market::US:
            return must(OrderPx::snap(raw, us_tick_size(raw), direction));
    }
    throw std::invalid_argument("snap_price: unknown market");
}

Px round_tw_price(Px price, std::string_view symbol, Round direction, const TwRoundOptions& options) {
    const bool etf = options.is_etf.has_value() ? *options.is_etf : is_tw_etf(symbol);
    const Px start = core::max_of(price, kMinTwPrice);
    Px snapped = snap_tw_price(start, etf, direction).px();
    const bool is_buy = options.clamp_action.has_value() && *options.clamp_action == Action::Buy;
    const bool is_sell = options.clamp_action.has_value() && *options.clamp_action == Action::Sell;
    if (options.limit_down && options.limit_down->is_positive() && !is_buy) {
        const Px ld = snap_tw_price(*options.limit_down, etf, Round::Ceil).px();
        if (snapped < ld) snapped = ld;
    }
    if (options.limit_up && options.limit_up->is_positive() && !is_sell) {
        const Px lu = snap_tw_price(*options.limit_up, etf, Round::Floor).px();
        if (snapped > lu) snapped = lu;
    }
    return core::round_to(snapped, 2, Round::HalfEven);
}

Px round_us_price(Px price, Round mode) { return core::round_to(price, 2, mode); }

}  // namespace gt::market
