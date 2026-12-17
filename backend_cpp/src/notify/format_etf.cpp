// GridTrader route C - M4-C1 Telegram formatter: custom ETF basket kinds (notifier.py, verbatim).
#include "notify/format_internal.hpp"

#include <array>
#include <vector>

namespace gt::notify::detail {
namespace {

using py::esc;
using py::fmt_float;
using py::get;
using py::or_;

std::string sv(std::string_view s) { return std::string(s); }

std::string join_lines(const std::vector<std::string>& lines) {
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i != 0) out += '\n';
        out += lines[i];
    }
    return out;
}

// (ev.get("legs") or [])[:12]; a non-dict leg reads as {} (Python would raise).
std::vector<const Json*> first_legs(const EventView& v) {
    std::vector<const Json*> out;
    const Json* legs = v.get("legs");
    if (!py::truthy(legs) || !legs->is_array()) return out;
    for (const auto& lg : *legs) {
        if (out.size() == 12) break;
        out.push_back(&py::dict_or_empty(&lg));
    }
    return out;
}

// act_map.get(str(action or "").upper(), str(action or ""))
std::string act_map_zh(const EventView& v) {
    const std::string raw = py::str_or_empty(v.get("action"));
    const std::string up = py::upper(raw);
    if (up == "BUY") return "買進";
    if (up == "SELL") return "賣出";
    if (up == "REBALANCE") return "再平衡";
    return raw;
}

std::string custom_etf_traded(const EventView& v) {
    const std::string ticker = esc(v.get("ticker"));
    const std::string act_zh = act_map_zh(v);
    const std::int64_t planned = py::to_int(v.get("planned_count"), py::len(v.get("legs")));
    const std::int64_t filled = py::to_int(v.get("filled_count"));
    const std::int64_t submitted = py::to_int(v.get("submitted_count"));
    const std::int64_t unknown = py::to_int(v.get("unknown_count"));
    const std::int64_t rejected = py::to_int(v.get("rejected_count"));
    const std::int64_t skipped = py::to_int(v.get("skipped_count"));
    const std::string aborted = py::strip(py::str_or_empty(v.get("aborted_reason")));
    std::vector<std::string> lines;
    if (unknown > 0) {
        lines.push_back("<b>[⚠️ 自組 ETF " + ticker + " " + esc(act_zh) + " · 含狀態不明委託]</b>");
    } else if (!aborted.empty() || skipped > 0) {
        lines.push_back("<b>[⚠️ 自組 ETF " + ticker + " " + esc(act_zh) + " · 籃子中途已中止]</b>");
    } else {
        lines.push_back("<b>[🏛️ 自組 ETF " + ticker + " " + esc(act_zh) + "]</b>");
    }
    lines.push_back("計畫 " + std::to_string(planned) + "｜成交 " + std::to_string(filled) + "｜已送出 " +
                    std::to_string(submitted) + "｜未送/略過 " + std::to_string(skipped) + "｜不明 " +
                    std::to_string(unknown) + "｜拒單 " + std::to_string(rejected));
    for (const Json* lg : first_legs(v)) {
        const std::string st = py::str_or_empty(get(*lg, "status"));
        lines.push_back("• " + esc(get(*lg, "symbol")) + " " + esc(get(*lg, "action")) + " " + esc(get(*lg, "quantity")) +
                        "股 @ " + sv(v.cur) + fmt_float(or_(get(*lg, "fill_price"), get(*lg, "limit_price")), 2) + " [" +
                        esc(st) + "]");
    }
    if (py::truthy(v.get("message"))) lines.push_back(esc(v.get("message")));
    return join_lines(lines);
}

std::string custom_etf_queued(const EventView& v) {
    const std::string ticker = esc(v.get("ticker"));
    const std::string act_zh = act_map_zh(v);
    const std::int64_t q_cnt = py::to_int(v.get("queued_count"), py::len(v.get("legs")));
    const std::string sched = py::truthy(v.get("scheduled_open_tw")) ? esc(v.get("scheduled_open_tw"))
                                                                      : esc("下次" + sv(v.mkt_zh) + "開盤");
    std::vector<std::string> lines;
    lines.push_back("<b>[🕒 自組 ETF " + ticker + " " + esc(act_zh) + " · 已排入開盤補償佇列（" + std::to_string(q_cnt) +
                    " 檔）]</b>");
    lines.push_back("預計執行：" + sched + "（" + sv(v.queued_exec_zh) + "，未成交每日續掛）");
    for (const Json* lg : first_legs(v)) {
        lines.push_back("• " + esc(get(*lg, "symbol")) + " " + esc(get(*lg, "action")) + " " + esc(get(*lg, "quantity")) +
                        "股（參考價 " + sv(v.cur) + fmt_float(get(*lg, "limit_price"), 2) + "）");
    }
    return join_lines(lines);
}

// status_zh.get(str(lg.get('status')), lg.get('status'))
std::string basket_status(const Json& leg) {
    const Json* status = get(leg, "status");
    if (py::str(status) == "rejected" && py::truthy(get(leg, "retry_queued"))) return "拒單待補";
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 12> kMap{{
        {"filled", "成交"},
        {"submitted", "已送出"},
        {"rejected", "券商拒單"},
        {"cancelled", "已撤銷"},
        {"partially_filled", "部分成交"},
        {"cancel_pending", "撤單確認中"},
        {"expired", "已失效"},
        {"pending_submit", "待送出"},
        {"unknown", "狀態不明"},
        {"needs_review", "狀態不明"},
        {"deferred", "暫緩"},
        {"skipped", "未送出"},
    }};
    const std::string key = py::str(status);
    for (const auto& [k, zh] : kMap) {
        if (key == k) return esc(zh);
    }
    return esc(status);
}

std::string etf_bot_basket(const EventView& v, bool queued) {
    const std::string act_zh = py::upper(py::str_or_empty(v.get("action"))) == "BUY" ? "買進" : "賣出";
    const std::string warn = (py::truthy(v.get("unknown")) || py::truthy(v.get("partial_failure"))) ? "⚠️ " : "";
    std::vector<std::string> lines;
    lines.push_back("<b>[" + warn + "自組 ETF 機器人" + (queued ? std::string("整籃排隊") : act_zh) + "]</b> " +
                    esc(v.get("bot_name")) + "（" + esc(v.get("ticker")) + "）");
    if (queued) {
        std::string_view when_zh = "09:00 開盤出現真實成交後重新檢核淨值再送單";
        if (!v.is_tw) {
            when_zh = "美股開盤後重新檢核淨值再送單";
        } else if (act_zh == "賣出") {
            when_zh = "08:30 起依今日參考價重新檢核淨值後掛出 ROD";
        }
        lines.push_back("預計執行：" + esc(v.get("scheduled_open_tw")) + "（" + sv(when_zh) + "）");
    }
    if (py::truthy(v.get("message"))) lines.push_back("說明：" + esc(v.get("message")));
    for (const Json* lg : first_legs(v)) {
        const std::string st = queued ? std::string() : " [" + basket_status(*lg) + "]";
        lines.push_back("• " + esc(get(*lg, "symbol")) + " " + act_zh + " " + esc(get(*lg, "quantity")) + " 股 @ " +
                        sv(v.cur) + fmt_float(or_(get(*lg, "fill_price"), get(*lg, "limit_price")), 2) + st);
    }
    return join_lines(lines);
}

const std::array<KindEntry, 4> kEtfKinds{{
    {"custom_etf_traded", &custom_etf_traded},
    {"custom_etf_queued", &custom_etf_queued},
    {"etf_bot_basket_sent", [](const EventView& v) { return etf_bot_basket(v, false); }},
    {"etf_bot_basket_queued", [](const EventView& v) { return etf_bot_basket(v, true); }},
}};

}  // namespace

std::span<const KindEntry> etf_kinds() noexcept { return kEtfKinds; }

}  // namespace gt::notify::detail
