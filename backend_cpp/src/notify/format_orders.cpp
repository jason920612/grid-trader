// GridTrader route C - M4-C1 Telegram formatter: order / fill / compensation-queue kinds (notifier.py, verbatim).
#include "notify/format_internal.hpp"

#include <array>

namespace gt::notify::detail {
namespace {

using py::esc;
using py::esc_or;
using py::fmt_float;
using py::get;
using py::or_;

std::string sv(std::string_view s) { return std::string(s); }

// _broker_check_place: the SinoPac app only shows real SinoPac orders (never paper, SinoPac simulation or IBKR).
std::string_view broker_check_place(std::string_view acct_id) {
    if (is_live_id(acct_id)) return "永豐大戶投 App";
    if (acct_id == "ibkr") return "IBKR 交易平台";
    return "App 歷史委託";
}

std::string sym_act(const Json& o) { return esc(get(o, "symbol")) + " " + esc(get(o, "action")); }

std::string order_submitted(const EventView& v) {
    const Json& o = v.dict("order");
    return sv("<b>[") + (v.is_paper ? "模擬委託已掛出" : "券商委託已送出") + " · 等待成交]</b> " + sym_act(o) + " " +
           esc(get(o, "quantity")) + " 股 @ 限價 " + sv(v.cur) + fmt_float(get(o, "limit_price"), 2);
}

std::string order_partial_filled(const EventView& v) {
    const Json& o = v.dict("order");
    return "<b>[" + sv(v.broker_zh) + "部分成交回報]</b> " + sym_act(o) + " 累計 " + esc_or(get(o, "filled_quantity"), "0") +
           "/" + esc(get(o, "quantity")) + " 股 @ " + sv(v.cur) +
           fmt_float(or_(get(o, "fill_price"), get(o, "limit_price")), 2);
}

std::string order_cancelled(const EventView& v) {
    const Json& o = v.dict("order");
    return sv("<b>[") + (v.is_paper ? "模擬委託" : "券商委託") + "已撤單／過期]</b> " + sym_act(o) + " " +
           esc(get(o, "quantity")) + " 股（" + esc_or(v.get("reason"), "") + "）";
}

std::string order_filled(const EventView& v) {
    const Json& o = v.dict("order");
    const std::string lt = py::str_or_empty(get(o, "leg_type"));
    std::string_view lbl = "寬網格自動成交";
    if (lt == "custom_etf") {
        lbl = "🏛️ 自組 ETF 成交";
    } else if (lt == "spot") {
        lbl = "現股手動成交";
    }
    return "<b>[" + sv(lbl) + "]</b> " + sym_act(o) + " " + esc(get(o, "quantity")) + " 股 @ " + sv(v.cur) +
           fmt_float(or_(get(o, "fill_price"), get(o, "limit_price")), 2) + "\n金額：" + sv(v.cur) +
           fmt_float(get(o, "notional_usd"), 2, true) + "（費用 " + sv(v.cur) + fmt_float(get(o, "fee_usd"), 2) + "）";
}

std::string order_unknown(const EventView& v) {
    const Json& o = v.dict("order");
    return "<b>[⚠️ 委託狀態不明 · 已鎖定批次]</b> " + sym_act(o) + " " + esc(get(o, "quantity")) + " 股\n說明：" +
           esc(or_(v.get("reason"), get(o, "note")));
}

std::string unknown_order_bound(const EventView& v) {
    const Json& o = v.dict("order");
    const std::string bid = esc(or_(v.get("broker_order_id"), get(o, "broker_order_id")));
    return "<b>[✅ 委託狀態已自動對帳確認]</b> " + sym_act(o) + " " + esc(get(o, "quantity")) + " 股\n單號：" + bid +
           "｜系統已自動綁定並恢復追蹤，無需人工操作";
}

std::string order_needs_review(const EventView& v) {
    const Json& o = v.dict("order");
    return "<b>[⚠️ 跨日未決委託 · 需人工核對]</b> " + sym_act(o) + " " + esc(get(o, "quantity")) + " 股（單號 " +
           esc(or_(get(o, "broker_order_id"), get(o, "id"))) + "）\n說明：" + esc_or(v.get("reason"), "");
}

std::string order_expired(const EventView& v) {
    const Json& o = v.dict("order");
    return "<b>[收盤自然失效 · 已本機結案]</b> " + sym_act(o) + " 已成交 " + esc_or(get(o, "filled_quantity"), "0") + "/" +
           esc(get(o, "quantity")) + " 股 @ 限價 " + sv(v.cur) + fmt_float(get(o, "limit_price"), 2) + "\n說明：" +
           esc_or(v.get("reason"), "");
}

std::string late_fill_recovered(const EventView& v) {
    const Json& o = v.dict("order");
    return "<b>[⚠️ 終態委託晚到成交已補入帳]</b> " + sym_act(o) + " 補入 " + esc(v.get("delta_qty")) + " 股（累計 " +
           esc(get(o, "filled_quantity")) + "/" + esc(get(o, "quantity")) + "）";
}

std::string order_price_corrected(const EventView& v) {
    const Json& o = v.dict("order");
    return "<b>[成交均價明細校正]</b> " + sym_act(o) + " 成交價由 " + sv(v.cur) + fmt_float(v.get("old_price"), 4) +
           " 校正為 " + sv(v.cur) + fmt_float(v.get("new_price"), 4);
}

std::string order_tentative_finalized(const EventView& v) {
    const Json& o = v.dict("order");
    return "<b>[跨日成交均價自動結案]</b> " + sym_act(o) + "\n說明：" + esc_or(v.get("reason"), "");
}

std::string order_rejected(const EventView& v) {
    const Json& o = v.dict("order");
    return "<b>[⚠️ " + sv(v.broker_zh) + "拒單回報]</b> " + sym_act(o) + " " + esc(get(o, "quantity")) + " 股\n原因：" +
           esc(or_(or_(v.get("reason"), v.get("message")), get(o, "note")));
}

std::string cancel_failed_alert(const EventView& v) {
    const Json& o = v.dict("order");
    return "<b>[🚨 撤單多次失敗 · 請立即至" + sv(broker_check_place(v.acct_id)) + "確認]</b> " + sym_act(o) + " " +
           esc(get(o, "quantity")) + " 股（單號 " + esc(or_(get(o, "broker_order_id"), get(o, "id"))) + "）\n原因：" +
           esc_or(v.get("reason"), "");
}

std::string order_staged(const EventView& v) {
    return "<b>[逼近預掛 · 暫佔圈存]</b> " + esc(v.get("symbol")) + " " + esc(v.get("leg")) + " " + esc(v.get("reason"));
}

std::string order_withdrawn(const EventView& v) {
    return "<b>[拉遠自動撤單 · 釋放圈存]</b> " + esc(v.get("symbol")) + " " + esc(v.get("leg")) + " " +
           esc(v.get("reason"));
}

std::string compensation_queued(const EventView& v) {
    // V-P1-11: accept standard {"compensation": {...}} payload AND fall back cleanly to top-level fields if flat.
    const Json& nested = v.dict("compensation");
    const Json* target = nested.empty() ? &v.ev : &nested;
    if (nested.empty() && !py::truthy(get(v.ev, "symbol"))) {
        if (const Json* items = v.get("items"); items != nullptr && items->is_array() && !items->empty() &&
                                                items->front().is_object()) {
            target = &items->front();
        }
    }
    const Json& c = *target;
    return sv("<b>[") + (v.is_tw ? "台股預約委託排隊" : "非正規盤補償排隊") + "]</b> " + esc(get(c, "symbol")) + " " +
           esc(get(c, "action")) + " " + esc(get(c, "quantity")) + "股\n預計執行：" + esc(get(c, "scheduled_open_tw")) +
           "（" + sv(v.queued_exec_zh) + "，未成交每日續掛）\n說明：" + esc(get(c, "reason"));
}

std::string manual_intent_rolled(const EventView& v) {
    const Json& c = v.dict("compensation");
    return "<b>[手動委託未成交 · 次一交易日自動續掛]</b> " + esc(get(c, "symbol")) + " " + esc_or(v.get("reason"), "");
}

std::string manual_intent_expired(const EventView& v) {
    return "<b>[⏳ 手動委託已達 30 個交易日有效期 · 自動過期]</b> " + esc(v.get("symbol")) + " " + esc_or(v.get("reason"), "");
}

std::string compensation_waiting_retry(const EventView& v) {
    const Json& it = v.dict("item");
    return "<b>[⏳ 排隊意圖保留 · 稍後自動重試]</b> " + esc(or_(get(it, "symbol"), v.get("symbol"))) + "：" +
           esc_or(v.get("reason"), "");
}

std::string compensation_expired(const EventView& v) {
    const Json& it = v.dict("item");
    std::string_view title = "當日鎖價賣單收盤過期";
    if (py::truthy(v.get("stale"))) {
        title = "⚠️ 預約開盤單逾期失效 · 未送單";
    } else if (py::upper(py::str_or_empty(get(it, "action"))) == "BUY") {
        title = "開盤買進補償收盤過期";
    }
    return "<b>[" + sv(title) + "]</b> " + esc(get(it, "symbol")) + " " + esc(get(it, "resolution_note"));
}

std::string trailing_stop_comp_released(const EventView& v) {
    const Json& it = v.dict("item");
    return "<b>[移動停利開盤站回 · 續抱追蹤]</b> " + esc(get(it, "symbol")) + " " + esc(get(it, "resolution_note"));
}

std::string act_zh_or_upper(const std::string& act) {
    if (act == "BUY") return "買進";
    if (act == "SELL") return "賣出";
    return act;  // Python keeps the (unescaped) upper-cased action
}

std::string compensation_partial_shortfall(const EventView& v) {
    const std::string sym = esc(v.get("symbol"));
    const std::string act_zh = act_zh_or_upper(py::upper(py::str_or_empty(v.get("action"))));
    const std::int64_t planned = py::to_int(v.get("planned_qty"));
    const std::int64_t sent = py::to_int(v.get("sent_qty"));
    const std::int64_t shortfall = py::to_int(v.get("shortfall_qty"), planned - sent > 0 ? planned - sent : 0);
    const std::string rem_id = py::truthy(v.get("remainder_comp_id")) ? esc(v.get("remainder_comp_id")) : std::string();
    const std::string reason = py::truthy(v.get("reason")) ? esc(v.get("reason")) : std::string();
    return "<b>[⚠️ " + sv(v.mkt_zh) + "拆單補償部分送出：" + sym + " " + act_zh + "]</b>\n原計畫 " + py::grouped(planned) +
           " 股｜已送出 " + py::grouped(sent) + " 股｜尚餘 " + py::grouped(shortfall) + " 股已重排補償佇列" +
           (rem_id.empty() ? std::string() : " (" + rem_id + ")") + (reason.empty() ? std::string() : "\n說明：" + reason);
}

std::string compensation_failed(const EventView& v) {
    const Json& item = v.dict("item");
    const std::string sym = esc(or_(v.get("symbol"), get(item, "symbol")));
    const std::string act_zh = act_zh_or_upper(py::upper(py::str_or_empty(or_(v.get("action"), get(item, "action")))));
    const std::int64_t qty = py::to_int(or_(v.get("quantity"), get(item, "quantity")));
    const Json* reason = or_(v.get("reason"), get(item, "resolution_note"));
    return "<b>[⚠️ 預約開盤補償單失敗：" + sym + " " + act_zh + " " + py::grouped(qty) + " 股]</b>\n原因：" +
           (py::truthy(reason) ? esc(reason) : sv("未知原因")) + "\n請至 App 確認是否需調整限價或重新下單。";
}

std::string open_mkt_reprice_failed(const EventView& v) {
    return "<b>[🚨 開盤市價追價補單失敗 · 請立即檢查]</b> " + esc(v.get("symbol")) + " " + esc(v.get("action")) + " " +
           esc(v.get("quantity")) + " 股\n原因：" + esc_or(v.get("reason"), "開盤市價追價補單未送出");
}

std::string open_mkt_reprice_partial_alert(const EventView& v) {
    return "<b>[⚠️ 開盤市價追價僅部分送出 · 請立即核對]</b> " + esc(v.get("symbol")) + " " + esc(v.get("action")) +
           "（已送 " + esc_or(v.get("sent_quantity"), "0") + " 股／未送 " + esc_or(v.get("unsent_quantity"), "0") +
           " 股）\n說明：" + esc_or(v.get("reason"), "");
}

constexpr std::array<KindEntry, 25> kOrderKinds{{
    {"order_submitted", &order_submitted},
    {"order_partial_filled", &order_partial_filled},
    {"order_cancelled", &order_cancelled},
    {"order_filled", &order_filled},
    {"order_unknown", &order_unknown},
    {"unknown_order_bound", &unknown_order_bound},
    {"order_needs_review", &order_needs_review},
    {"order_expired", &order_expired},
    {"late_fill_recovered", &late_fill_recovered},
    {"order_price_corrected", &order_price_corrected},
    {"order_tentative_finalized", &order_tentative_finalized},
    {"order_rejected", &order_rejected},
    {"cancel_failed_alert", &cancel_failed_alert},
    {"order_staged", &order_staged},
    {"order_withdrawn", &order_withdrawn},
    {"compensation_queued", &compensation_queued},
    {"manual_intent_rolled", &manual_intent_rolled},
    {"manual_intent_expired", &manual_intent_expired},
    {"compensation_waiting_retry", &compensation_waiting_retry},
    {"compensation_expired", &compensation_expired},
    {"trailing_stop_comp_released", &trailing_stop_comp_released},
    {"compensation_partial_shortfall", &compensation_partial_shortfall},
    {"compensation_failed", &compensation_failed},
    {"open_mkt_reprice_failed", &open_mkt_reprice_failed},
    {"open_mkt_reprice_partial_alert", &open_mkt_reprice_partial_alert},
}};

}  // namespace

std::span<const KindEntry> order_kinds() noexcept { return kOrderKinds; }

}  // namespace gt::notify::detail
