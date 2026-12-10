// GridTrader route C - M4-C1 Telegram formatter internals: the Python `ev` view with the Phase 20 locals of
// notifier._format_event_body, and the per-family kind tables (orders / alerts / ETF / main.py texts).
#pragma once

#include "notify/py_format.hpp"

#include <span>
#include <string>
#include <string_view>

namespace gt::notify::detail {

using py::Json;

[[nodiscard]] bool is_tw_id(std::string_view id) noexcept;     // _TW_ACCOUNT_IDS
[[nodiscard]] bool is_live_id(std::string_view id) noexcept;   // _LIVE_ACCOUNT_IDS (ibkr is NOT in it)
[[nodiscard]] bool is_paper_id(std::string_view id) noexcept;  // _PAPER_ACCOUNT_IDS
[[nodiscard]] bool is_sim_id(std::string_view id) noexcept;    // _SIM_ACCOUNT_IDS
// DEFAULT_ACCOUNT_LABELS.get(id, id)
[[nodiscard]] std::string default_label_for_id(std::string_view id);

struct EventView {
    const Json& ev;
    std::string acct_id;  // str(ev.get("account_id") or "").strip()
    bool is_tw{false};
    bool is_paper{false};
    std::string_view cur{};             // "NT$" / "$"
    std::string_view ccy_zh{};          // 台幣 / 美元
    std::string_view mkt_zh{};          // 台股 / 美股
    std::string_view broker_zh{};       // 模擬撮合 / 券商
    std::string_view pool_zh{};         // 模擬交割戶 / 交割戶
    std::string_view queued_exec_zh{};  // 08:30 起掛出 ROD 限價單 / 美股正規盤開盤後以限價送出

    [[nodiscard]] const Json* get(std::string_view key) const noexcept { return py::get(ev, key); }
    [[nodiscard]] const Json& dict(std::string_view key) const noexcept { return py::dict_or_empty(get(key)); }
};
[[nodiscard]] EventView make_view(const Json& ev, std::string acct_id);

// A body renderer; "" means "no message" (Python `if not body: return None`).
using BodyFn = std::string (*)(const EventView&);
struct KindEntry {
    std::string_view kind;
    BodyFn body;
};
[[nodiscard]] std::span<const KindEntry> order_kinds() noexcept;   // format_orders.cpp
[[nodiscard]] std::span<const KindEntry> alert_kinds() noexcept;   // format_alerts.cpp
[[nodiscard]] std::span<const KindEntry> etf_kinds() noexcept;     // format_etf.cpp
[[nodiscard]] std::span<const KindEntry> main_kinds() noexcept;    // format_main.cpp (main.py badge prefix)

}  // namespace gt::notify::detail
