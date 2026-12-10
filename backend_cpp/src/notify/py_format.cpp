// GridTrader route C - Python value semantics for the Telegram formatter (see py_format.hpp).
#include "notify/py_format.hpp"

#include "core/fixed.hpp"
#include "core/text.hpp"

#include <limits>
#include <optional>

namespace gt::notify::py {
namespace {

const std::string kCtx = "notify";

std::uint64_t magnitude(std::int64_t v) noexcept {
    return v < 0 ? static_cast<std::uint64_t>(-(v + 1)) + 1U : static_cast<std::uint64_t>(v);
}

std::string group_digits(const std::string& digits) {
    std::string out;
    out.reserve(digits.size() + digits.size() / 3 + 1);
    const std::size_t lead = digits.size() % 3 == 0 ? 3 : digits.size() % 3;
    out.append(digits, 0, lead);
    for (std::size_t i = lead; i < digits.size(); i += 3) {
        out.push_back(',');
        out.append(digits, i, 3);
    }
    return out;
}

// Byte length of the valid UTF-8 code point at s[i] (0 = invalid sequence).
std::size_t utf8_len_at(std::string_view s, std::size_t i) noexcept {
    const auto b0 = static_cast<unsigned char>(s[i]);
    std::size_t len = 0;
    char32_t v = 0;
    if (b0 < 0x80U) return 1;
    if ((b0 & 0xE0U) == 0xC0U) {
        len = 2;
        v = b0 & 0x1FU;
    } else if ((b0 & 0xF0U) == 0xE0U) {
        len = 3;
        v = b0 & 0x0FU;
    } else if ((b0 & 0xF8U) == 0xF0U) {
        len = 4;
        v = b0 & 0x07U;
    } else {
        return 0;
    }
    if (i + len > s.size()) return 0;
    for (std::size_t k = 1; k < len; ++k) {
        const auto b = static_cast<unsigned char>(s[i + k]);
        if ((b & 0xC0U) != 0x80U) return 0;
        v = (v << 6) | (b & 0x3FU);
    }
    if ((len == 2 && v < 0x80U) || (len == 3 && v < 0x800U) || (len == 4 && (v < 0x10000U || v > 0x10FFFFU)) ||
        (v >= 0xD800U && v <= 0xDFFFU)) {
        return 0;
    }
    return len;
}

std::string repr_str(std::string_view s) {
    static constexpr char kHex[] = "0123456789abcdef";
    const bool has_single = s.find('\'') != std::string_view::npos;
    const bool has_double = s.find('"') != std::string_view::npos;
    const char quote = (has_single && !has_double) ? '"' : '\'';
    std::string out(1, quote);
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (ch == '\\') {
            out += "\\\\";
        } else if (ch == quote) {
            out += '\\';
            out += ch;
        } else if (ch == '\n') {
            out += "\\n";
        } else if (ch == '\r') {
            out += "\\r";
        } else if (ch == '\t') {
            out += "\\t";
        } else if (c < 0x20U || c == 0x7FU) {
            out += "\\x";
            out += kHex[c >> 4U];
            out += kHex[c & 0x0FU];
        } else {
            out += ch;
        }
    }
    out += quote;
    return out;
}

std::string float_str(const Json& v) {
    try {
        return storage::codec::python_float_repr(storage::codec::number_to_raw(v, 8, {}, kCtx), 8);
    } catch (const std::exception&) {
        return v.dump();  // beyond the 8-decimal fixed-point range (never emitted by the engine)
    }
}

std::string repr(const Json& v) {
    if (v.is_string()) return repr_str(v.get_ref<const std::string&>());
    if (v.is_array()) {
        std::string out = "[";
        bool first = true;
        for (const auto& e : v) {
            if (!first) out += ", ";
            first = false;
            out += repr(e);
        }
        return out + "]";
    }
    if (v.is_object()) {
        std::string out = "{";
        bool first = true;
        for (const auto& [k, e] : v.items()) {
            if (!first) out += ", ";
            first = false;
            out += repr_str(k) + ": " + repr(e);
        }
        return out + "}";
    }
    return str(&v);
}

// Python int(str): surrounding whitespace, an optional sign, digits with single '_' separators.
std::optional<std::int64_t> parse_py_int(std::string_view text) {
    std::string_view s = core::text::py_strip(text);
    bool negative = false;
    if (!s.empty() && (s.front() == '+' || s.front() == '-')) {
        negative = s.front() == '-';
        s.remove_prefix(1);
    }
    if (s.empty()) return std::nullopt;
    constexpr std::uint64_t kMax = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    std::uint64_t acc = 0;
    bool prev_digit = false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '_') {
            if (!prev_digit || i + 1 >= s.size()) return std::nullopt;
            prev_digit = false;
            continue;
        }
        if (c < '0' || c > '9') return std::nullopt;
        const auto d = static_cast<std::uint64_t>(c - '0');
        acc = acc > (kMax - d) / 10U ? kMax : acc * 10U + d;
        prev_digit = true;
    }
    const auto value = static_cast<std::int64_t>(acc);
    return negative ? -value : value;
}

// float(x) of a truthy value as (raw at `places` decimals, negative sign).  false where Python raises.
bool float_raw(const Json& v, int places, std::int64_t& raw, bool& neg) {
    if (v.is_boolean()) {  // float(True) == 1.0 (False is falsy and never reaches here)
        raw = core::pow10(places);
        neg = false;
        return true;
    }
    if (v.is_number_unsigned()) {
        const auto u = v.get<std::uint64_t>();
        if (u > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) return false;
        raw = core::checked_mul(static_cast<std::int64_t>(u), core::pow10(places));
        neg = false;
        return true;
    }
    if (v.is_number_integer()) {
        const auto i = v.get<std::int64_t>();
        raw = core::checked_mul(i, core::pow10(places));
        neg = i < 0;
        return true;
    }
    if (v.is_number_float()) {
        // CPython formats the exact binary value rounded half-even (dtoa mode 3) == round_like_python.
        raw = storage::codec::round_like_python(v, places, places, kCtx);
        neg = v < 0;  // f"{-0.004:.2f}" keeps the sign: "-0.00"
        return true;
    }
    if (v.is_string()) {
        const std::string_view s = core::text::py_strip(v.get_ref<const std::string&>());
        if (s.empty()) return false;
        try {
            const Json n = storage::codec::parse_json(s);
            return n.is_number() && float_raw(n, places, raw, neg);
        } catch (const storage::codec::CodecError&) {
            return false;
        }
    }
    return false;
}

}  // namespace

const Json* get(const Json& obj, std::string_view key) noexcept {
    if (!obj.is_object()) return nullptr;
    const auto it = obj.find(key);
    return it == obj.end() ? nullptr : &*it;
}

const Json& dict_or_empty(const Json* v) noexcept {
    static const Json kEmpty = Json::object();
    return (v != nullptr && v->is_object()) ? *v : kEmpty;
}

bool truthy(const Json* v) noexcept {
    if (v == nullptr || v->is_null()) return false;
    if (v->is_boolean()) return v->get<bool>();
    if (v->is_number()) return !(*v == 0);  // 0, 0.0 and -0.0 are falsy (NaN is truthy)
    if (v->is_string()) return !v->get_ref<const std::string&>().empty();
    if (v->is_array() || v->is_object()) return !v->empty();
    return true;
}

const Json* or_(const Json* a, const Json* b) noexcept { return truthy(a) ? a : b; }

std::string str(const Json* v) {
    if (v == nullptr || v->is_null()) return "None";
    if (v->is_string()) return v->get<std::string>();
    if (v->is_boolean()) return v->get<bool>() ? "True" : "False";
    if (v->is_number_unsigned()) return std::to_string(v->get<std::uint64_t>());
    if (v->is_number_integer()) return std::to_string(v->get<std::int64_t>());
    if (v->is_number_float()) return float_str(*v);
    return repr(*v);
}

std::string str_or_empty(const Json* v) { return truthy(v) ? str(v) : std::string(); }

std::string esc(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (const char c : s) {
        if (c == '&') {
            out += "&amp;";
        } else if (c == '<') {
            out += "&lt;";
        } else if (c == '>') {
            out += "&gt;";
        } else {
            out += c;
        }
    }
    return out;
}

std::string esc(const Json* v) {
    if (v == nullptr || v->is_null()) return {};
    return esc(str(v));
}

std::string esc_or(const Json* v, std::string_view def) { return v == nullptr ? esc(def) : esc(v); }

std::string fmt_float(const Json* v, int places, bool grouped_digits, bool plus) {
    std::int64_t raw = 0;
    bool neg = false;
    if (truthy(v)) {
        try {
            if (!float_raw(*v, places, raw, neg)) {
                raw = 0;
                neg = false;
            }
        } catch (const std::exception&) {
            return v->dump();  // beyond the fixed-point range (never emitted by the engine)
        }
    }
    const std::uint64_t mag = magnitude(raw);
    const auto scale = static_cast<std::uint64_t>(core::pow10(places));
    const std::string int_digits = std::to_string(mag / scale);
    std::string out = neg ? "-" : (plus ? "+" : "");
    out += grouped_digits ? group_digits(int_digits) : int_digits;
    if (places > 0) {
        const std::string frac = std::to_string(mag % scale);
        out += '.';
        out.append(static_cast<std::size_t>(places) - frac.size(), '0');
        out += frac;
    }
    return out;
}

std::int64_t to_int(const Json* v, std::int64_t fallback) {
    if (!truthy(v)) return fallback;
    if (v->is_boolean()) return 1;
    if (v->is_number_unsigned()) {
        const auto u = v->get<std::uint64_t>();
        constexpr auto kMax = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        return u > kMax ? std::numeric_limits<std::int64_t>::max() : static_cast<std::int64_t>(u);
    }
    if (v->is_number_integer()) return v->get<std::int64_t>();
    if (v->is_number_float()) {
        try {
            return storage::codec::number_to_raw(*v, 8, {}, kCtx) / core::pow10(8);  // truncates toward zero
        } catch (const storage::codec::CodecError&) {
            return fallback;
        }
    }
    if (v->is_string()) return parse_py_int(v->get_ref<const std::string&>()).value_or(fallback);
    return fallback;
}

std::int64_t len(const Json* v) noexcept {
    if (v == nullptr) return 0;
    if (v->is_array() || v->is_object()) return static_cast<std::int64_t>(v->size());
    if (v->is_string()) {
        std::int64_t n = 0;
        for (const char c : v->get_ref<const std::string&>()) {
            if ((static_cast<unsigned char>(c) & 0xC0U) != 0x80U) ++n;
        }
        return n;
    }
    return 0;
}

std::string upper(std::string_view s) { return core::text::ascii_upper(s); }

std::string strip(std::string_view s) { return std::string(core::text::py_strip(s)); }

std::string grouped(std::int64_t n) {
    const std::string digits = group_digits(std::to_string(magnitude(n)));
    return n < 0 ? "-" + digits : digits;
}

std::string signed_int(std::int64_t n) {
    return (n < 0 ? "-" : "+") + std::to_string(magnitude(n));
}

std::string utf8_sanitize(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const std::size_t n = utf8_len_at(s, i);
        if (n == 0) {
            out += "\xEF\xBF\xBD";  // U+FFFD
            ++i;
        } else {
            out.append(s.substr(i, n));
            i += n;
        }
    }
    return out;
}

std::string utf8_prefix(std::string_view s, std::size_t n) {
    std::size_t count = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0U) == 0x80U) continue;
        if (count == n) return std::string(s.substr(0, i));
        ++count;
    }
    return std::string(s);
}

}  // namespace gt::notify::py
