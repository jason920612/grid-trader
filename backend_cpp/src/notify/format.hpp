// GridTrader route C - M4-C1 Telegram notifier: HTML message formatting (exact port of backend/notifier.py
// format_event_telegram_html / _format_event_body / esc / _ACCOUNT_BADGE_MAP / _broker_check_place, plus the
// main.py texts the C++ engine routes through events or calls directly).
//
// Phase 20 market-semantic isolation comes from the account id exactly like notifier.py: a TW account
// (paper_tw / shioaji_tw_sim / shioaji_tw_live) reads NT$ / 台幣 / 台股 / 08:30 ROD, a US account reads $ / 美元 /
// 美股 / 正規盤; paper accounts never claim a broker (模擬撮合 / 模擬委託), simulated cash is 模擬交割戶, live accounts
// get the 🔴 badge and IBKR the 🟣 badge.  Every dynamic value is HTML-escaped (& < > only, quote=False).
// No binary floats: JSON numbers are formatted through the fixed-point codec boundary (see py_format.hpp).
#pragma once

#include "core/enums.hpp"
#include "engine/engine_types.hpp"
#include "storage/codec_common.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gt::notify {

using Json = storage::codec::Json;

// notifier.esc / html.escape(s, quote=False)
[[nodiscard]] std::string esc(std::string_view s);

// notifier.format_event_telegram_html.  `ev` is the flat event dict ("event" kind + payload keys, optional
// "account_id" / "account_label").  std::nullopt = not alert-worthy (unknown kind, non-object, empty body).
// Besides every notifier.py kind it renders the C++ engine kinds whose Python texts live in main.py:
//   kill_switch_engaged   "<b>[🛑 帳號急停已啟動]</b> 已處理在途單：已撤 N 筆、撤單確認中 N 筆、失敗 N 筆" from
//                         payload "sweep" {cancelled, cancel_pending, failed}; "persisted": false adds one failure
//                         and the DB-flag warning (optional "persist_error" detail); "\n⚠️ 警告：..." when any error
//   kill_switch_released  "<b>[✅ 帳號急停已解除]</b> 此帳號恢復監控與交易。"
//   cash_reconciled       "<b>[券商資金自動對齊]</b> {message}" only when "message" is non-empty and the event is not
//                         a manual / applied bank sync (payload without "manual_bank_sync": Python never pushes those)
// These three use main.py's _account_badge_prefix (DEFAULT_ACCOUNT_LABELS) instead of _ACCOUNT_BADGE_MAP.
[[nodiscard]] std::optional<std::string> format_event_telegram_html(const Json& ev);
// main.py enqueue_telegram_events: "account_id" / "account_label" are injected only when missing or falsy (an
// empty label is never injected).  The kind is payload "event" (ev.type when the payload has no "event" key).
[[nodiscard]] std::optional<std::string> format_event_telegram_html(const engine::EngineEvent& ev,
                                                                    core::BrokerType account, std::string_view label);
// Every kind format_event_telegram_html renders (sorted).
[[nodiscard]] const std::vector<std::string>& supported_event_kinds();

// backend/database.py DEFAULT_ACCOUNT_LABELS ("美股紙上模擬", "永豐美股模擬", "永豐美股實盤", "IBKR", "台股紙上模擬", ...).
[[nodiscard]] std::string_view default_account_label(core::BrokerType account) noexcept;
// main.py _account_badge_prefix: "<b>【{label}】</b>\n" with 🔴 for shioaji_live / shioaji_tw_live and 🟣 for ibkr;
// a blank label falls back to DEFAULT_ACCOUNT_LABELS (the account id itself when unknown).
[[nodiscard]] std::string account_badge_prefix(std::string_view account_id, std::string_view label);
[[nodiscard]] std::string account_badge_prefix(core::BrokerType account, std::string_view label);

// POST /api/telegram/test text.
[[nodiscard]] std::string format_test_message_html(core::BrokerType account, std::string_view label);
// C++-only startup push (modelled on main.py's monitor-recovered text).
[[nodiscard]] std::string format_startup_html(core::BrokerType account, std::string_view label);
// main.py _format_reconcile_mismatch_telegram_html on the reconcile_positions() result.
[[nodiscard]] std::string format_reconcile_mismatch_html(core::BrokerType account, std::string_view label,
                                                         const Json& recon);
// main.py "[✅ 券商 API 對帳已恢復一致]" (sent when a previously reported mismatch clears).
[[nodiscard]] std::string format_reconcile_recovered_html(core::BrokerType account, std::string_view label,
                                                          const Json& recon);
// main.py "[券商資金自動對齊] {cash.message}" (reconcile cash auto-sync).
[[nodiscard]] std::string format_cash_auto_synced_html(core::BrokerType account, std::string_view label,
                                                       std::string_view message);

}  // namespace gt::notify
