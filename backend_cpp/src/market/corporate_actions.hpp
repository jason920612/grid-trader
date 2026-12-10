// GridTrader route C - Taiwan ex-dividend / ex-right schedules (corporate_actions.py parity).
//
// TWSE `TWT48U_ALL` (listed) and TPEx `tpex_exright_prepost` (OTC, incl. bond ETFs such as 00679B; official keys
// ExRrightsExDividendDate / ExRrightsExDividend with ROC dates "1151126") are parsed by ONE tolerant parser into
// {symbol: {date, kind}} with kind "息" (cash only), "權" or "權息", from the 權/息 label or else from the amounts.
// classify_corporate_action: pure cash dividend ONLY when the schedule explicitly says "息" for that date.
#pragma once

#include "core/enums.hpp"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace gt::market {

struct ExRightsRecord {
    std::string date;  // YYYY-MM-DD
    std::string kind;  // "息" | "權" | "權息"
    friend bool operator==(const ExRightsRecord&, const ExRightsRecord&) = default;
};
using ExRightsSchedule = std::map<std::string, ExRightsRecord>;

ExRightsSchedule parse_ex_rights_schedule(const nlohmann::ordered_json& payload);
// First schedule wins per symbol; nullopt only when every source failed (nullopt).
std::optional<ExRightsSchedule> merge_ex_rights_schedules(const std::vector<std::optional<ExRightsSchedule>>& schedules);
core::CorpActionKind classify_corporate_action(std::string_view symbol, std::string_view date_iso,
                                               const std::optional<ExRightsSchedule>& schedule);

}  // namespace gt::market
