// GridTrader route C - THE binary-float boundary of the free market-data feeds.
//
// Yahoo / TWSE / TPEx / FinMind JSON carries prices as JSON floating numbers.  parse_feed_json() parses with a
// SAX handler that replaces every non-integer JSON number by a JSON STRING holding its exact source text
// ("612.4199829101562"), so nothing downstream ever sees a binary float: callers convert that text to fixed point
// exactly (core::parse_px / parse_scaled) or with py_round_px() when the Python code does round(float(x), n).
//
// feed_json_parse.cpp is the single whitelisted file (cmake/check_no_double_in_engine.py) allowed to touch
// `double`: Python's round(float(text), n) is reproduced bit-exactly (correctly rounded strtod, then round-half-even
// on the double's exact binary value via std::to_chars), e.g. round(2.675, 2) == 2.67 like CPython.
#pragma once

#include "core/fixed.hpp"

#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace gt::feeds {

using FeedJson = nlohmann::ordered_json;

class FeedParseError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Throws FeedParseError on malformed JSON or nesting deeper than max_depth.  Floats -> exact-text strings.
FeedJson parse_feed_json(std::string_view text, int max_depth = 64);

// Decimal text of a JSON value: integer -> digits, exact-float string -> as is, numeric string -> stripped text.
std::optional<std::string> number_text(const FeedJson& v);
// "[+-]?digits[.digits][e[+-]digits]" -> plain "[-]digits[.digits]" without exponent ("-0.0" -> "0").
std::optional<std::string> plain_decimal(std::string_view s);

// Python float(text) is finite (accepts the same plain / scientific spellings; "nan", "inf" -> false).
bool py_float_is_finite(std::string_view text);
// Python round(float(text), places) -> Px (places <= 4).  nullopt when not a finite number.
std::optional<core::Px> py_round_px(std::string_view text, int places = 2);
// Exact decimal (no binary float) at Px precision, half-even beyond 4 decimals; accepts exponents ("1.5e2").
std::optional<core::Px> exact_px(std::string_view text);
// Exact decimal at Ratio precision (8 decimals, half-even).
std::optional<core::Ratio> exact_ratio(std::string_view text);
// Python int(float(text)) (truncation toward zero), for volumes such as "Trading_Volume": 12345.0.
std::optional<std::int64_t> py_int_of_float(std::string_view text);

}  // namespace gt::feeds
