// GridTrader route C - M4-C1 Telegram formatter: notifier.format_event_telegram_html dispatch, the Phase 20 view of
// the account id and the _ACCOUNT_BADGE_MAP badge.
#include "notify/format.hpp"
#include "notify/format_internal.hpp"

#include <algorithm>
#include <map>

namespace gt::notify {
namespace detail {

bool is_tw_id(std::string_view id) noexcept {
    return id == "paper_tw" || id == "shioaji_tw_sim" || id == "shioaji_tw_live";
}
bool is_live_id(std::string_view id) noexcept { return id == "shioaji_live" || id == "shioaji_tw_live"; }
bool is_paper_id(std::string_view id) noexcept { return id == "paper" || id == "paper_tw"; }
bool is_sim_id(std::string_view id) noexcept {
    return id == "paper" || id == "paper_tw" || id == "shioaji_sim" || id == "shioaji_tw_sim";
}

std::string default_label_for_id(std::string_view id) {
    const auto b = core::parse_enum<core::BrokerType>(id);
    return b ? std::string(default_account_label(*b)) : std::string(id);
}

EventView make_view(const Json& ev, std::string acct_id) {
    EventView v{ev, std::move(acct_id)};
    v.is_tw = is_tw_id(v.acct_id);
    v.is_paper = is_paper_id(v.acct_id);
    v.cur = v.is_tw ? "NT$" : "$";
    v.ccy_zh = v.is_tw ? "台幣" : "美元";
    v.mkt_zh = v.is_tw ? "台股" : "美股";
    v.broker_zh = v.is_paper ? "模擬撮合" : "券商";  // paper fills are a local simulation: never a broker
    v.pool_zh = is_sim_id(v.acct_id) ? "模擬交割戶" : "交割戶";
    v.queued_exec_zh = v.is_tw ? "08:30 起掛出 ROD 限價單" : "美股正規盤開盤後以限價送出";
    return v;
}

}  // namespace detail

namespace {

struct Route {
    detail::BodyFn body{nullptr};
    bool main_prefix{false};  // main.py _account_badge_prefix instead of the notifier badge
};

const std::map<std::string, Route, std::less<>>& routes() {
    static const std::map<std::string, Route, std::less<>> table = [] {
        std::map<std::string, Route, std::less<>> t;
        for (const auto fam : {detail::order_kinds(), detail::alert_kinds(), detail::etf_kinds()}) {
            for (const auto& e : fam) t.emplace(std::string(e.kind), Route{e.body, false});
        }
        for (const auto& e : detail::main_kinds()) t.emplace(std::string(e.kind), Route{e.body, true});
        return t;
    }();
    return table;
}

// _ACCOUNT_BADGE_MAP
std::string_view badge_map(std::string_view id) {
    if (id == "paper") return "紙上模擬";
    if (id == "shioaji_sim") return "永豐模擬";
    if (id == "shioaji_live") return "🔴 永豐實盤";
    if (id == "ibkr") return "🟣 IBKR";
    if (id == "paper_tw") return "台股紙上模擬";
    if (id == "shioaji_tw_sim") return "永豐台股模擬";
    if (id == "shioaji_tw_live") return "🔴 永豐台股實盤";
    return id;
}

std::optional<std::string> render(const Json& ev, std::string_view kind, const Json* acct_v, const Json* label_v) {
    const auto& table = routes();
    const auto it = table.find(kind);
    if (it == table.end()) return std::nullopt;
    const std::string acct_id = py::strip(py::str_or_empty(acct_v));
    const std::string acct_label = py::strip(py::str_or_empty(label_v));
    const detail::EventView view = detail::make_view(ev, acct_id);
    std::string body = it->second.body(view);
    if (body.empty()) return std::nullopt;
    if (acct_id.empty() && acct_label.empty()) return body;
    if (it->second.main_prefix) return account_badge_prefix(acct_id, acct_label) + body;
    std::string badge = acct_label.empty() ? std::string(badge_map(acct_id)) : acct_label;
    if (detail::is_live_id(acct_id) && badge.find("🔴") == std::string::npos) {
        badge = "🔴 " + badge;
    } else if (acct_id == "ibkr" && badge.find("🟣") == std::string::npos) {
        badge = "🟣 " + badge;
    }
    return "<b>【" + esc(badge) + "】</b>\n" + body;
}

}  // namespace

std::string esc(std::string_view s) { return py::esc(s); }

std::optional<std::string> format_event_telegram_html(const Json& ev) {
    const Json* kind = py::get(ev, "event");
    if (kind == nullptr || !kind->is_string()) return std::nullopt;
    return render(ev, kind->get_ref<const std::string&>(), py::get(ev, "account_id"), py::get(ev, "account_label"));
}

std::optional<std::string> format_event_telegram_html(const engine::EngineEvent& ev, core::BrokerType account,
                                                      std::string_view label) {
    static const Json kEmpty = Json::object();
    const Json& payload = ev.payload.is_object() ? ev.payload : kEmpty;
    std::string_view kind = ev.type;
    if (const Json* k = py::get(payload, "event"); k != nullptr) {
        if (!k->is_string()) return std::nullopt;
        kind = k->get_ref<const std::string&>();
    }
    // enqueue_telegram_events: `if account_id and not ev.get("account_id")` / same for a non-empty label.
    const Json injected_id(std::string(core::to_string(account)));
    const Json injected_label(std::string{label});
    const Json* acct_v = py::get(payload, "account_id");
    if (!py::truthy(acct_v)) acct_v = &injected_id;
    const Json* label_v = py::get(payload, "account_label");
    if (!py::truthy(label_v) && !label.empty()) label_v = &injected_label;
    return render(payload, kind, acct_v, label_v);
}

const std::vector<std::string>& supported_event_kinds() {
    static const std::vector<std::string> kinds = [] {
        std::vector<std::string> out;
        for (const auto& [k, r] : routes()) out.push_back(k);
        return out;  // std::map iteration order: already sorted
    }();
    return kinds;
}

}  // namespace gt::notify
