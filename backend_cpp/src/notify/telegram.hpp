// GridTrader route C - M4-C1 Telegram Bot API client: exact port of backend/notifier.py
// send_telegram_message_detailed over the vendored feeds::IHttpClient (CurlHttpClient in production: HTTPS only,
// TLS verification on, environment proxies ignored; tests inject a scripted mock).
//
//   POST https://api.telegram.org/bot<token>/sendMessage  {"chat_id", "text", "parse_mode":"HTML",
//   "disable_web_page_preview":true}, connect 3 s / total 9 s.
//   200 -> ok "Telegram 通知發送成功"; 400/401/403/404 -> permanent (never retried);
//   429 -> parameters.retry_after: > 5 s returns at once (retryable, min(retry_after, 120 s)) for the worker to
//          requeue, <= 5 s sleeps retry_after and retries;
//   other HTTP failures -> retry after 0.8 s * 2^attempt (<= 5 s); transport errors -> retry (<= 3 s);
//   a read timeout is NEVER retried (Telegram may already have delivered the alert).  A timeout that libcurl reports
//   in the resolve / connect phase cannot have delivered anything and is retried like httpx.ConnectTimeout.
//   After max_attempts: (false, last error, retryable=true, last retry_after).
//   M4-Fix-2 P2-35: every outgoing text is capped at kTelegramMaxMessageChars code points (cap_telegram_html).
//
// STRICT TOKEN REDACTION: the bot token never leaves this module - every returned message (response bodies, libcurl
// errors, exception texts) is scrubbed of the raw token, its %-encoded form and its secret part (after ':') before it
// is returned, and the request URL is wiped from memory after use.  Nothing here logs.
#pragma once

#include "market/feeds/http_client.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace gt::notify {

struct TelegramCredentials {
    std::string bot_token;
    std::string chat_id;
};
// Both non-blank after Python str.strip() (notifier.py / main.py _enqueue_telegram_nowait).
[[nodiscard]] bool credentials_configured(const TelegramCredentials& c) noexcept;

struct SendResult {
    bool ok{false};
    std::string message;  // Python's Chinese status text, token redacted
    bool retryable{false};
    std::int64_t retry_after_ms{0};
};

// Interruptible wait between attempts: false = interrupted (shutdown) -> no further attempt.  Empty = real sleep.
using SleepFn = std::function<bool(std::chrono::milliseconds)>;

inline constexpr std::string_view kTelegramApiBase = "https://api.telegram.org";
inline constexpr int kTelegramConnectTimeoutMs = 3000;
inline constexpr int kTelegramTotalTimeoutMs = 9000;
inline constexpr std::size_t kTelegramMaxBodyBytes = std::size_t{256} * 1024U;
inline constexpr std::string_view kNotConfiguredMessage = "尚未設定 Telegram Bot Token 或 Chat ID";
inline constexpr std::string_view kSentMessage = "Telegram 通知發送成功";
inline constexpr std::string_view kRedacted = "[REDACTED]";
inline constexpr std::size_t kTelegramMaxMessageChars = 4096;  // Bot API sendMessage text limit

// M4-Fix-2 P2-35: `html` unchanged when it has <= max_code_points code points; otherwise the longest code-point-safe
// prefix that never ends inside a tag ("<...") or an entity ("&...;"), then "…" and the closing tags of every element
// still open (Telegram rejects unbalanced HTML), the whole result <= max_code_points code points.
[[nodiscard]] std::string cap_telegram_html(std::string_view html, std::size_t max_code_points = kTelegramMaxMessageChars);

[[nodiscard]] SendResult send_telegram_message_detailed(feeds::IHttpClient& http, const TelegramCredentials& creds,
                                                        std::string_view html_text, const SleepFn& sleep = {},
                                                        int max_attempts = 3,
                                                        const std::atomic<bool>* cancel_flag = nullptr,
                                                        int total_timeout_ms_override = 0);

// Every occurrence of the token (raw, %-encoded with either hex case) and of its secret part after ':' (when at
// least 8 characters) replaced by "[REDACTED]".  A blank token returns `text` unchanged.
[[nodiscard]] std::string redact_token(std::string_view text, std::string_view token);

}  // namespace gt::notify
