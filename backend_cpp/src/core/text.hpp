// GridTrader route C - small text helpers with exact Python semantics where parity matters.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace gt::core::text {

// Python str.strip() on UTF-8 text: removes leading / trailing code points for which str.isspace() is True
// (ASCII \t\n\v\f\r space, U+001C..U+001F, U+0085, U+00A0, U+1680, U+2000..U+200A, U+2028, U+2029, U+202F,
// U+205F, U+3000).  Invalid UTF-8 is never stripped.
std::string_view py_strip(std::string_view utf8) noexcept;
bool is_py_space(char32_t cp) noexcept;

// ASCII-only case mapping (non-ASCII bytes are copied unchanged).
std::string ascii_lower(std::string_view s);
std::string ascii_upper(std::string_view s);
bool contains(std::string_view haystack, std::string_view needle) noexcept;
bool all_ascii_digits(std::string_view s) noexcept;  // non-empty and [0-9]+
bool valid_utf8(std::string_view s) noexcept;

// M4-Fix-2 (P1-16 / P2-35): longest prefix of `s` that is at most `max_bytes` bytes long and never ends inside a
// UTF-8 sequence: when the cut lands on a continuation byte (0x80..0xBF) it backs up to the lead byte of that code
// point and drops the whole (incomplete) character.  Valid UTF-8 in -> valid UTF-8 out.
std::string_view truncate_utf8(std::string_view s, std::size_t max_bytes) noexcept;
// Same, counted in code points (Telegram's 4096-character message limit): at most `max_code_points` code points.
std::string_view truncate_utf8_code_points(std::string_view s, std::size_t max_code_points) noexcept;

// M5-Fix P2-10: `s` as VALID UTF-8 for strict JSON (order notes, events, broker status): every byte that does not start
// a well-formed UTF-8 sequence (a localized Windows ANSI / CP950 OS error text, a cut multi-byte character, an
// overlong form, a surrogate) becomes U+FFFD; valid input is returned unchanged.  Never throws on bad input.
std::string sanitize_utf8(std::string_view s);

// Masks a real broker account id for UI/API/alert display while retaining prefix + last 4 chars (e.g. "S-****1234").
// When raw_id is empty, returns prefix + fallback (e.g. "S-CONNECTED").
std::string mask_broker_account_id(std::string_view prefix, std::string_view raw_id,
                                   std::string_view empty_fallback = "CONNECTED");

// Scrubs secrets, certificate/key file paths, Taiwan National IDs, raw S-/H- broker account numbers, key=value
// credential pairs, and Telegram bot tokens from error/alert text before storage or third-party egress.
std::string sanitize_sensitive_text(std::string_view s, const std::vector<std::string_view>& extra_secrets = {});

// D11-P2-03: maps internal order status keys (e.g. "pending_submit", "unknown", "needs_review") to Traditional Chinese.
std::string order_status_zh(std::string_view status_key);

// D11-P2-03: translates raw broker / RPC / SDK exceptions into plain, secret-scrubbed Traditional Chinese for UI & alerts.
// Pass allow_retry_hint=false for ambiguous/unknown-outcome order submission paths so UI/alerts NEVER claim automatic re-submission.
std::string user_facing_broker_error(std::string_view raw, bool allow_retry_hint = true);

}  // namespace gt::core::text
