// GridTrader route C - M4-C1 Telegram notifier: Python value semantics used by the formatter port of
// backend/notifier.py (dict.get / truthiness / str() / html.escape / f"{float(x or 0):,.2f}" / int(x or 0)).
//
// Fixed point only (no binary floats in src/notify): a JSON float is read through the whitelisted codec boundary
// (storage::codec::round_like_python / number_to_raw / python_float_repr), so f"{x:.2f}" rounds the exact binary
// value half-even exactly like CPython's dtoa, and str(x) prints the shortest repr.
// Documented approximations (values the C++ engine never emits): str() of a float with more than 8 decimals or
// beyond the fixed-point range, int() of a float within 5e-9 below an integer, repr() of non-ASCII container
// strings, str.upper() of non-ASCII letters, and Python's ValueError / TypeError on malformed values (read as 0).
#pragma once

#include "storage/codec_common.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace gt::notify::py {

using Json = storage::codec::Json;

// dict.get(key): nullptr when `obj` is not an object or the key is absent (absent != an explicit JSON null).
[[nodiscard]] const Json* get(const Json& obj, std::string_view key) noexcept;
// `obj.get(key) or {}` for dict-valued fields: a falsy or non-object value reads as an empty dict.
[[nodiscard]] const Json& dict_or_empty(const Json* v) noexcept;
// bool(x): nullptr (absent), None, False, 0, 0.0, -0.0, "", [] and {} are falsy.
[[nodiscard]] bool truthy(const Json* v) noexcept;
// `a or b`
[[nodiscard]] const Json* or_(const Json* a, const Json* b) noexcept;

// str(x): None -> "None", True -> "True", 12.5 -> "12.5", containers -> repr().  nullptr reads as None.
[[nodiscard]] std::string str(const Json* v);
// str(x or "")
[[nodiscard]] std::string str_or_empty(const Json* v);

// html.escape(s, quote=False): & < > only (quotes are kept).
[[nodiscard]] std::string esc(std::string_view s);
// notifier.esc(x) = html.escape(str(x if x is not None else "")): None / absent -> "".
[[nodiscard]] std::string esc(const Json* v);
// esc(d.get(key, default)): `def` is used only when the key is ABSENT (an explicit null still escapes to "").
[[nodiscard]] std::string esc_or(const Json* v, std::string_view def);

// f"{float(x or 0):{'+' if plus}{',' if grouped}.{places}f}" (places 0..8).
[[nodiscard]] std::string fmt_float(const Json* v, int places, bool grouped = false, bool plus = false);
// int(x or fallback): ints exact, floats truncated toward zero, numeric strings parsed, True -> 1.
[[nodiscard]] std::int64_t to_int(const Json* v, std::int64_t fallback = 0);
// len(x) for the `len(ev.get("legs") or [])` fallbacks (lists / dicts: items, strings: code points).
[[nodiscard]] std::int64_t len(const Json* v) noexcept;

// str.upper() (ASCII letters) and str.strip() (Python whitespace set).
[[nodiscard]] std::string upper(std::string_view s);
[[nodiscard]] std::string strip(std::string_view s);
// f"{n:,}" and f"{n:+d}"
[[nodiscard]] std::string grouped(std::int64_t n);
[[nodiscard]] std::string signed_int(std::int64_t n);

// Replaces invalid UTF-8 sequences with U+FFFD (Python bytes.decode(errors="replace")).
[[nodiscard]] std::string utf8_sanitize(std::string_view s);
// s[:n] on code points (s must be valid UTF-8).
[[nodiscard]] std::string utf8_prefix(std::string_view s, std::size_t n);

}  // namespace gt::notify::py
