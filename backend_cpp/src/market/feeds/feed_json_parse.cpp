// GridTrader route C - exact JSON boundary of the free feeds (see feed_json_parse.hpp).  WHITELISTED for binary
// float (cmake/check_no_double_in_engine.py): the ONLY doubles of the feed layer live here, and none escapes.
#include "market/feeds/feed_json_parse.hpp"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <set>
#include <string>
#include <vector>

namespace gt::feeds {
namespace {

class ExactSax {
public:
    using Dom = nlohmann::detail::json_sax_dom_parser<FeedJson>;
    ExactSax(FeedJson& root, int max_depth) : dom_(root, false), max_depth_(max_depth) {}

    bool null() { return dom_.null(); }
    bool boolean(bool v) { return dom_.boolean(v); }
    bool number_integer(FeedJson::number_integer_t v) { return dom_.number_integer(v); }
    bool number_unsigned(FeedJson::number_unsigned_t v) { return dom_.number_unsigned(v); }
    bool number_float(FeedJson::number_float_t /*binary value never used*/, const FeedJson::string_t& text) {
        FeedJson::string_t exact = text;  // the source spelling, e.g. "183.27000427246094"
        return dom_.string(exact);
    }
    bool string(FeedJson::string_t& v) { return dom_.string(v); }
    bool binary(FeedJson::binary_t& v) { return dom_.binary(v); }
    bool start_object(std::size_t n) {
        if (++depth_ > max_depth_) return false;
        obj_keys_.emplace_back();
        return dom_.start_object(n);
    }
    bool key(FeedJson::string_t& k) {
        // P1-14: reject duplicate JSON object keys (ambiguous wire fields fail closed instead of last-wins).
        if (!obj_keys_.empty() && !obj_keys_.back().insert(k).second) {
            error_ = "duplicate JSON key: " + k;
            return false;
        }
        return dom_.key(k);
    }
    bool end_object() {
        --depth_;
        if (!obj_keys_.empty()) obj_keys_.pop_back();
        return dom_.end_object();
    }
    bool start_array(std::size_t n) { return ++depth_ <= max_depth_ && dom_.start_array(n); }
    bool end_array() {
        --depth_;
        return dom_.end_array();
    }
    bool parse_error(std::size_t pos, const std::string& /*token*/, const nlohmann::detail::exception& ex) {
        error_ = std::string(ex.what()) + " at byte " + std::to_string(pos);
        return false;
    }
    [[nodiscard]] const std::string& error() const noexcept { return error_; }
    [[nodiscard]] bool too_deep() const noexcept { return depth_ > max_depth_; }

private:
    Dom dom_;
    int max_depth_;
    int depth_{0};
    std::vector<std::set<std::string>> obj_keys_;
    std::string error_;
};

bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

// "[+-]?digits[.digits][e[+-]digits]" -> plain "[-]digits[.digits]" (no exponent).  nullopt on anything else.
std::optional<std::string> plain_decimal(std::string_view s) {
    if (s.empty() || s.size() > 64) return std::nullopt;
    std::size_t i = 0;
    std::string sign;
    if (s[i] == '+' || s[i] == '-') {
        if (s[i] == '-') sign = "-";
        ++i;
    }
    std::string whole, frac;
    while (i < s.size() && is_digit(s[i])) whole.push_back(s[i++]);
    if (i < s.size() && s[i] == '.') {
        ++i;
        while (i < s.size() && is_digit(s[i])) frac.push_back(s[i++]);
    }
    if (whole.empty() && frac.empty()) return std::nullopt;
    long exp = 0;
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
        ++i;
        bool neg = false;
        if (i < s.size() && (s[i] == '+' || s[i] == '-')) neg = s[i++] == '-';
        std::string ed;
        while (i < s.size() && is_digit(s[i])) ed.push_back(s[i++]);
        if (ed.empty() || ed.size() > 4) return std::nullopt;
        exp = std::stol(ed) * (neg ? -1 : 1);
    }
    if (i != s.size()) return std::nullopt;
    std::string digits = whole + frac;
    const long point = static_cast<long>(whole.size()) + exp;
    if (point < -40 || point > 40) return std::nullopt;
    std::string ip, fp;
    if (point <= 0) {
        ip = "0";
        fp = std::string(static_cast<std::size_t>(-point), '0') + digits;
    } else if (static_cast<std::size_t>(point) >= digits.size()) {
        ip = digits + std::string(static_cast<std::size_t>(point) - digits.size(), '0');
    } else {
        ip = digits.substr(0, static_cast<std::size_t>(point));
        fp = digits.substr(static_cast<std::size_t>(point));
    }
    while (ip.size() > 1 && ip.front() == '0') ip.erase(0, 1);
    while (!fp.empty() && fp.back() == '0') fp.pop_back();
    if (ip == "0" && fp.empty()) return std::string("0");
    return sign + ip + (fp.empty() ? std::string() : "." + fp);
}

std::optional<double> to_double(std::string_view text) {
    const auto plain = plain_decimal(text);
    if (!plain) return std::nullopt;
    char* end = nullptr;
    const double d = std::strtod(plain->c_str(), &end);  // "C" locale (never changed by GridTrader)
    if (end == nullptr || *end != '\0' || !std::isfinite(d)) return std::nullopt;
    return d;
}

}  // namespace

FeedJson parse_feed_json(std::string_view text, int max_depth) {
    FeedJson root;
    ExactSax sax(root, max_depth);
    const bool ok = FeedJson::sax_parse(text.begin(), text.end(), &sax);
    if (!ok || root.is_discarded()) {
        throw FeedParseError(sax.too_deep() ? "feed JSON nested too deeply"
                                            : "feed JSON parse error: " + (sax.error().empty() ? "invalid" : sax.error()));
    }
    return root;
}

std::optional<std::string> number_text(const FeedJson& v) {
    if (v.is_number_integer()) {
        return v.is_number_unsigned() ? std::to_string(v.get<std::uint64_t>()) : std::to_string(v.get<std::int64_t>());
    }
    if (v.is_string()) {
        const std::string& s = v.get_ref<const std::string&>();
        std::size_t b = 0, e = s.size();
        while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
        while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
        if (b == e) return std::nullopt;
        return s.substr(b, e - b);
    }
    return std::nullopt;
}

bool py_float_is_finite(std::string_view text) { return to_double(text).has_value(); }

std::optional<core::Px> py_round_px(std::string_view text, int places) {
    if (places < 0 || places > 4) return std::nullopt;
    const auto d = to_double(text);
    if (!d) return std::nullopt;
    char buf[400];
    // to_chars(fixed, precision) == printf("%.*f"): round-half-even on the double's EXACT binary value == CPython round
    const auto res = std::to_chars(buf, buf + sizeof(buf), *d, std::chars_format::fixed, places);
    if (res.ec != std::errc()) return std::nullopt;
    const auto px = core::parse_px(std::string_view(buf, static_cast<std::size_t>(res.ptr - buf)));
    if (!px) return std::nullopt;
    return *px;
}

std::optional<core::Px> exact_px(std::string_view text) {
    const auto plain = plain_decimal(text);
    if (!plain) return std::nullopt;
    const auto px = core::parse_px(*plain, core::Round::HalfEven);
    if (!px) return std::nullopt;
    return *px;
}

std::optional<core::Ratio> exact_ratio(std::string_view text) {
    const auto plain = plain_decimal(text);
    if (!plain) return std::nullopt;
    const auto r = core::parse_ratio(*plain, core::Round::HalfEven);
    if (!r) return std::nullopt;
    return *r;
}

std::optional<std::int64_t> py_int_of_float(std::string_view text) {
    const auto d = to_double(text);
    if (!d) return std::nullopt;
    const double t = std::trunc(*d);
    if (t >= 9.2e18 || t <= -9.2e18) return std::nullopt;
    return static_cast<std::int64_t>(t);
}

}  // namespace gt::feeds
