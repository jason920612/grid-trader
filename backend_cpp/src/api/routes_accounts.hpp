// GridTrader route C - M4-C2 REST routes: accounts (see the matching backend/main.py handlers; app_router.hpp).
#pragma once

#include "api/app_context.hpp"

namespace gt::api {

void register_accounts_routes(RouteTable& t);

// Cached live USD/TWD FX rate as Ratio raw (1e-8 scale), falling back to dto::kDefaultUsdTwdRateRaw (32.5).
std::int64_t cached_usd_twd_raw(AppContext& ctx);

// AccountManager.get_account_summary: the ledger summary + the live engine overlay (broker status, kill latch,
// holdings valued like the dashboard).  Also used for the dashboard's live-only global summary (H13: cached +
// single-flight coalesced, with optional pre-rendered dashboard reuse & stale-only busy-strand mode).
Json account_row(AppContext& ctx, core::BrokerType a, core::BrokerType active, const std::string& now_iso,
                 std::int64_t fx_raw = 0, const Json* pre_rendered_dash = nullptr, bool stale_only = false,
                 std::int64_t max_wait_ms = kReadTimeoutMs, std::uint64_t pre_rendered_version = 0,
                 bool pre_rendered_stale = false, storage::LedgerStamp pre_rendered_stamp = {});

// Live-only global summary for dashboard/simulate responses (reuses self_dash when available and bounds sibling wait).
Json global_live_summary(AppContext& ctx, std::optional<core::BrokerType> self_acct = std::nullopt,
                         const Json* self_dash = nullptr, bool served_stale = false,
                         std::optional<std::int64_t> deadline_mono = std::nullopt,
                         std::uint64_t self_dash_version = 0, storage::LedgerStamp self_dash_stamp = {});
void apply_live_combined_total_capital(Json& body, core::BrokerType aid);
// R10-16 + R11-23 + NEW-R11-P2-2: shared conservative kill-switch fold for BOTH /api/dashboard & /api/market/simulate!
void fold_live_kill_switch(AppContext& ctx, core::BrokerType a, Json& body);

}  // namespace gt::api
