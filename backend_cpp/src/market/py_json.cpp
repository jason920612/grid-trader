// GridTrader route C - Python-semantics JSON helpers (see py_json.hpp).
#include "market/py_json.hpp"

#include "core/text.hpp"

namespace gt::market::pyjson {
namespace {
const Json kNull{};
}

bool truthy(const Json& v) noexcept {
    switch (v.type()) {
        case Json::value_t::null:
        case Json::value_t::discarded:
            return false;
        case Json::value_t::boolean:
            return v.get_ref<const Json::boolean_t&>();
        case Json::value_t::number_integer:
            return v.get_ref<const Json::number_integer_t&>() != 0;
        case Json::value_t::number_unsigned:
            return v.get_ref<const Json::number_unsigned_t&>() != 0;
        case Json::value_t::number_float:
        {
            std::string t = v.dump();
            if (!t.empty() && t[0] == '-') t.erase(0, 1);
            return py_float_positive(t);
        }
        case Json::value_t::string:
            return !v.get_ref<const Json::string_t&>().empty();
        case Json::value_t::array:
        case Json::value_t::object:
        case Json::value_t::binary:
            return !v.empty();
    }
    return false;
}

std::string py_str(const Json& v) {
    switch (v.type()) {
        case Json::value_t::string:
            return v.get_ref<const Json::string_t&>();
        case Json::value_t::null:
        case Json::value_t::discarded:
            return "None";
        case Json::value_t::boolean:
            return v.get_ref<const Json::boolean_t&>() ? "True" : "False";
        case Json::value_t::number_integer:
        case Json::value_t::number_unsigned:
        case Json::value_t::number_float:
        case Json::value_t::array:
        case Json::value_t::object:
        case Json::value_t::binary:
            return v.dump();
    }
    return v.dump();
}

bool py_float_positive(std::string_view text) noexcept {
    std::string s = core::text::ascii_lower(core::text::py_strip(text));
    bool negative = false;
    std::size_t i = 0;
    if (!s.empty() && (s[0] == '+' || s[0] == '-')) {
        negative = s[0] == '-';
        i = 1;
    }
    const std::string_view body = std::string_view(s).substr(i);
    if (body == "inf" || body == "infinity") return !negative;
    if (body == "nan" || body.empty()) return false;
    bool nonzero = false;
    bool any_digit = false;
    bool seen_dot = false;
    char prev = '\0';
    std::size_t k = 0;
    for (; k < body.size(); ++k) {
        const char c = body[k];
        if (c >= '0' && c <= '9') {
            any_digit = true;
            nonzero = nonzero || c != '0';
        } else if (c == '_') {
            if (!(prev >= '0' && prev <= '9') || k + 1 >= body.size() || body[k + 1] < '0' || body[k + 1] > '9') {
                return false;
            }
        } else if (c == '.' && !seen_dot) {
            seen_dot = true;
        } else {
            break;
        }
        prev = c;
    }
    if (!any_digit) return false;
    if (k < body.size()) {
        if (body[k] != 'e') return false;
        ++k;
        bool exp_negative = false;
        if (k < body.size() && (body[k] == '+' || body[k] == '-')) exp_negative = body[k++] == '-';
        if (k >= body.size()) return false;
        long exp = 0;
        for (; k < body.size(); ++k) {
            if (body[k] < '0' || body[k] > '9') return false;
            if (exp < 100000) exp = exp * 10 + (body[k] - '0');
        }
        if (exp_negative && exp > 400) nonzero = false;  // underflows to 0.0
    }
    return nonzero && !negative;
}

const Json& get(const Json& object, std::string_view key) noexcept {
    if (!object.is_object()) return kNull;
    const auto it = object.find(key);
    return it == object.end() ? kNull : *it;
}

}  // namespace gt::market::pyjson
