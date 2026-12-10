// GridTrader route C - ex-dividend / ex-right schedules (see corporate_actions.hpp).
#include "market/corporate_actions.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/calendar_twse.hpp"
#include "market/py_json.hpp"

#include <algorithm>
#include <array>

namespace gt::market {
namespace {

using pyjson::Json;
using core::text::contains;

constexpr std::array<std::string_view, 11> kCodeKeys = {
    "Code", "code", "SecuritiesCompanyCode", "CompanyCode", "StockCode", "SecurityCode", "Symbol",
    "股票代號", "證券代號", "代號", "公司代號"};
constexpr std::array<std::string_view, 15> kDateKeys = {
    "ExRrightsExDividendDate", "Date", "date", "ExRightsExDividendDate", "ExRightExDividendDate", "ExDividendDate",
    "ExRightDate", "ExRightsDate", "除權除息日期", "除權息日期", "除權息交易日", "除權交易日", "除息交易日",
    "資料日期", "日期"};
constexpr std::array<std::string_view, 15> kKindKeys = {
    "ExRrightsExDividend", "Exdividend", "ExDividend", "exdividend", "ExRightsExDividend", "ExRightExDividend",
    "ExRightsDividend", "Type", "Category", "除權息", "權/息", "權息", "除權息別", "類別", "除權息類別"};
constexpr std::array<std::string_view, 6> kCashHints = {"cashdividend", "cash_dividend", "現金股利", "現金股息",
                                                        "息值", "現金"};
constexpr std::array<std::string_view, 13> kShareHints = {"stockdividend", "stock_dividend", "subscription", "rights",
                                                          "capitalincrease", "盈餘配股", "公積配股", "無償配股",
                                                          "配股", "權值", "認購", "現金增資", "增資"};
constexpr std::array<std::string_view, 7> kNonAmountHints = {"date", "日", "code", "代號", "name", "名稱", "time"};

template <std::size_t N>
bool any_in(const std::string& haystack, const std::array<std::string_view, N>& needles) {
    for (const auto n : needles) {
        if (contains(haystack, n)) return true;
    }
    return false;
}

bool null_or_empty(const Json& v) { return v.is_null() || (v.is_string() && v.get_ref<const std::string&>().empty()); }

template <std::size_t N>
std::string first(const Json& row, const std::array<std::string_view, N>& keys) {
    for (const auto k : keys) {
        const auto it = row.find(k);
        if (it != row.end() && !null_or_empty(*it)) return std::string(core::text::py_strip(pyjson::py_str(*it)));
    }
    return "";
}

std::string str_or_empty(const Json& v) { return pyjson::truthy(v) ? pyjson::py_str(v) : std::string(); }

bool code_like(const std::string& s) {
    if (s.size() < 4 || s.size() > 6) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        const bool digit = c >= '0' && c <= '9';
        if (i < 4 ? !digit : !(digit || (c >= 'A' && c <= 'Z'))) return false;
    }
    return true;
}

std::string kind_from_label(const std::string& label) {
    const std::string txt(core::text::py_strip(label));
    const std::string low = core::text::ascii_lower(txt);
    const bool has_right = contains(txt, "權") || contains(low, "right") || low == "xr" || low == "dr";
    const bool has_div = contains(txt, "息") || contains(low, "dividend") || low == "xd" || low == "dr";
    if (has_right && has_div) return "權息";
    if (has_right) return "權";
    if (has_div) return "息";
    return "";
}

bool num_positive(const Json& v) {
    std::string s = pyjson::py_str(v);
    std::string cleaned;
    for (const char c : s) {
        if (c != ',') cleaned.push_back(c);
    }
    return pyjson::py_float_positive(cleaned);
}

std::string kind_from_amounts(const Json& row) {
    bool cash = false;
    bool share = false;
    for (auto it = row.begin(); it != row.end(); ++it) {
        const std::string kl = core::text::ascii_lower(it.key());
        if (any_in(kl, kNonAmountHints)) continue;
        if (any_in(kl, kShareHints)) {
            share = share || num_positive(it.value());
        } else if (any_in(kl, kCashHints)) {
            cash = cash || num_positive(it.value());
        }
    }
    if (share && cash) return "權息";
    if (share) return "權";
    if (cash) return "息";
    return "";
}

std::string row_code(const Json& row) {
    std::string code = core::text::ascii_upper(first(row, kCodeKeys));
    if (!code.empty()) return code;
    for (auto it = row.begin(); it != row.end(); ++it) {
        const std::string kl = core::text::ascii_lower(it.key());
        if (!(contains(kl, "code") || contains(kl, "代號"))) continue;
        const std::string v = core::text::ascii_upper(core::text::py_strip(str_or_empty(it.value())));
        if (code_like(v)) return v;
    }
    return "";
}

std::optional<core::CivilDate> row_date(const Json& row) {
    if (auto d = parse_twse_date(first(row, kDateKeys))) return d;
    for (auto it = row.begin(); it != row.end(); ++it) {
        const std::string kl = core::text::ascii_lower(it.key());
        if ((contains(kl, "date") || contains(kl, "日")) && (contains(kl, "ex") || contains(kl, "除"))) {
            if (auto d = parse_twse_date(str_or_empty(it.value()))) return d;
        }
    }
    return std::nullopt;
}

std::vector<Json> rows_of(const Json& payload) {
    std::vector<Json> rows;
    if (payload.is_array()) {
        for (const auto& r : payload) {
            if (r.is_object()) rows.push_back(r);
        }
        return rows;
    }
    if (!payload.is_object()) return rows;
    const Json& fields_raw = pyjson::get(payload, "fields");
    const Json& data_a = pyjson::get(payload, "data");
    const Json& data = pyjson::truthy(data_a) ? data_a : pyjson::get(payload, "aaData");
    if (!data.is_array()) return rows;
    const bool has_fields = pyjson::truthy(fields_raw) && fields_raw.is_array();
    for (const auto& raw : data) {
        if (raw.is_array() && has_fields) {
            Json row = Json::object();
            const std::size_t n = std::min(raw.size(), fields_raw.size());
            for (std::size_t i = 0; i < n; ++i) row[pyjson::py_str(fields_raw[i])] = raw[i];
            rows.push_back(std::move(row));
        } else if (raw.is_object()) {
            rows.push_back(raw);
        }
    }
    return rows;
}

}  // namespace

ExRightsSchedule parse_ex_rights_schedule(const nlohmann::ordered_json& payload) {
    ExRightsSchedule out;
    for (const auto& r : rows_of(payload)) {
        const std::string code = row_code(r);
        const auto d = row_date(r);
        if (code.empty() || !d) continue;
        std::string kind = kind_from_label(first(r, kKindKeys));
        if (kind.empty()) kind = kind_from_amounts(r);
        if (!kind.empty()) out[code] = ExRightsRecord{core::to_iso(*d), kind};
    }
    return out;
}

std::optional<ExRightsSchedule> merge_ex_rights_schedules(const std::vector<std::optional<ExRightsSchedule>>& schedules) {
    ExRightsSchedule merged;
    bool any_ok = false;
    for (const auto& sch : schedules) {
        if (!sch) continue;
        any_ok = true;
        for (const auto& [code, rec] : *sch) merged.emplace(core::text::ascii_upper(code), rec);
    }
    if (!any_ok) return std::nullopt;
    return merged;
}

core::CorpActionKind classify_corporate_action(std::string_view symbol, std::string_view date_iso,
                                               const std::optional<ExRightsSchedule>& schedule) {
    if (!schedule) return core::CorpActionKind::Unknown;
    const auto it = schedule->find(core::text::ascii_upper(symbol));
    if (it == schedule->end() || it->second.date != date_iso) return core::CorpActionKind::Unknown;
    return it->second.kind == "息" ? core::CorpActionKind::CashDividend : core::CorpActionKind::Rights;
}

}  // namespace gt::market
