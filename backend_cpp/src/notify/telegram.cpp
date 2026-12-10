// GridTrader route C - M4-C1 Telegram Bot API client (see telegram.hpp).
#include "notify/telegram.hpp"

#include "core/crypto.hpp"
#include "core/fixed.hpp"
#include "core/text.hpp"
#include "notify/py_format.hpp"

#include <algorithm>
#include <thread>
#include <vector>

namespace gt::notify {
namespace {

using Json = storage::codec::Json;

constexpr std::int64_t kRetryAfterDeferMs = 5'000;    // retry_after > 5 s -> worker requeue
constexpr std::int64_t kRetryAfterCapMs = 120'000;    // min(retry_after, 120)
constexpr std::int64_t kHttpBackoffCapMs = 5'000;     // min(wait_sec, 5.0)
constexpr std::int64_t kTransportBackoffCapMs = 3'000;  // min(0.8 * 2 ** attempt, 3.0)

bool permanent_status(int status) noexcept { return status == 400 || status == 401 || status == 403 || status == 404; }

std::int64_t backoff_ms(int attempt) noexcept {  // 0.8 s * 2 ** attempt
    return std::int64_t{800} << std::min(attempt, 20);
}

bool starts_with(std::string_view s, std::string_view p) noexcept { return s.substr(0, p.size()) == p; }

// libcurl phase messages of CURLE_OPERATION_TIMEDOUT before any byte of the request was sent.
bool connect_phase_timeout(std::string_view err) noexcept {
    return starts_with(err, "Resolving timed out") || starts_with(err, "Connection timed out") ||
           starts_with(err, "connect timeout") || starts_with(err, "name lookup timed out");
}

// float((resp.json().get("parameters") or {}).get("retry_after") or 0) in milliseconds (0 when unparsable).
std::int64_t parse_retry_after_ms(const std::string& body) {
    try {
        const Json j = storage::codec::parse_json(body);
        const Json* params = py::get(j, "parameters");
        if (!py::truthy(params) || !params->is_object()) return 0;
        const Json* ra = py::get(*params, "retry_after");
        if (!py::truthy(ra)) return 0;
        if (ra->is_boolean()) return 1000;
        if (ra->is_number()) return storage::codec::number_to_raw(*ra, 3, {}, "telegram.retry_after");
        if (ra->is_string()) {
            const auto v = core::parse_scaled(core::text::py_strip(ra->get_ref<const std::string&>()), 3, core::Round::HalfEven);
            return v ? *v : 0;
        }
    } catch (const std::exception&) {
        return 0;
    }
    return 0;
}

void replace_all(std::string& s, std::string_view needle) {
    if (needle.empty()) return;
    for (std::size_t p = s.find(needle); p != std::string::npos; p = s.find(needle, p + kRedacted.size())) {
        s.replace(p, needle.size(), kRedacted);
    }
}

std::string lower_hex_escapes(std::string s) {
    for (std::size_t i = 0; i + 2 < s.size(); ++i) {
        if (s[i] != '%') continue;
        for (std::size_t k = i + 1; k <= i + 2; ++k) {
            if (s[k] >= 'A' && s[k] <= 'F') s[k] = static_cast<char>(s[k] - 'A' + 'a');
        }
    }
    return s;
}

// A message that may carry remote / transport text: valid UTF-8, token scrubbed.
std::string clean(std::string_view text, std::string_view token) { return redact_token(py::utf8_sanitize(text), token); }

std::size_t code_points(std::string_view s) noexcept {
    std::size_t n = 0;
    for (const char c : s) n += (static_cast<unsigned char>(c) & 0xC0U) != 0x80U ? 1U : 0U;
    return n;
}

// Closing tags ("</b>") of the elements still open at the end of `html` (innermost first).
std::string closing_tags(std::string_view html) {
    std::vector<std::string> open;
    for (std::size_t p = html.find('<'); p != std::string_view::npos; p = html.find('<', p + 1)) {
        const std::size_t end = html.find('>', p);
        if (end == std::string_view::npos) break;
        std::string_view tag = html.substr(p + 1, end - p - 1);
        const bool closing = !tag.empty() && tag.front() == '/';
        if (closing) tag.remove_prefix(1);
        const bool self_closing = !tag.empty() && tag.back() == '/';
        const std::size_t name_end = tag.find_first_of(" \t\r\n/");
        const std::string name(tag.substr(0, name_end));
        if (name.empty() || self_closing) continue;
        if (!closing) {
            open.push_back(name);
            continue;
        }
        for (auto it = open.rbegin(); it != open.rend(); ++it) {
            if (*it == name) {
                open.erase(std::next(it).base(), open.end());
                break;
            }
        }
    }
    std::string out;
    for (auto it = open.rbegin(); it != open.rend(); ++it) out += "</" + *it + ">";
    return out;
}

std::string request_body(std::string_view chat_id, std::string_view text) {
    Json j = Json::object();
    j["chat_id"] = std::string(chat_id);
    j["text"] = cap_telegram_html(text);  // M4-Fix-2 P2-35: never over the Bot API 4096-character limit
    j["parse_mode"] = "HTML";
    j["disable_web_page_preview"] = true;
    return j.dump(-1, ' ', false, Json::error_handler_t::replace);
}

bool do_sleep(const SleepFn& sleep, std::int64_t ms) {
    const std::chrono::milliseconds d{std::max<std::int64_t>(ms, 0)};
    if (sleep) return sleep(d);
    std::this_thread::sleep_for(d);
    return true;
}

}  // namespace

std::string cap_telegram_html(std::string_view html, std::size_t max_code_points) {
    if (code_points(html) <= max_code_points) return std::string(html);
    constexpr std::string_view kEllipsis = "\xE2\x80\xA6";  // U+2026, one code point
    if (max_code_points == 0) return {};
    std::size_t budget = max_code_points - 1;
    for (;;) {
        std::string_view cut = core::text::truncate_utf8_code_points(html, budget);
        // never end inside a tag ("<b", "</b") or an entity ("&am"): drop the partial markup
        if (const auto lt = cut.rfind('<'); lt != std::string_view::npos && cut.find('>', lt) == std::string_view::npos) {
            cut = cut.substr(0, lt);
        }
        if (const auto amp = cut.rfind('&'); amp != std::string_view::npos && cut.find(';', amp) == std::string_view::npos) {
            cut = cut.substr(0, amp);
        }
        std::string out(cut);
        out += kEllipsis;
        out += closing_tags(cut);
        const std::size_t n = code_points(out);
        if (n <= max_code_points) return out;
        const std::size_t over = n - max_code_points;  // the closing tags did not fit: shrink the text part
        if (budget == 0) return std::string(core::text::truncate_utf8_code_points(kEllipsis, max_code_points));
        budget = budget > over ? budget - over : 0;
    }
}

bool credentials_configured(const TelegramCredentials& c) noexcept {
    return !core::text::py_strip(c.bot_token).empty() && !core::text::py_strip(c.chat_id).empty();
}

std::string redact_token(std::string_view text, std::string_view token) {
    std::string out(text);
    const std::string_view tok = core::text::py_strip(token);
    if (tok.empty()) return out;
    const std::string quoted = feeds::url_quote(tok, "");
    std::vector<std::string> needles{std::string(tok), quoted, lower_hex_escapes(quoted)};
    if (const auto colon = tok.find(':'); colon != std::string_view::npos && tok.size() - colon - 1 >= 8) {
        needles.emplace_back(tok.substr(colon + 1));
    }
    std::sort(needles.begin(), needles.end(), [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    for (const auto& n : needles) replace_all(out, n);
    return out;
}

SendResult send_telegram_message_detailed(feeds::IHttpClient& http, const TelegramCredentials& creds,
                                          std::string_view html_text, const SleepFn& sleep, int max_attempts,
                                          const std::atomic<bool>* cancel_flag, int total_timeout_ms_override) {
    std::string token(core::text::py_strip(creds.bot_token));
    const core::crypto::WipeOnExit<std::string> wipe_token(token);
    const std::string chat_id(core::text::py_strip(creds.chat_id));
    if (token.empty() || chat_id.empty()) return {false, std::string(kNotConfiguredMessage), false, 0};

    feeds::HttpRequestSpec req;
    req.method = "POST";
    // The token is %-encoded into the path (a valid "123:AA-_x" token is unchanged) so it can never alter the URL.
    req.url = std::string(kTelegramApiBase) + "/bot" + feeds::url_quote(token, ":") + "/sendMessage";
    const core::crypto::WipeOnExit<std::string> wipe_url(req.url);
    req.headers = {{"Content-Type", "application/json"}};
    req.body = request_body(chat_id, html_text);
    const int eff_total = total_timeout_ms_override > 0 ? total_timeout_ms_override : kTelegramTotalTimeoutMs;
    req.connect_timeout_ms = std::min(kTelegramConnectTimeoutMs, eff_total);
    req.total_timeout_ms = eff_total;
    req.max_body_bytes = kTelegramMaxBodyBytes;
    req.cancel_flag = cancel_flag;

    const int attempts = std::max(max_attempts, 1);
    std::string last_err = "Telegram 發送失敗";
    std::int64_t last_retry_after = 0;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        feeds::HttpResult res;
        std::string thrown;
        bool threw = false;
        try {
            res = http.perform(req);
        } catch (const std::exception& e) {
            threw = true;
            thrown = e.what();
        } catch (...) {
            threw = true;
            thrown = "unknown error";
        }
        if (!threw && res.outcome == feeds::HttpOutcome::Ok) {
            if (res.status == 200) return {true, std::string(kSentMessage), false, 0};
            // resp.text[:160] - redacted BEFORE truncation so a cut can never leave part of the token behind
            const std::string err =
                "Telegram API 回傳 " + std::to_string(res.status) + ": " + py::utf8_prefix(clean(res.body, token), 160);
            if (permanent_status(res.status)) return {false, err, false, 0};
            last_err = err;
            std::int64_t retry_after = 0;
            if (res.status == 429) {
                retry_after = parse_retry_after_ms(res.body);
                if (retry_after > kRetryAfterDeferMs) return {false, last_err, true, std::min(retry_after, kRetryAfterCapMs)};
                last_retry_after = std::max<std::int64_t>(retry_after, 0);
            }
            if (attempt < attempts - 1) {
                const std::int64_t wait = retry_after > 0 ? retry_after : backoff_ms(attempt);
                if (!do_sleep(sleep, std::min(wait, kHttpBackoffCapMs))) break;
            }
            continue;
        }
        if (!threw && res.outcome == feeds::HttpOutcome::Timeout && !connect_phase_timeout(res.error)) {
            return {false, "Telegram 讀取回應逾時（避免重複通知已中止重試）：" + clean(res.error, token), false, 0};
        }
        // transport error, exception, connect-phase timeout or an oversized (non-Telegram) response
        last_err = "Telegram 發送異常：" + clean(threw ? thrown : res.error, token);
        if (attempt < attempts - 1 && !do_sleep(sleep, std::min(backoff_ms(attempt), kTransportBackoffCapMs))) break;
    }
    return {false, last_err, true, last_retry_after};
}

}  // namespace gt::notify
