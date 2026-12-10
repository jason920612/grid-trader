// GridTrader route C - TPEx official ex-rights pre-announcement + the merged TW ex-rights schedule
// (engine/corporate_actions.py fetch_tpex_exright_preannounce / fetch_tw_ex_rights_schedule, Phase 19 P1-2):
//
//   https://www.tpex.org.tw/openapi/v1/tpex_exright_prepost  (official "ExRrights" key spelling handled by the M1
//   parser).  A source counts when its parse is non-empty OR its payload is a JSON list.  The merge is TWSE first,
//   then TPEx (first source wins per code); nullopt only when every source failed.
#pragma once

#include "market/corporate_actions.hpp"
#include "market/feeds/http_client.hpp"

#include <optional>
#include <string_view>

namespace gt::feeds {

inline constexpr std::string_view kTpexExrightUrl = "https://www.tpex.org.tw/openapi/v1/tpex_exright_prepost";

std::optional<market::ExRightsSchedule> fetch_tpex_exright_preannounce(IHttpClient& http, int timeout_ms = 5000);
// TWT48U_ALL (listed) + TPEx (OTC incl. bond ETFs such as 00679B), fetched sequentially and merged.
std::optional<market::ExRightsSchedule> fetch_tw_ex_rights_schedule(IHttpClient& http, int timeout_ms = 5000);

}  // namespace gt::feeds
