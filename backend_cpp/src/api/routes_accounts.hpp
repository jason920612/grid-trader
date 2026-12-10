// GridTrader route C - M4-C2 REST routes: accounts (see the matching backend/main.py handlers; app_router.hpp).
#pragma once

#include "api/app_context.hpp"

namespace gt::api {

void register_accounts_routes(RouteTable& t);

// Cached live USD/TWD FX rate as Ratio raw (1e-8 scale), falling back to dto::kDefaultUsdTwdRateRaw (32.5).
std::int64_t cached_usd_twd_raw(AppContext& ctx);

// AccountManager.get_account_summary: the ledger summary + the live engine overlay (broker status, kill latch,
// holdings valued like the dashboard).  Also used for the dashboard's live-only global summary.
Json account_row(AppContext& ctx, core::BrokerType a, core::BrokerType active, const std::string& now_iso,
                 std::int64_t fx_raw = 0);

}  // namespace gt::api
