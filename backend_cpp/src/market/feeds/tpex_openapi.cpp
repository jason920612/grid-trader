// GridTrader route C - TPEx ex-rights fetch + merged TW schedule (see tpex_openapi.hpp).
#include "market/feeds/tpex_openapi.hpp"

#include "market/feeds/twse_openapi.hpp"

namespace gt::feeds {

std::optional<market::ExRightsSchedule> fetch_tpex_exright_preannounce(IHttpClient& http, int timeout_ms) {
    const auto doc = fetch_json(http, std::string(kTpexExrightUrl), timeout_ms);
    if (!doc) return std::nullopt;
    market::ExRightsSchedule parsed = market::parse_ex_rights_schedule(*doc);
    if (!parsed.empty() || doc->is_array()) return parsed;
    return std::nullopt;
}

std::optional<market::ExRightsSchedule> fetch_tw_ex_rights_schedule(IHttpClient& http, int timeout_ms) {
    std::vector<std::optional<market::ExRightsSchedule>> sources;
    sources.push_back(fetch_twt48u_all(http, timeout_ms));
    sources.push_back(fetch_tpex_exright_preannounce(http, timeout_ms));
    return market::merge_ex_rights_schedules(sources);
}

}  // namespace gt::feeds
