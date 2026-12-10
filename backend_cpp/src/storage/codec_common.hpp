// GridTrader route C - JSON / SQLite-REAL codec foundation.  src/storage/codec_* is the ONLY place in the storage
// layer where binary floats exist (policy whitelist): Python persists floats, the engine sees fixed point only.
//
// float -> fixed point:  the JSON (or REAL) double is rendered as its SHORTEST round-trip decimal (std::to_chars,
//                        fixed notation; identical to Python repr() digits) and rounded HALF-EVEN to the field's
//                        precision with core::parse_scaled's exact sticky-bit rounding (red-team P1-4).
// fixed point -> float:  the correctly rounded double nearest to the decimal value (Python reads it back exactly).
// Python-only float validators that round (`round(float(v), 2)`) use round_like_python(): exact rounding of the
// binary value, which is what CPython's float round() does.
//
// Pydantic parity of the readers: an absent field takes the model default (or is an error when required); JSON null
// is accepted only by Optional fields; int fields accept integral floats (lax mode); float fields accept ints;
// strings / bools / enums are strict.  Unknown keys are ignored (Pydantic's default extra="ignore").
#pragma once

#include "core/enums.hpp"
#include "core/fixed.hpp"
#include "storage/domain_models.hpp"
#include "storage/sqlite.hpp"

#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace gt::storage::codec {

using Json = nlohmann::ordered_json;

class CodecError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Strict parse (RFC 8259, UTF-8 validated by the lexer, nesting depth <= 64).  Throws CodecError.
Json parse_json(std::string_view text, int max_depth = 64);
// Compact UTF-8 dump (non-ASCII kept raw, like Pydantic model_dump_json).
std::string dump_json(const Json& j);
// Python json.dumps(obj, ensure_ascii=False) layout: ", " and ": " separators (kv_store values written by Python).
std::string python_json_dumps(const Json& j);

// Pydantic Field(ge/gt/le/lt) constraints, compared on the original float exactly as Python does.
struct Bounds {
    std::optional<double> ge, gt, le, lt;
};

// value -> raw fixed point (decimals 0..8) with HALF-EVEN on the shortest repr; throws CodecError.
std::int64_t number_to_raw(const Json& v, int decimals, const Bounds& b, const std::string& ctx);
// Python round(float, ndigits) of a JSON number, as raw at `decimals` (ndigits <= decimals).
std::int64_t round_like_python(const Json& v, int ndigits, int decimals, const std::string& ctx);
Json raw_to_json(std::int64_t raw, int decimals);
double raw_to_double(std::int64_t raw, int decimals);
// M4-C2 request validation (float-free callers): sign of float(v) - float(literal), compared exactly like Python /
// Pydantic Field(gt / ge / lt / le) bounds; `literal` is a decimal string ("100", "0.1", "5.0").  Throws CodecError
// when v is not a finite JSON number.
int compare_number_literal(const Json& v, std::string_view literal);
// A JSON float whose value has a non-zero fractional part (Pydantic int_from_float).
bool is_fractional_number(const Json& v);
// repr(float(raw / 10^decimals)) exactly as Python prints it ("612.5", "25.0", "1e-05").
std::string python_float_repr(std::int64_t raw, int decimals);

// SQLite REAL columns.
void bind_real(SqliteStmt& st, int index, std::int64_t raw, int decimals);
std::int64_t column_real(const SqliteStmt& st, int col, int decimals, const std::string& ctx);

template <class E>
std::optional<E> parse_any_enum(std::string_view s) {
    if constexpr (requires { EnumNames<E>::names; }) {
        return enum_from<E>(s);
    } else {
        return core::parse_enum<E>(s);
    }
}
template <class E>
std::string_view any_enum_name(E e) {
    if constexpr (requires { EnumNames<E>::names; }) {
        return enum_name(e);
    } else {
        return core::to_string(e);
    }
}

class Reader {
public:
    Reader(const Json& j, std::string ctx);
    [[nodiscard]] const std::string& ctx() const noexcept { return ctx_; }
    [[nodiscard]] const Json* raw(const char* key) const;  // nullptr when absent
    [[noreturn]] void fail(const char* key, const std::string& why) const;

    std::string str(const char* key) const;  // required
    std::string str(const char* key, std::string def) const;
    std::optional<std::string> opt_str(const char* key) const;
    bool boolean(const char* key, bool def) const;
    std::optional<bool> opt_bool(const char* key) const;
    std::int64_t integer(const char* key) const;
    std::int64_t integer(const char* key, std::int64_t def, const Bounds& b = {}) const;
    std::optional<std::int64_t> opt_int(const char* key) const;
    Shares shares(const char* key) const { return Shares::of(integer(key)); }
    Shares shares(const char* key, std::int64_t def, const Bounds& b = {}) const {
        return Shares::of(integer(key, def, b));
    }
    std::optional<Shares> opt_shares(const char* key) const;
    std::vector<std::string> str_list(const char* key) const;  // default []

    template <class D>
    D dec(const char* key, const Bounds& b = {}) const {  // required
        const Json* v = raw(key);
        if (v == nullptr) fail(key, "field required");
        return D::from_raw(number_to_raw(*v, D::kDecimals, b, ctx_ + "." + key));
    }
    template <class D>
    D dec(const char* key, D def, const Bounds& b = {}) const {
        const Json* v = raw(key);
        if (v == nullptr) return def;
        return D::from_raw(number_to_raw(*v, D::kDecimals, b, ctx_ + "." + key));
    }
    template <class D>
    std::optional<D> opt_dec(const char* key, const Bounds& b = {}) const {
        const Json* v = raw(key);
        if (v == nullptr || v->is_null()) return std::nullopt;
        return D::from_raw(number_to_raw(*v, D::kDecimals, b, ctx_ + "." + key));
    }
    template <class D>
    std::vector<D> dec_list(const char* key, std::vector<D> def) const {
        const Json* v = raw(key);
        if (v == nullptr) return def;
        if (!v->is_array()) fail(key, "must be a list");
        std::vector<D> out;
        for (const auto& e : *v) out.push_back(D::from_raw(number_to_raw(e, D::kDecimals, {}, ctx_ + "." + key)));
        return out;
    }
    template <class E>
    E en(const char* key) const {
        const Json* v = raw(key);
        if (v == nullptr) fail(key, "field required");
        return to_enum<E>(*v, key);
    }
    template <class E>
    E en(const char* key, E def) const {
        const Json* v = raw(key);
        return v == nullptr ? def : to_enum<E>(*v, key);
    }
    template <class E>
    std::optional<E> opt_en(const char* key) const {
        const Json* v = raw(key);
        if (v == nullptr || v->is_null()) return std::nullopt;
        return to_enum<E>(*v, key);
    }

private:
    template <class E>
    E to_enum(const Json& v, const char* key) const {
        if (!v.is_string()) fail(key, "input should be a string literal");
        const auto e = parse_any_enum<E>(v.get_ref<const std::string&>());
        if (!e) fail(key, "unexpected literal '" + v.get<std::string>() + "'");
        return *e;
    }
    const Json& j_;
    std::string ctx_;
};

class Writer {
public:
    Writer() : j_(Json::object()) {}
    Writer& str(const char* key, std::string_view v);
    Writer& opt_str(const char* key, const std::optional<std::string>& v);
    Writer& boolean(const char* key, bool v);
    Writer& opt_bool(const char* key, const std::optional<bool>& v);
    Writer& integer(const char* key, std::int64_t v);
    Writer& opt_int(const char* key, const std::optional<std::int64_t>& v);
    Writer& shares(const char* key, Shares v) { return integer(key, v.count()); }
    Writer& opt_shares(const char* key, const std::optional<Shares>& v);
    Writer& str_list(const char* key, const std::vector<std::string>& v);
    Writer& value(const char* key, Json v);
    template <class D>
    Writer& dec(const char* key, D v) {
        j_[key] = raw_to_json(v.raw(), D::kDecimals);
        return *this;
    }
    template <class D>
    Writer& opt_dec(const char* key, const std::optional<D>& v) {
        j_[key] = v ? raw_to_json(v->raw(), D::kDecimals) : Json(nullptr);
        return *this;
    }
    template <class D>
    Writer& dec_list(const char* key, const std::vector<D>& v) {
        Json a = Json::array();
        for (const D& d : v) a.push_back(raw_to_json(d.raw(), D::kDecimals));
        j_[key] = std::move(a);
        return *this;
    }
    template <class E>
    Writer& en(const char* key, E v) {
        j_[key] = std::string(any_enum_name(v));
        return *this;
    }
    template <class E>
    Writer& opt_en(const char* key, const std::optional<E>& v) {
        j_[key] = v ? Json(std::string(any_enum_name(*v))) : Json(nullptr);
        return *this;
    }
    [[nodiscard]] Json& json() noexcept { return j_; }
    [[nodiscard]] Json take() { return std::move(j_); }

private:
    Json j_;
};

// models._validate_symbol: upper() + strip() then ^[A-Z0-9][A-Z0-9.\-]{0,11}$ (ASCII upper of an ASCII symbol).
std::optional<std::string> normalize_symbol(std::string_view raw);

}  // namespace gt::storage::codec
