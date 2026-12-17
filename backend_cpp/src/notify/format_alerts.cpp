// GridTrader route C - M4-C1 Telegram formatter: bot / protection / broker / ledger alert kinds (notifier.py,
// verbatim).
#include "notify/format_internal.hpp"

#include <array>

namespace gt::notify::detail {
namespace {

using py::esc;
using py::esc_or;
using py::or_;

std::string sv(std::string_view s) { return std::string(s); }

// f"<b>[{title}]</b> {esc(subject)}：{esc(ev.get('reason', ''))}"
std::string titled(std::string_view title, const Json* subject, const EventView& v) {
    return "<b>[" + sv(title) + "]</b> " + esc(subject) + "：" + esc_or(v.get("reason"), "");
}
const Json* bot_or_symbol(const EventView& v) { return or_(v.get("bot_name"), v.get("symbol")); }

// f"<b>[{title}]</b> {esc(ev.get(key, ''))}"
std::string titled_text(std::string_view title, const EventView& v, std::string_view key) {
    return "<b>[" + sv(title) + "]</b> " + esc_or(v.get(key), "");
}

std::string quote_untradable_alert(const EventView& v) {
    const std::string sym = esc(v.get("symbol"));
    const std::int64_t shares = py::to_int(v.get("held_shares"));
    const std::int64_t mins = py::to_int(v.get("untradable_minutes"));
    // Python: esc(ev.get("bot_name") or sym) - the fallback escapes the already escaped symbol a second time.
    const std::string bname = py::truthy(v.get("bot_name")) ? esc(v.get("bot_name")) : esc(sym);
    return "<b>[🚨 持股標的盤中報價持續不可交易]</b> " + sym + "（" + bname + "，持倉 " + std::to_string(shares) +
           " 股，已持續 " + std::to_string(mins) + " 分鐘）\n說明：" + esc_or(v.get("reason"), "");
}

std::string buy_blocked_insufficient_cash(const EventView& v) {
    const std::string sym_txt = py::truthy(v.get("symbol")) ? " " + esc(v.get("symbol")) : std::string();
    const std::string def = sv(v.pool_zh) + "可用" + sv(v.ccy_zh) + "不足，已阻擋買單防止違約";
    const bool is_mismatch = v.get("block_code") && v.get("block_code")->is_string() &&
                             v.get("block_code")->get_ref<const std::string&>() == "cash_mismatch";
    const std::string tail = is_mismatch
                                 ? "\n說明：賣出與停利不受影響，待補足資金或對帳恢復後將自動解除；若為自行轉出資金或銀行扣費，請至「資金錢包 → 填寫原因並解除警示」完成單向對齊。"
                                 : "\n說明：賣出與停利不受影響，待資金到位或對帳恢復後將自動解除。";
    return "<b>[🛡️ 防違約買進攔截]" + sym_txt + "</b>\n" + esc_or(v.get("reason"), def) + tail;
}

std::string buy_cash_recovered(const EventView& v) {
    const std::string def = sv(v.pool_zh) + "可用" + sv(v.ccy_zh) + "已足夠，自動恢復買進功能";
    return "<b>[✅ 買進資金安全閘門已自動恢復]</b> " + esc_or(v.get("reason"), def);
}

std::string buy_cash_block_expired(const EventView& v) {
    return "<b>[ℹ️ 防違約買進攔截逾時結束]</b> " +
           esc_or(v.get("reason"), "先前攔截的買進需求已逾時且未再觸發（尚未重新確認帳戶餘額，下次買進前仍會執行防違約檢查）。");
}

std::string corrupt_row_quarantined(const EventView& v) {
    return "<b>[⚠️ 帳本異常列已自動隔離]</b> 補償佇列列 " + esc(v.get("row_id")) + " （" + esc(v.get("symbol")) +
           "，原狀態 " + esc(v.get("old_status")) + "）資料損毀已自動隔離並備份，系統已繼續恢復與保護其餘機器人。";
}

std::string corrupt_bot_row_detected(const EventView& v) {
    return "<b>[🚨 機器人帳本異常列警示]</b> 機器人列 " + esc(v.get("bot_id")) + " （" + esc(v.get("symbol")) + "，原狀態 " +
           esc(v.get("status")) +
           "）JSON 資料無法解析；為保護可能存在的真實持倉，系統<b>未覆寫或刪除該列</b>，已跳過並持續保護其餘健康機器人，請立即人工檢查資料庫！";
}

std::string corrupt_custom_etf_row_detected(const EventView& v) {
    return "<b>[🚨 自組 ETF 帳本異常列警示]</b> 自組 ETF 列 " + esc(v.get("etf_id")) + " （" + esc(v.get("ticker")) +
           "）JSON 資料無法解析；為保護可能存在的真實成分股持倉，系統<b>未覆寫或刪除該列</b>，且已略過以免阻塞其餘委託入帳，請立即人工檢查資料庫！";
}

std::string corrupt_manual_position_row_detected(const EventView& v) {
    return "<b>[🚨 手動現股持倉帳本異常列警示]</b> 手動現股列 " + esc(v.get("symbol")) +
           " JSON 資料無法解析；為保護可能存在的真實持倉，系統<b>未覆寫或刪除該列</b>，已跳過以避免阻斷看板與對帳，請立即人工檢查資料庫！";
}

std::string corrupt_order_row_detected(const EventView& v) {
    return "<b>[🚨 委託帳本異常列警示]</b> 委託列 " + esc(v.get("order_id")) + " （" + esc(v.get("symbol")) +
           "）JSON 資料無法解析；為避免遺失在途委託或重複送單，系統<b>未覆寫或刪除該列</b>，請立即人工檢查資料庫並核對委託紀錄！";
}

std::string corrupt_comp_row_detected(const EventView& v) {
    return "<b>[🚨 預約補償佇列異常列警示]</b> 補償列 " + esc(v.get("comp_id")) + " （" + esc(v.get("symbol")) +
           "）JSON 資料無法解析；系統<b>已隔離跳過該列</b>，未覆寫或刪除資料，請立即人工檢查資料庫並核對待送委託！";
}

std::string corrupt_protection_row_detected(const EventView& v) {
    return "<b>[🚨 持倉止盈止損規則異常列警示]</b> 保護計畫 " + esc(or_(v.get("symbol"), v.get("key"))) +
           " JSON 資料無法解析，<b>該標的自動止損／止盈保護目前無法執行</b>！請立即登入檢查持倉與掛單並修復資料庫！";
}

std::string startup_recovery_corrupt_orders(const EventView& v) {
    return "<b>[🚨 啟動復原異常 · 已鎖定交易閘門]</b> " +
           esc_or(v.get("reason"), "啟動復原偵測到損毀在途委託列，已鎖定送單待人工核對資料庫");
}

std::string position_protection_blocked(const EventView& v) {
    const std::string sym = esc(v.get("symbol"));
    const std::string label = esc_or(v.get("label"), "");
    const std::string lbl_part = label.empty() ? "" : ("（" + label + "）");
    const std::string price = py::truthy(v.get("eval_price")) ? ("｜現價 " + sv(v.cur) + esc(v.get("eval_price"))) : "";
    return "<b>[🚨 持倉止盈止損受阻]</b> " + sym + lbl_part + price + "\n原因：" + esc_or(v.get("reason"), "");
}

std::string position_protection_triggered(const EventView& v) {
    const Json& r = v.dict("rule");
    const std::string sym = esc(v.get("symbol"));
    const std::string label = esc_or(py::get(r, "label"), "");
    const std::string lbl_part = label.empty() ? "" : ("（" + label + "）");
    const std::string sent = esc_or(v.get("sent_quantity"), "0");
    const std::string price = py::truthy(v.get("eval_price")) ? (" @ " + sv(v.cur) + esc(v.get("eval_price"))) : "";
    return "<b>[🛡️ 持倉止盈止損已觸發送單]</b> " + sym + lbl_part + " 賣出 " + sent + " 股" + price;
}

std::string position_protection_failed(const EventView& v) {
    const std::string sym = esc(v.get("symbol"));
    const std::string label = esc_or(v.get("label"), "");
    const std::string lbl_part = label.empty() ? "" : ("（" + label + "）");
    const std::string price = py::truthy(v.get("eval_price")) ? ("｜現價 " + sv(v.cur) + esc(v.get("eval_price"))) : "";
    return "<b>[🚨 持倉止盈止損已失效 · 請立即手動檢查]</b> " + sym + lbl_part + price + "\n原因：" +
           esc_or(v.get("reason"), "");
}

const std::array<KindEntry, 39> kAlertKinds{{
    {"trailing_exit_started", [](const EventView& v) { return titled("🛡️ 移動停利出場中", bot_or_symbol(v), v); }},
    {"trailing_exit_reverted", [](const EventView& v) { return titled("✅ 站回停利線 · 撤回出場續抱", bot_or_symbol(v), v); }},
    {"disposition_buy_hold", [](const EventView& v) { return titled("⚠️ 處置股暫停買進 · 意圖保留", v.get("symbol"), v); }},
    {"disposition_buy_resumed", [](const EventView& v) { return titled("✅ 解除處置 · 自動恢復買進", v.get("symbol"), v); }},
    {"disposition_reserve_failed",
     [](const EventView& v) { return titled("🚨 處置股預收券失敗 · 賣單未送出", v.get("symbol"), v); }},
    {"ex_dividend_adjusted", [](const EventView& v) { return titled("💰 除息價位等比換算", bot_or_symbol(v), v); }},
    {"corporate_action_buy_resumed", [](const EventView& v) { return titled("✅ 除息確認 · 自動恢復買進", bot_or_symbol(v), v); }},
    {"rolled_comp_duplicate_order_alert",
     [](const EventView& v) { return titled("🚨 延遲成交 · 續掛單可能重複成交", v.get("symbol"), v); }},
    {"corporate_action_paused",
     [](const EventView& v) { return titled("⚠️ 除權／股數變動 · 機器人已暫停待確認", bot_or_symbol(v), v); }},
    {"corporate_action_buy_paused",
     [](const EventView& v) { return titled("⚠️ 參考價異動未列預告 · 僅暫停買進（停利照常）", bot_or_symbol(v), v); }},
    {"market_closure_observed",
     [](const EventView& v) {
         return "<b>[🌀 偵測到" + sv(v.mkt_zh) + "臨時休市 · 預約單已順延]</b> " + esc_or(v.get("reason"), "");
     }},
    {"market_closure_recovered",
     [](const EventView& v) {
         return "<b>[✅ " + sv(v.mkt_zh) + "今日實際有開市 · 已撤銷休市判定並恢復]</b> " + esc_or(v.get("reason"), "");
     }},
    {"ca_expiry_warning", [](const EventView& v) { return titled_text("⚠️ 永豐 CA 憑證即將到期", v, "reason"); }},
    {"ca_expired_alert", [](const EventView& v) { return titled_text("🚨 永豐 CA 憑證已過期 · 無法下單", v, "reason"); }},
    {"cash_overdraft_alert",
     [](const EventView& v) { return "<b>[🚨 " + sv(v.pool_zh) + "帳上現金透支警示]</b> " + esc_or(v.get("message"), ""); }},
    {"sell_overfill_alert", [](const EventView& v) { return titled_text("🚨 賣出成交量超過帳上持股", v, "message"); }},
    {"bot_paused_rejections", [](const EventView& v) { return titled("⚠️ 機器人連續拒單進入冷卻", v.get("bot_name"), v); }},
    {"bot_auto_recovered", [](const EventView& v) { return titled("✅ 機器人已自動安全恢復", v.get("bot_name"), v); }},
    {"bot_eval_error",
     [](const EventView& v) { return titled("⚠️ 單一機器人評估異常（已隔離保護其餘機器人）", v.get("bot_name"), v); }},
    {"bot_eval_recovered", [](const EventView& v) { return titled("✅ 機器人評估已自動恢復正常", v.get("bot_name"), v); }},
    {"trailing_stop_unfilled_alert",
     [](const EventView& v) { return titled("🚨 移動停利限價單久未成交", v.get("symbol"), v); }},
    {"quote_untradable_alert", &quote_untradable_alert},
    {"reconcile_recovered",
     [](const EventView& v) {
         return sv("<b>[✅ ") + (v.is_paper ? "模擬帳本" : "券商 API ") + "對帳已恢復一致]</b> " + esc_or(v.get("message"), "");
     }},
    {"buy_blocked_insufficient_cash", &buy_blocked_insufficient_cash},
    {"buy_cash_recovered", &buy_cash_recovered},
    {"buy_cash_block_expired", &buy_cash_block_expired},
    {"broker_unhealthy_alert",
     [](const EventView& v) {
         return "<b>[🚨 " + sv(v.broker_zh) + "連線異常 · 暫停送單]</b> " + esc_or(v.get("message"), "");
     }},
    {"broker_recovered_alert",
     [](const EventView& v) { return "<b>[✅ " + sv(v.broker_zh) + "連線已恢復正常]</b> " + esc_or(v.get("message"), ""); }},
    {"corrupt_row_quarantined", &corrupt_row_quarantined},
    {"corrupt_bot_row_detected", &corrupt_bot_row_detected},
    {"corrupt_custom_etf_row_detected", &corrupt_custom_etf_row_detected},
    {"corrupt_manual_position_row_detected", &corrupt_manual_position_row_detected},
    {"corrupt_order_row_detected", &corrupt_order_row_detected},
    {"corrupt_comp_row_detected", &corrupt_comp_row_detected},
    {"corrupt_protection_row_detected", &corrupt_protection_row_detected},
    {"startup_recovery_corrupt_orders", &startup_recovery_corrupt_orders},
    {"position_protection_blocked", &position_protection_blocked},
    {"position_protection_triggered", &position_protection_triggered},
    {"position_protection_failed", &position_protection_failed},
}};

}  // namespace

std::span<const KindEntry> alert_kinds() noexcept { return kAlertKinds; }

}  // namespace gt::notify::detail
