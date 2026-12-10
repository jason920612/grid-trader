// GridTrader route C - M4-C1 Telegram formatter: texts that backend/main.py (not notifier.py) sends - badge prefix,
// kill switch, cash auto-sync, periodic reconcile mismatch / recovered, /api/telegram/test - plus the C++ startup push.
#include "notify/format.hpp"
#include "notify/format_internal.hpp"

#include <array>

namespace gt::notify {
namespace {

using py::get;

std::string sv(std::string_view s) { return std::string(s); }

std::string id_of(core::BrokerType account) { return std::string(core::to_string(account)); }

}  // namespace

std::string_view default_account_label(core::BrokerType account) noexcept {
    switch (account) {
        case core::BrokerType::Paper: return "美股紙上模擬";
        case core::BrokerType::ShioajiSim: return "永豐美股模擬";
        case core::BrokerType::ShioajiLive: return "永豐美股實盤";
        case core::BrokerType::Ibkr: return "IBKR";
        case core::BrokerType::PaperTw: return "台股紙上模擬";
        case core::BrokerType::ShioajiTwSim: return "永豐台股模擬";
        case core::BrokerType::ShioajiTwLive: return "永豐台股實盤";
    }
    return "";
}

std::string account_badge_prefix(std::string_view account_id, std::string_view label) {
    std::string lbl = py::strip(label);
    if (lbl.empty()) lbl = detail::default_label_for_id(account_id);
    if (detail::is_live_id(account_id)) return "<b>【🔴 " + esc(lbl) + "】</b>\n";
    if (account_id == "ibkr") return "<b>【🟣 " + esc(lbl) + "】</b>\n";
    return "<b>【" + esc(lbl) + "】</b>\n";
}

std::string account_badge_prefix(core::BrokerType account, std::string_view label) {
    return account_badge_prefix(core::to_string(account), label);
}

std::string format_test_message_html(core::BrokerType account, std::string_view label) {
    return account_badge_prefix(account, label) +
           "<b>[GridTrader 測試通知]</b> 你的 GridTrader 寬網格機器人 Telegram 推播已成功連線！";
}

std::string format_startup_html(core::BrokerType account, std::string_view label) {
    return account_badge_prefix(account, label) + "<b>[✅ GridTrader 已啟動]</b> " +
           (core::is_paper(account) ? "盯盤與移動停利已恢復運作。" : "盯盤、移動停利與券商對帳已恢復運作。");
}

namespace {

// main.py _format_reconcile_mismatch_telegram_html without the badge prefix (shared with the routed event kind)
std::string reconcile_mismatch_body(std::string_view acct, const Json& recon) {
    const Json& cash = py::dict_or_empty(get(recon, "cash"));
    std::string out = "<b>[⚠️ 券商 API 定期對帳異常]</b>\n" + py::esc_or(get(recon, "message"), "");
    const Json* mismatches = get(recon, "mismatches");
    if (py::truthy(mismatches) && mismatches->is_array()) {
        for (const auto& item : *mismatches) {
            const Json& mm = py::dict_or_empty(&item);
            // f"{mm['diff_shares']:+d}" (a fractional US diff, where Python would raise, keeps its decimals)
            const Json* diff = get(mm, "diff_shares");
            std::string diff_txt;
            if (diff != nullptr && diff->is_number_float()) {
                diff_txt = py::str(diff);
                if (diff_txt.empty() || diff_txt.front() != '-') diff_txt.insert(0, "+");
            } else {
                diff_txt = py::signed_int(py::to_int(diff));
            }
            out += "\n• 庫存 " + py::esc(get(mm, "symbol")) + "：本機 " + py::str(get(mm, "local_shares")) + " 股 vs 券商 " +
                   py::str(get(mm, "broker_shares")) + " 股（差 " + diff_txt + "）";
        }
    }
    const Json* status = get(cash, "status");
    if (py::truthy(get(cash, "supported")) && status != nullptr && status->is_string() && status->get<std::string>() == "mismatch") {
        const std::string cur = detail::is_tw_id(acct) ? "NT$" : "$";
        const Json* adjusted = get(cash, "adjusted_diff_usd");
        const Json* shown = (adjusted != nullptr && !adjusted->is_null()) ? adjusted : get(cash, "diff_usd");
        out += "\n• 資金：券商 " + cur + py::fmt_float(get(cash, "broker_total_cash_usd"), 2, true) + " vs 本機預期 " + cur +
               py::fmt_float(get(cash, "local_expected_broker_usd"), 2, true) + "（差 " +
               py::fmt_float(shown, 2, true, true) + "）";
    }
    return out;
}

std::string reconcile_recovered_body(bool tw, const Json& recon) {
    const Json& cash = py::dict_or_empty(get(recon, "cash"));
    const std::string ccy_zh = tw ? "台幣" : "美元";
    return "<b>[✅ 券商 API 對帳已恢復一致]</b> " +
           (py::truthy(get(cash, "supported"))
                ? "庫存與" + ccy_zh + "交割戶餘額均已重新核對無誤。"
                : sv("庫存已重新核對無誤（模擬帳號資金以本機模擬資金池為準，不與券商餘額對帳）。"));
}

}  // namespace

std::string format_reconcile_mismatch_html(core::BrokerType account, std::string_view label, const Json& recon) {
    const std::string acct = id_of(account);
    return account_badge_prefix(acct, label) + reconcile_mismatch_body(acct, recon);
}

std::string format_reconcile_recovered_html(core::BrokerType account, std::string_view label, const Json& recon) {
    return account_badge_prefix(account, label) + reconcile_recovered_body(core::market_of(account) == core::Market::TW, recon);
}

std::string format_cash_auto_synced_html(core::BrokerType account, std::string_view label, std::string_view message) {
    return account_badge_prefix(account, label) + "<b>[券商資金自動對齊]</b> " + esc(message);
}

namespace detail {
namespace {

// main.py set_kill_switch: the `_toggle` result rebuilt from the C++ engage_kill_switch payload.
std::string kill_switch_engaged(const EventView& v) {
    const Json& sweep = v.dict("sweep");
    const std::int64_t cancelled = py::to_int(get(sweep, "cancelled"));
    const std::int64_t pending = py::to_int(get(sweep, "cancel_pending"));
    const std::int64_t cancel_failed = py::to_int(get(sweep, "failed"));
    std::int64_t failed = cancel_failed;
    std::string err;
    const auto append_err = [&err](const std::string& m) { err = err.empty() ? m : err + "；" + m; };
    const Json* persisted = v.get("persisted");
    if (persisted != nullptr && persisted->is_boolean() && !persisted->get<bool>()) {
        failed += 1;
        const Json* detail = v.get("persist_error");
        append_err("寫入資料庫急停旗標失敗（已啟用記憶體緊急鎖阻斷新單，背景將持續重試寫入）" +
                   (py::truthy(detail) ? "：" + py::str(detail) : std::string()));
    }
    if (cancel_failed > 0) {
        append_err("有 " + std::to_string(cancel_failed) + " 筆在途委託撤單失敗，" +
                   ((is_live_id(v.acct_id) || v.acct_id == "ibkr") ? "請立即登入券商 App 手動確認" : "請至歷史委託手動確認"));
    }
    return "<b>[🛑 帳號急停已啟動]</b> 已處理在途單：已撤 " + std::to_string(cancelled) + " 筆、撤單確認中 " +
           std::to_string(pending) + " 筆、失敗 " + std::to_string(failed) + " 筆" +
           (err.empty() ? std::string() : "\n⚠️ 警告：" + py::esc(err));
}

std::string cash_reconciled(const EventView& v) {
    // Only the reconcile auto-sync is pushed (main.py); a manual / applied bank sync never is.
    if (v.get("manual_bank_sync") != nullptr || py::truthy(v.get("fee_rebate_adjusted")) || !py::truthy(v.get("message"))) return {};
    return "<b>[券商資金自動對齊]</b> " + py::esc(v.get("message"));
}

// M4 P1-6: the monitor routes main.py's periodic reconcile texts as events (payload = the reconcile report)
std::string reconcile_mismatch_alert(const EventView& v) { return reconcile_mismatch_body(v.acct_id, v.ev); }
std::string reconcile_recovered_alert(const EventView& v) { return reconcile_recovered_body(v.is_tw, v.ev); }

const std::array<KindEntry, 5> kMainKinds{{
    {"kill_switch_engaged", &kill_switch_engaged},
    {"kill_switch_released", [](const EventView&) { return std::string("<b>[✅ 帳號急停已解除]</b> 此帳號恢復監控與交易。"); }},
    {"cash_reconciled", &cash_reconciled},
    {"reconcile_mismatch_alert", &reconcile_mismatch_alert},
    {"reconcile_recovered_alert", &reconcile_recovered_alert},
}};

}  // namespace

std::span<const KindEntry> main_kinds() noexcept { return kMainKinds; }

}  // namespace detail
}  // namespace gt::notify
