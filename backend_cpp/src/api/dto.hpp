// GridTrader route C - JSON response bodies of the M2 read-only API, shaped exactly like backend/main.py +
// engine/account_manager.py + engine/strategy_engine.py (same keys, same order, same rounding: round(x, 2) ->
// HALF-EVEN at 2 dp on exact fixed point).  src/api/dto* is a float-whitelisted boundary: all arithmetic is fixed
// point; doubles appear only when a value is placed into the JSON document.
//
// M2 scope (no broker, no market data, no engine yet): every engine / quote derived value is reported in the state
// the Python backend reports for a disconnected broker WITHOUT any cached quote - `connected: false`,
// `quote_unavailable: true`, `current_price: null`, holdings valued at cost (`valuation_uses_cost_fallback: true`),
// custom-ETF NAV held at its base (`nav_verified: false`), USD/TWD at the 32.5 default, no monitor tasks.  Ledger-
// derived values (pools, orders, fills, ledger, queue, counts, settings) are exact.
#pragma once

#include "core/enums.hpp"
#include "core/fixed.hpp"
#include "storage/data_store.hpp"
#include "storage/domain_models.hpp"

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace gt::api {
struct DashboardLive;  // api/dashboard_live.hpp (M4-C2 live engine inputs)
}

namespace gt::api::dto {

using Json = nlohmann::ordered_json;

inline constexpr std::int64_t kDefaultUsdTwdRateRaw = 3'250'000'000;  // 32.5 as Ratio (1e-8)

std::string_view default_account_label(core::BrokerType aid) noexcept;  // DEFAULT_ACCOUNT_LABELS
bool is_paper_account(core::BrokerType aid) noexcept;
bool is_live_account(core::BrokerType aid) noexcept;
std::string_view currency_of(core::BrokerType aid) noexcept;  // "USD" / "TWD"

Json money(core::Money m);                  // float in the JSON document
Json money2(core::Money m);                 // round(m, 2) as float
core::Money round2(core::Money m);
core::Money to_usd(core::Money native, core::BrokerType aid,
                   std::int64_t fx_raw = kDefaultUsdTwdRateRaw);  // native / fx for TWD accounts (unrounded 1e-4)

// account_manager.get_account_summary (or _build_fallback_summary when the ledger cannot be read).
Json account_summary(storage::DataStore& store, core::BrokerType aid, core::BrokerType active, const std::string& now_iso,
                     std::int64_t fx_raw = kDefaultUsdTwdRateRaw);
// R8-25 + R11-21 + R11-22: single-lock bounded non-blocking account_summary (nullopt if mutex OR SQLite busy!).
std::optional<Json> try_account_summary_nonblocking(storage::DataStore& store, core::BrokerType aid,
                                                    core::BrokerType active, const std::string& now_iso,
                                                    std::int64_t fx_raw = kDefaultUsdTwdRateRaw,
                                                    int busy_timeout_ms = 50,
                                                    storage::LedgerStamp* out_stamp = nullptr);
// R8-25 + R8-28: lock-free degraded summary when LedgerDb is busy/timed-out and no healthy snapshot is available.
Json degraded_busy_summary(storage::DataStore& store, core::BrokerType aid, core::BrokerType active,
                           const std::string& err, bool kill_latched = false, bool kill_active = false,
                           bool kill_unknown = true, const std::string& label = {});
// R7-30 + R8-28: lock-free account summary from AccountActor::snapshot() when LedgerDb mutex is contended or deadline expired!
struct AccountSummarySnapshotInput {
    storage::AccountPools pools;
    const std::vector<storage::BotConfig>* bots{nullptr};
    const std::vector<storage::ManualPosition>* manual_positions{nullptr};
    const std::vector<storage::CustomEtf>* custom_etfs{nullptr};
    std::size_t open_orders_count{0};
    std::size_t needs_review_count{0};
    std::size_t queued_compensation_count{0};
    bool kill_switch_active{false};
    bool kill_switch_persisted{false};
    bool kill_latched{false};
    bool kill_flag_unknown{false};
    bool connected{false};
    bool broker_healthy{false};
    bool valuation_stale{true};
    std::string label;
};
Json account_summary_from_snapshot(storage::DataStore& store, core::BrokerType aid, core::BrokerType active,
                                   const AccountSummarySnapshotInput& in, std::int64_t fx_raw = kDefaultUsdTwdRateRaw);
// AccountManager.build_global_live_summary_from_accounts
Json global_live_summary(const std::vector<Json>& accounts, const std::vector<core::BrokerType>& all_ids,
                         std::int64_t fx_raw = kDefaultUsdTwdRateRaw);
// GET /api/accounts body (multi-account mode)
Json accounts_body(storage::DataStore& store, const std::string& now_iso);

// strategy_engine.get_dashboard_snapshot + main.py global_live_summary attachment.  `live` (M4-C2, collected on the
// account strand) supplies the broker status, quotes, reservations, reconciliation, cash-gate state and session; when
// null the M2 offline view is rendered.
Json dashboard(storage::DataStore& store, core::BrokerType aid, std::int64_t now_utc_ms, const std::string& now_iso,
               const DashboardLive* live = nullptr, bool read_only_snapshot = false,
               const storage::AppSettings* settings_override = nullptr,
               storage::LedgerDb* ledger_override = nullptr,
               const storage::PortfolioSnapshot* snap_override = nullptr);
// strategy_engine.list_custom_etfs (enriched rows)
Json custom_etfs(storage::DataStore& store, core::BrokerType aid);
// strategy_engine.get_watchlist -> [WatchlistItem.model_dump()]
Json watchlist(storage::DataStore& store, core::BrokerType aid);
// main.py export_ledger_csv body (UTF-8 BOM + csv.writer rows, \r\n line ends)
std::string ledger_csv(const std::vector<storage::CashflowEntry>& entries, core::BrokerType aid);
// main.py /api/health
Json health(storage::DataStore& store);

Json enrich_custom_etf(storage::LedgerDb& ledger, const storage::CustomEtf& etf);

}  // namespace gt::api::dto
