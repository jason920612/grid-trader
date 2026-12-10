// GridTrader route C - text helpers (see text.hpp).
#include "core/text.hpp"

#include <algorithm>
#include <array>

namespace gt::core::text {
namespace {

// Decodes one UTF-8 code point at s[i]; returns its byte length (0 = invalid).
std::size_t decode_at(std::string_view s, std::size_t i, char32_t& cp) noexcept {
    const auto b0 = static_cast<unsigned char>(s[i]);
    std::size_t len = 0;
    char32_t v = 0;
    if (b0 < 0x80U) {
        cp = b0;
        return 1;
    }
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
    cp = v;
    return len;
}

}  // namespace

bool is_py_space(char32_t cp) noexcept {
    return (cp >= 0x09U && cp <= 0x0DU) || (cp >= 0x1CU && cp <= 0x20U) || cp == 0x85U || cp == 0xA0U ||
           cp == 0x1680U || (cp >= 0x2000U && cp <= 0x200AU) || cp == 0x2028U || cp == 0x2029U || cp == 0x202FU ||
           cp == 0x205FU || cp == 0x3000U;
}

std::string_view py_strip(std::string_view s) noexcept {
    std::size_t begin = 0;
    while (begin < s.size()) {
        char32_t cp = 0;
        const std::size_t n = decode_at(s, begin, cp);
        if (n == 0 || !is_py_space(cp)) break;
        begin += n;
    }
    std::size_t end = s.size();
    while (end > begin) {
        std::size_t start = end - 1;
        while (start > begin && (static_cast<unsigned char>(s[start]) & 0xC0U) == 0x80U && end - start < 4) --start;
        char32_t cp = 0;
        const std::size_t n = decode_at(s, start, cp);
        if (n == 0 || start + n != end || !is_py_space(cp)) break;
        end = start;
    }
    return s.substr(begin, end - begin);
}

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string ascii_upper(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}

bool contains(std::string_view haystack, std::string_view needle) noexcept {
    return haystack.find(needle) != std::string_view::npos;
}

bool all_ascii_digits(std::string_view s) noexcept {
    if (s.empty()) return false;
    for (const char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

bool valid_utf8(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size()) {
        char32_t cp = 0;
        const std::size_t n = decode_at(s, i, cp);
        if (n == 0) return false;
        i += n;
    }
    return true;
}

namespace {
constexpr bool is_continuation(char c) noexcept { return (static_cast<unsigned char>(c) & 0xC0U) == 0x80U; }
}  // namespace

std::string_view truncate_utf8(std::string_view s, std::size_t max_bytes) noexcept {
    if (s.size() <= max_bytes) return s;
    std::size_t cut = max_bytes;
    // s[cut] is the first dropped byte: a continuation byte means the code point straddles the cut, so back up to
    // (and drop) its lead byte.  A UTF-8 sequence has at most 3 continuation bytes; invalid runs stop there.
    for (int steps = 0; cut > 0 && steps < 4 && is_continuation(s[cut]); ++steps) --cut;
    return s.substr(0, cut);
}

std::string_view truncate_utf8_code_points(std::string_view s, std::size_t max_code_points) noexcept {
    std::size_t count = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (is_continuation(s[i])) continue;
        if (count == max_code_points) return s.substr(0, i);
        ++count;
    }
    return s;
}

std::string sanitize_utf8(std::string_view s) {
    if (valid_utf8(s)) return std::string(s);  // the common case: one scan, one copy
    std::string out;
    out.reserve(s.size() + 16);
    std::size_t i = 0;
    while (i < s.size()) {
        char32_t cp = 0;
        const std::size_t n = decode_at(s, i, cp);
        if (n == 0) {
            out += "\xEF\xBF\xBD";  // U+FFFD REPLACEMENT CHARACTER, one per invalid byte
            ++i;
            continue;
        }
        out.append(s.substr(i, n));
        i += n;
    }
    return out;
}

namespace {

constexpr bool is_ascii_alpha(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}
constexpr bool is_ascii_digit(char c) noexcept { return c >= '0' && c <= '9'; }
constexpr bool is_ascii_alnum(char c) noexcept { return is_ascii_alpha(c) || is_ascii_digit(c); }
constexpr bool is_token_sep(char c) noexcept {
    const auto u = static_cast<unsigned char>(c);
    return u <= 0x20U || c == '\'' || c == '"' || c == '<' || c == '>' || c == '(' || c == ')' || c == '[' ||
           c == ']' || c == '{' || c == '}' || c == ',' || c == ';' || c == '=';
}

void replace_literal(std::string& out, std::string_view needle, std::string_view repl) {
    if (needle.empty()) return;
    std::size_t pos = 0;
    while ((pos = out.find(needle, pos)) != std::string::npos) {
        out.replace(pos, needle.size(), repl);
        pos += repl.size();
    }
}

bool has_sensitive_path_marker(std::string_view tok) {
    const std::string low = ascii_lower(tok);
    if (contains(low, ".gridtrader_secret")) return true;
    static constexpr std::array<std::string_view, 9> kExts{
        ".pfx", ".p12", ".ppk", ".key", ".pem", ".enc", ".cer", ".crt", ".env"};
    for (const std::string_view ext : kExts) {
        if (low.size() >= ext.size() && low.compare(low.size() - ext.size(), ext.size(), ext) == 0) return true;
    }
    return false;
}

void redact_sensitive_paths(std::string& out) {
    std::size_t i = 0;
    while (i < out.size()) {
        if (is_token_sep(out[i])) {
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < out.size() && !is_token_sep(out[j])) ++j;
        std::size_t end = j;
        while (end > i && (out[end - 1] == '.' || out[end - 1] == ':')) --end;
        const std::string_view tok(out.data() + i, end - i);
        if (tok.size() >= 4 && has_sensitive_path_marker(tok)) {
            constexpr std::string_view kRepl = "[REDACTED_PATH]";
            out.replace(i, end - i, kRepl);
            i += kRepl.size();
            continue;
        }
        i = j;
    }
}

void redact_kv_secrets(std::string& out) {
    static constexpr std::array<std::string_view, 12> kKeys{
        "api_key",   "secret_key", "ca_passwd", "ca_password", "ca_path",      "person_id",
        "bot_token", "master_key", "signing_key", "access_pin", "password",    "passwd"};
    const std::string low = ascii_lower(out);
    std::string res;
    res.reserve(out.size());
    std::size_t i = 0;
    while (i < out.size()) {
        bool matched = false;
        if (i == 0 || (!is_ascii_alnum(out[i - 1]) && out[i - 1] != '_')) {
            for (const std::string_view key : kKeys) {
                if (i + key.size() >= out.size()) continue;
                if (low.compare(i, key.size(), key) != 0) continue;
                std::size_t p = i + key.size();
                if (p < out.size() && (out[p] == '"' || out[p] == '\'')) ++p;
                while (p < out.size() && (out[p] == ' ' || out[p] == '\t')) ++p;
                if (p >= out.size() || (out[p] != '=' && out[p] != ':')) continue;
                const char sep = out[p++];
                while (p < out.size() && (out[p] == ' ' || out[p] == '\t')) ++p;
                const char quote = (p < out.size() && (out[p] == '"' || out[p] == '\'')) ? out[p++] : '\0';
                std::size_t v_end = p;
                if (quote != '\0') {
                    while (v_end < out.size() && out[v_end] != quote) ++v_end;
                    if (v_end < out.size()) ++v_end;
                } else {
                    while (v_end < out.size() && !is_token_sep(out[v_end])) ++v_end;
                }
                res.append(out.data() + i, key.size());
                res.push_back(sep);
                res += "[REDACTED]";
                i = v_end;
                matched = true;
                break;
            }
        }
        if (!matched) res.push_back(out[i++]);
    }
    out = std::move(res);
}

void redact_patterns(std::string& out) {
    // 1) Telegram bot token: bot<6+ digits>:<16+ token chars>
    std::size_t pos = 0;
    while ((pos = out.find("bot", pos)) != std::string::npos) {
        if (pos > 0 && is_ascii_alnum(out[pos - 1])) {
            pos += 3;
            continue;
        }
        std::size_t d = pos + 3;
        while (d < out.size() && is_ascii_digit(out[d])) ++d;
        if (d - (pos + 3) >= 6 && d < out.size() && out[d] == ':') {
            std::size_t t = d + 1;
            while (t < out.size() && (is_ascii_alnum(out[t]) || out[t] == '_' || out[t] == '-')) ++t;
            if (t - (d + 1) >= 16) {
                constexpr std::string_view kRepl = "bot[REDACTED]";
                out.replace(pos, t - pos, kRepl);
                pos += kRepl.size();
                continue;
            }
        }
        pos += 3;
    }
    // 2) Taiwan National ID / ARC: [A-Z][1289]\d{8}
    for (std::size_t i = 0; i + 10 <= out.size();) {
        const bool left_ok = i == 0 || !is_ascii_alnum(out[i - 1]);
        const bool right_ok = (i + 10 == out.size()) || !is_ascii_alnum(out[i + 10]);
        if (left_ok && right_ok && out[i] >= 'A' && out[i] <= 'Z' &&
            (out[i + 1] == '1' || out[i + 1] == '2' || out[i + 1] == '8' || out[i + 1] == '9')) {
            bool digits = true;
            for (std::size_t k = 2; k < 10; ++k) digits = digits && is_ascii_digit(out[i + k]);
            if (digits) {
                constexpr std::string_view kRepl = "[REDACTED_ID]";
                out.replace(i, 10, kRepl);
                i += kRepl.size();
                continue;
            }
        }
        ++i;
    }
    // 3) Raw Sinopac S- / H- broker account numbers (5..16 alnum chars with >= 4 digits)
    for (std::size_t i = 0; i + 7 <= out.size();) {
        const bool left_ok = i == 0 || !is_ascii_alnum(out[i - 1]);
        if (left_ok && (out[i] == 'S' || out[i] == 'H') && out[i + 1] == '-') {
            std::size_t j = i + 2;
            std::size_t digit_count = 0;
            while (j < out.size() && is_ascii_alnum(out[j])) {
                if (is_ascii_digit(out[j])) ++digit_count;
                ++j;
            }
            const std::size_t len = j - (i + 2);
            if (len >= 5 && len <= 16 && digit_count >= 4) {
                const std::string masked = mask_broker_account_id(std::string_view(out.data() + i, 2),
                                                                  std::string_view(out.data() + i + 2, len));
                out.replace(i, j - i, masked);
                i += masked.size();
                continue;
            }
        }
        ++i;
    }
}

}  // namespace

std::string mask_broker_account_id(std::string_view prefix, std::string_view raw_id, std::string_view empty_fallback) {
    const std::string_view trimmed = py_strip(raw_id);
    if (trimmed.empty()) return std::string(prefix) + std::string(empty_fallback);
    if (trimmed.size() <= 4) return std::string(prefix) + "****";
    return std::string(prefix) + "****" + std::string(trimmed.substr(trimmed.size() - 4));
}

std::string sanitize_sensitive_text(std::string_view s, const std::vector<std::string_view>& extra_secrets) {
    if (s.empty()) return {};
    std::string out(s);
    if (!extra_secrets.empty()) {
        std::vector<std::string_view> needles;
        needles.reserve(extra_secrets.size());
        for (const std::string_view sec : extra_secrets) {
            const std::string_view t = py_strip(sec);
            if (t.size() >= 4) needles.push_back(t);
        }
        std::sort(needles.begin(), needles.end(),
                  [](std::string_view a, std::string_view b) { return a.size() > b.size(); });
        for (const std::string_view n : needles) replace_literal(out, n, "[REDACTED]");
    }
    redact_sensitive_paths(out);
    redact_kv_secrets(out);
    redact_patterns(out);
    return out;
}

}  // namespace gt::core::text
