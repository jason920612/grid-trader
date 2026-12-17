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
        if (i == 0 || !is_ascii_alnum(out[i - 1])) {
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
                    while (v_end < out.size() && out[v_end] != quote) {
                        if (out[v_end] == '\\' && v_end + 1 < out.size()) ++v_end;
                        ++v_end;
                    }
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

std::string order_status_zh(std::string_view status_key) {
    const std::string k = ascii_lower(py_strip(status_key));
    if (k == "pending_submit") return "待確認送單";
    if (k == "unknown") return "狀態不明";
    if (k == "needs_review") return "待人工核對";
    if (k == "submitted") return "已送出掛單";
    if (k == "partially_filled") return "部分成交";
    if (k == "filled") return "已成交";
    if (k == "cancel_pending") return "撤單處理中";
    if (k == "cancelled") return "已撤銷";
    if (k == "rejected") return "已拒單";
    if (k == "expired") return "已過期";
    if (k == "failed") return "委託失敗";
    return "未確認狀態";
}

namespace {

void strip_keys_clause(std::string& s) {
    for (const std::pair<std::string_view, std::string_view> pair :
         std::array<std::pair<std::string_view, std::string_view>, 2>{
             {{"（keys=[", "）"}, {"(keys=[", ")"}}}) {
        std::size_t pos = 0;
        while ((pos = s.find(pair.first, pos)) != std::string::npos) {
            const std::size_t end = s.find(pair.second, pos + pair.first.size());
            if (end == std::string::npos) break;
            s.erase(pos, end - pos + pair.second.size());
        }
    }
    if (const std::size_t kpos = s.find("keys=["); kpos != std::string::npos) {
        const std::size_t end = s.find(']', kpos);
        if (end != std::string::npos) s.erase(kpos, end - kpos + 1);
    }
}

bool has_non_ascii(std::string_view s) noexcept {
    for (const char ch : s) {
        if (static_cast<unsigned char>(ch) >= 0x80U) return true;
    }
    return false;
}

std::string extract_zh_detail(std::string_view s) {
    const std::size_t colon = s.find(':');
    if (colon == std::string_view::npos) return {};
    const std::string_view tail = py_strip(s.substr(colon + 1));
    if (!tail.empty() && has_non_ascii(tail) && !contains(tail, "P2P/v:") && !contains(tail, "keys=[")) {
        return std::string(truncate_utf8_code_points(tail, 80));
    }
    return {};
}

}  // namespace

std::string user_facing_broker_error(std::string_view raw, bool allow_retry_hint) {
    std::string s = sanitize_sensitive_text(py_strip(raw));
    if (s.empty()) return {};
    strip_keys_clause(s);
    const std::string low = ascii_lower(s);
    if (contains(low, "systemmaintenance")) {
        const std::string det = extract_zh_detail(s);
        return det.empty() ? std::string(allow_retry_hint ? "券商系統維護中，請稍候系統自動恢復" : "券商系統維護中")
                           : ("券商系統維護中：" + det);
    }
    if (contains(low, "caexpirederror") || contains(low, "caerror")) {
        return "永豐 CA 憑證已過期或驗證異常，請至設定更新憑證後重新連線";
    }
    if (contains(low, "session_not_found") || contains(low, "autherror") || contains(low, "tokenerror") ||
        contains(low, "token_stale") || contains(low, "x-shioaji-instance") || contains(low, "relogin_failed") ||
        contains(low, "sidecar_exit")) {
        return "券商連線工作階段已失效或已重啟，系統將自動重新連線並對帳";
    }
    if (contains(low, "haltcoverage")) {
        return "永豐美股停牌覆蓋自動同步中，待恢復後將自動重試";
    }
    if (contains(low, "orderoutcomeunknownerror")) {
        return "券商未回傳明確下單結果（已鎖定待自動對帳，切勿重複送單）";
    }
    if (contains(low, "code: 502") || contains(low, "http 502") || contains(low, "detail: gtra") ||
        contains(low, "servererror")) {
        return allow_retry_hint ? "永豐券商伺服器暫時回應異常（502），系統將自動重試恢復" : "永豐券商伺服器暫時回應異常（502）";
    }
    if (contains(low, "http 429") || (contains(low, "429") && contains(low, "rate"))) {
        return allow_retry_hint ? "永豐券商請求頻率暫時受限（429），系統將自動稍後重試" : "永豐券商請求頻率暫時受限（429）";
    }
    if (contains(low, "timeout") || contains(low, "timed out") || contains(low, "sdk_timeout")) {
        return allow_retry_hint ? "永豐券商連線回應逾時，系統將自動重試" : "永豐券商連線回應逾時";
    }
    if (contains(low, "rpc error code=")) {
        return allow_retry_hint ? "券商通訊暫時異常，系統將自動重試" : "券商通訊暫時異常";
    }
    replace_literal(s, "settlements RPC", "券商未交割明細查詢");
    replace_literal(s, "settlements 查詢異常", "券商未交割明細查詢異常");
    replace_literal(s, "settlements 查詢失敗", "券商未交割明細查詢失敗");
    replace_literal(s, "回傳 null", "回傳空白資料");
    if (!has_non_ascii(s) &&
        (contains(low, "p2p/v:") || contains(low, "traceback") || contains(low, "exception") ||
         contains(low, "error:") || contains(low, "http "))) {
        return allow_retry_hint ? "永豐券商暫時回應異常，系統將自動重試" : "永豐券商暫時回應異常";
    }
    return std::string(truncate_utf8_code_points(py_strip(s), 140));
}

}  // namespace gt::core::text
