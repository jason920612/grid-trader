// GridTrader route C - JSON / REAL codec foundation (see codec_common.hpp).  Policy-whitelisted float boundary.
#include "storage/codec_common.hpp"

#include "core/text.hpp"

#include <bit>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>

#include <sqlite3.h>

namespace gt::storage::codec {
namespace {

constexpr double kTwo53 = 9007199254740992.0;

void check_bounds(double d, const Bounds& b, const std::string& ctx) {
    if (b.ge && !(d >= *b.ge)) throw CodecError(ctx + ": input should be greater than or equal to bound");
    if (b.gt && !(d > *b.gt)) throw CodecError(ctx + ": input should be greater than bound");
    if (b.le && !(d <= *b.le)) throw CodecError(ctx + ": input should be less than or equal to bound");
    if (b.lt && !(d < *b.lt)) throw CodecError(ctx + ": input should be less than bound");
}

std::string shortest(double d, std::chars_format fmt) {
    char buf[512];
    const auto r = std::to_chars(buf, buf + sizeof(buf), d, fmt);
    if (r.ec != std::errc()) throw CodecError("float out of the representable range");
    return std::string(buf, r.ptr);
}

std::int64_t int_of(const Json& v, const std::string& ctx) {
    if (v.is_number_unsigned()) {
        const auto u = v.get<std::uint64_t>();
        if (u > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            throw CodecError(ctx + ": integer out of int64 range");
        }
        return static_cast<std::int64_t>(u);
    }
    return v.get<std::int64_t>();
}

// 128-bit helpers for exact binary rounding.
struct U128 {
    std::uint64_t hi{0}, lo{0};
};
U128 shr(U128 v, int s) {
    if (s <= 0) return v;
    if (s >= 128) return {};
    if (s >= 64) return {0, v.hi >> (s - 64)};
    return {v.hi >> s, (v.lo >> s) | (v.hi << (64 - s))};
}
U128 low_bits(U128 v, int s) {  // v mod 2^s
    if (s >= 128) return v;
    if (s >= 64) return {v.hi & ((s == 64) ? 0U : ((std::uint64_t{1} << (s - 64)) - 1U)), v.lo};
    return {0, v.lo & ((std::uint64_t{1} << s) - 1U)};
}
int cmp(U128 a, U128 b) {
    if (a.hi != b.hi) return a.hi < b.hi ? -1 : 1;
    if (a.lo != b.lo) return a.lo < b.lo ? -1 : 1;
    return 0;
}
U128 pow2(int s) {  // 0 <= s < 128
    return s >= 64 ? U128{std::uint64_t{1} << (s - 64), 0} : U128{0, std::uint64_t{1} << s};
}

}  // namespace

Json parse_json(std::string_view text, int max_depth) {
    int depth = 0;
    bool in_str = false;
    bool esc = false;
    for (const char c : text) {
        if (in_str) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') in_str = false;
        } else if (c == '"') {
            in_str = true;
        } else if (c == '[' || c == '{') {
            if (++depth > max_depth) throw CodecError("JSON nesting deeper than " + std::to_string(max_depth));
        } else if (c == ']' || c == '}') {
            --depth;
        }
    }
    try {
        return Json::parse(text.begin(), text.end());
    } catch (const nlohmann::json::exception& e) {
        throw CodecError(std::string("invalid JSON: ") + e.what());
    }
}

std::string dump_json(const Json& j) { return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::strict); }

std::string python_json_dumps(const Json& j) {
    if (j.is_object()) {
        std::string out = "{";
        bool first = true;
        for (const auto& [k, v] : j.items()) {
            if (!first) out += ", ";
            first = false;
            out += dump_json(Json(k));
            out += ": ";
            out += python_json_dumps(v);
        }
        return out + "}";
    }
    if (j.is_array()) {
        std::string out = "[";
        bool first = true;
        for (const auto& v : j) {
            if (!first) out += ", ";
            first = false;
            out += python_json_dumps(v);
        }
        return out + "]";
    }
    return dump_json(j);
}

std::int64_t number_to_raw(const Json& v, int decimals, const Bounds& b, const std::string& ctx) {
    if (v.is_boolean() || !v.is_number()) throw CodecError(ctx + ": input should be a valid number");
    if (v.is_number_integer()) {
        const std::int64_t i = int_of(v, ctx);
        check_bounds(static_cast<double>(i), b, ctx);
        try {
            return core::checked_mul(i, core::pow10(decimals));
        } catch (const core::FixedOverflow&) {
            throw CodecError(ctx + ": number out of fixed-point range");
        }
    }
    const double d = v.get<double>();
    if (!std::isfinite(d)) throw CodecError(ctx + ": input should be a finite number");
    check_bounds(d, b, ctx);
    const auto raw = core::parse_scaled(shortest(d, std::chars_format::fixed), decimals, core::Round::HalfEven);
    if (!raw) throw CodecError(ctx + ": number out of fixed-point range");
    return *raw;
}

std::int64_t round_like_python(const Json& v, int ndigits, int decimals, const std::string& ctx) {
    if (v.is_boolean() || !v.is_number()) throw CodecError(ctx + ": input should be a valid number");
    if (v.is_number_integer()) return number_to_raw(v, decimals, {}, ctx);
    const double d = v.get<double>();
    if (!std::isfinite(d)) throw CodecError(ctx + ": input should be a finite number");
    const auto bits = std::bit_cast<std::uint64_t>(d);
    const bool negative = (bits >> 63) != 0;
    const auto biased = static_cast<int>((bits >> 52) & 0x7FFU);
    const std::uint64_t frac = bits & ((std::uint64_t{1} << 52) - 1U);
    const std::uint64_t m = biased == 0 ? frac : (frac | (std::uint64_t{1} << 52));
    const int e = biased == 0 ? -1074 : biased - 1075;
    // d * 10^n = m * 10^n * 2^e, rounded half-even (CPython float.__round__ is exact on the binary value).
    const auto p10 = static_cast<std::uint64_t>(core::pow10(ndigits));
    const core::wide::U128 prod = core::wide::mul_64x64(m, p10);
    U128 num{prod.hi, prod.lo};
    std::int64_t q = 0;
    if (e >= 0) {
        if (e > 10 || num.hi != 0 || (num.lo >> (63 - e)) != 0) throw CodecError(ctx + ": number too large");
        q = static_cast<std::int64_t>(num.lo << e);
    } else {
        const int s = -e;
        const U128 quo = shr(num, s);
        if (quo.hi != 0 || quo.lo > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() - 1)) {
            throw CodecError(ctx + ": number too large");
        }
        q = static_cast<std::int64_t>(quo.lo);
        if (s < 128) {
            const U128 rem = low_bits(num, s);
            const int c = cmp(rem, pow2(s - 1));
            if (c > 0 || (c == 0 && (q % 2) == 1)) ++q;
        }
    }
    if (negative) q = -q;
    try {
        return core::checked_mul(q, core::pow10(decimals - ndigits));
    } catch (const core::FixedOverflow&) {
        throw CodecError(ctx + ": number out of fixed-point range");
    }
}

double raw_to_double(std::int64_t raw, int decimals) {
    const auto scale = static_cast<double>(core::pow10(decimals));
    const auto as_double = static_cast<double>(raw);
    if (as_double > -kTwo53 && as_double < kTwo53) return as_double / scale;  // exact operands: correctly rounded
    const std::string text = core::format_scaled(raw, decimals);
    return std::strtod(text.c_str(), nullptr);  // correctly rounded decimal -> double
}

Json raw_to_json(std::int64_t raw, int decimals) { return Json(raw_to_double(raw, decimals)); }

int compare_number_literal(const Json& v, std::string_view literal) {
    if (v.is_boolean() || !v.is_number()) throw CodecError("input should be a valid number");
    const std::string lit(literal);
    char* end = nullptr;
    const double bound = std::strtod(lit.c_str(), &end);
    if (end == lit.c_str() || !std::isfinite(bound)) throw CodecError("invalid bound literal " + lit);
    double d = 0;
    if (v.is_number_integer()) {
        const std::int64_t i = int_of(v, "bound");
        const bool integral_bound = lit.find_first_of(".eE") == std::string::npos;
        if (integral_bound) {
            const std::int64_t b = std::strtoll(lit.c_str(), nullptr, 10);
            return i < b ? -1 : (i > b ? 1 : 0);
        }
        d = static_cast<double>(i);
    } else {
        d = v.get<double>();
    }
    if (!std::isfinite(d)) throw CodecError("input should be a finite number");
    return d < bound ? -1 : (d > bound ? 1 : 0);
}

bool is_fractional_number(const Json& v) {
    if (!v.is_number_float()) return false;
    const double d = v.get<double>();
    return std::isfinite(d) && d != std::trunc(d);
}

std::string python_float_repr(std::int64_t raw, int decimals) {
    const double d = raw_to_double(raw, decimals);
    if (d == 0.0) return "0.0";
    const std::string sci = shortest(d, std::chars_format::scientific);
    const auto epos = sci.find('e');
    const int exp10 = std::atoi(sci.c_str() + epos + 1);
    if (exp10 < -4 || exp10 >= 16) return sci;  // Python repr switches to exponent form outside [1e-4, 1e16)
    std::string fixed = shortest(d, std::chars_format::fixed);
    if (fixed.find('.') == std::string::npos) fixed += ".0";
    return fixed;
}

void bind_real(SqliteStmt& st, int index, std::int64_t raw, int decimals) {
    const int rc = sqlite3_bind_double(st.raw(), index, raw_to_double(raw, decimals));
    if (rc != SQLITE_OK) throw SqliteError(rc, "sqlite bind REAL #" + std::to_string(index));
}

std::int64_t column_real(const SqliteStmt& st, int col, int decimals, const std::string& ctx) {
    const int type = sqlite3_column_type(st.raw(), col);
    if (type == SQLITE_FLOAT) return number_to_raw(Json(sqlite3_column_double(st.raw(), col)), decimals, {}, ctx);
    if (type == SQLITE_INTEGER) {
        return number_to_raw(Json(static_cast<std::int64_t>(sqlite3_column_int64(st.raw(), col))), decimals, {}, ctx);
    }
    throw CodecError(ctx + ": REAL column holds a non-numeric value");
}

// ------------------------------------------------------------------------------------------------- Reader
Reader::Reader(const Json& j, std::string ctx) : j_(j), ctx_(std::move(ctx)) {
    if (!j_.is_object()) throw CodecError(ctx_ + ": input should be an object");
}

const Json* Reader::raw(const char* key) const {
    const auto it = j_.find(key);
    return it == j_.end() ? nullptr : &*it;
}

void Reader::fail(const char* key, const std::string& why) const { throw CodecError(ctx_ + "." + key + ": " + why); }

std::string Reader::str(const char* key) const {
    const Json* v = raw(key);
    if (v == nullptr) fail(key, "field required");
    if (!v->is_string()) fail(key, "input should be a valid string");
    return v->get<std::string>();
}

std::string Reader::str(const char* key, std::string def) const {
    const Json* v = raw(key);
    if (v == nullptr) return def;
    if (!v->is_string()) fail(key, "input should be a valid string");
    return v->get<std::string>();
}

std::optional<std::string> Reader::opt_str(const char* key) const {
    const Json* v = raw(key);
    if (v == nullptr || v->is_null()) return std::nullopt;
    if (!v->is_string()) fail(key, "input should be a valid string");
    return v->get<std::string>();
}

bool Reader::boolean(const char* key, bool def) const {
    const Json* v = raw(key);
    if (v == nullptr) return def;
    if (!v->is_boolean()) fail(key, "input should be a valid boolean");
    return v->get<bool>();
}

std::optional<bool> Reader::opt_bool(const char* key) const {
    const Json* v = raw(key);
    if (v == nullptr || v->is_null()) return std::nullopt;
    if (!v->is_boolean()) fail(key, "input should be a valid boolean");
    return v->get<bool>();
}

std::int64_t Reader::integer(const char* key) const {
    const Json* v = raw(key);
    if (v == nullptr) fail(key, "field required");
    return integer(key, 0);
}

std::int64_t Reader::integer(const char* key, std::int64_t def, const Bounds& b) const {
    const Json* v = raw(key);
    if (v == nullptr) return def;
    const std::string ctx = ctx_ + "." + key;
    if (v->is_boolean() || !v->is_number()) fail(key, "input should be a valid integer");
    std::int64_t out = 0;
    if (v->is_number_integer()) {
        out = int_of(*v, ctx);
    } else {  // lax mode: an integral float is accepted
        const double d = v->get<double>();
        if (!std::isfinite(d) || std::trunc(d) != d || d < -9.2e18 || d > 9.2e18) {
            fail(key, "input should be a valid integer, got a number with a fractional part");
        }
        out = static_cast<std::int64_t>(d);
    }
    check_bounds(static_cast<double>(out), b, ctx);
    return out;
}

std::optional<std::int64_t> Reader::opt_int(const char* key) const {
    const Json* v = raw(key);
    if (v == nullptr || v->is_null()) return std::nullopt;
    return integer(key, 0);
}

std::optional<Shares> Reader::opt_shares(const char* key) const {
    const auto v = opt_int(key);
    if (!v) return std::nullopt;
    return Shares::of(*v);
}

std::vector<std::string> Reader::str_list(const char* key) const {
    const Json* v = raw(key);
    if (v == nullptr) return {};
    if (!v->is_array()) fail(key, "input should be a valid list");
    std::vector<std::string> out;
    for (const auto& e : *v) {
        if (!e.is_string()) fail(key, "list items should be strings");
        out.push_back(e.get<std::string>());
    }
    return out;
}

// ------------------------------------------------------------------------------------------------- Writer
Writer& Writer::str(const char* key, std::string_view v) {
    j_[key] = std::string(v);
    return *this;
}
Writer& Writer::opt_str(const char* key, const std::optional<std::string>& v) {
    j_[key] = v ? Json(*v) : Json(nullptr);
    return *this;
}
Writer& Writer::boolean(const char* key, bool v) {
    j_[key] = v;
    return *this;
}
Writer& Writer::opt_bool(const char* key, const std::optional<bool>& v) {
    j_[key] = v ? Json(*v) : Json(nullptr);
    return *this;
}
Writer& Writer::integer(const char* key, std::int64_t v) {
    j_[key] = v;
    return *this;
}
Writer& Writer::opt_int(const char* key, const std::optional<std::int64_t>& v) {
    j_[key] = v ? Json(*v) : Json(nullptr);
    return *this;
}
Writer& Writer::opt_shares(const char* key, const std::optional<Shares>& v) {
    j_[key] = v ? Json(v->count()) : Json(nullptr);
    return *this;
}
Writer& Writer::str_list(const char* key, const std::vector<std::string>& v) {
    Json a = Json::array();
    for (const auto& s : v) a.push_back(s);
    j_[key] = std::move(a);
    return *this;
}
Writer& Writer::value(const char* key, Json v) {
    j_[key] = std::move(v);
    return *this;
}

std::optional<std::string> normalize_symbol(std::string_view raw) {
    const std::string up = core::text::ascii_upper(raw);
    const std::string_view s = core::text::py_strip(up);
    if (s.empty() || s.size() > 12) return std::nullopt;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        const bool alnum = (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!(alnum || (i > 0 && (c == '.' || c == '-')))) return std::nullopt;
    }
    return std::string(s);
}

}  // namespace gt::storage::codec
