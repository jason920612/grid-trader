// GridTrader route C - Phase 2 stock universe & financial screener cache (screener_cache.db).
//
// Isolated SQLite file completely separate from LedgerDb / ConfigDb:
//   * Zero SQLite schema drift on account ledgers (db_roundtrip.py stays 100% untouched).
//   * Zero lock contention with live trading strands or Shioaji real-time streams.
//   * Every financial metric is stored as an exact fixed-point integer (zero binary floats):
//       price_raw / high_52w_raw : 4dp (10'000 = 1.0000)
//       *_bp                     : 2dp (100 = 1.00 or 1.00%)
//       market_cap_m             : integer millions in native currency (USD M / TWD M)
#pragma once

#include "core/enums.hpp"
#include "storage/sqlite.hpp"

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace gt::storage {

struct ScreenerStock {
    core::Market market{core::Market::US};
    std::string symbol;
    std::string name;        // primary display name (ZH for TW, ZH or EN for US)
    std::string name_en;     // English name (US) or secondary label
    std::string sector;      // normalized Traditional Chinese industry / sector label
    std::string asset_type{"stock"};  // "stock" | "etf"
    std::string exchange;    // "TWSE" | "TPEX" | "US"
    std::optional<std::int64_t> price_raw;          // 4dp
    std::optional<std::int64_t> change_pct_bp;      // 2dp (%)
    std::optional<std::int64_t> high_52w_raw;       // 4dp
    std::optional<std::int64_t> drawdown_52w_bp;    // 2dp (%, <= 0; e.g. -1520 = -15.20%)
    std::optional<std::int64_t> pe_bp;              // 2dp
    std::optional<std::int64_t> pb_bp;              // 2dp
    std::optional<std::int64_t> dividend_yield_bp;  // 2dp (%)
    std::optional<std::int64_t> revenue_yoy_bp;     // 2dp (%)
    std::optional<std::int64_t> gross_margin_bp;    // 2dp (%)
    std::optional<std::int64_t> roe_bp;             // 2dp (%)
    std::optional<std::int64_t> market_cap_m;       // millions in native currency
    std::optional<std::int64_t> volume;             // shares
    std::string updated_at;
};

struct ScreenerQuery {
    core::Market market{core::Market::US};
    std::string q;
    std::string sector;      // "" or "all" = any
    std::string asset_type;  // "" or "all" | "stock" | "etf"
    std::string preset;      // "" | "high_yield" | "high_growth_tech" | "deep_dip_quality" | "quality_moat" | "popular_core"
    bool only_watchlist{false};
    std::vector<std::string> watchlist_symbols;
    // Valuation filters
    std::optional<std::int64_t> pe_min_bp;
    std::optional<std::int64_t> pe_max_bp;
    std::optional<std::int64_t> pb_min_bp;
    std::optional<std::int64_t> pb_max_bp;
    std::optional<std::int64_t> yield_min_bp;
    std::optional<std::int64_t> yield_max_bp;
    // Growth & profitability filters
    std::optional<std::int64_t> rev_yoy_min_bp;
    std::optional<std::int64_t> gross_margin_min_bp;
    std::optional<std::int64_t> roe_min_bp;
    // Scale & technical position filters
    std::optional<std::int64_t> market_cap_min_m;
    std::optional<std::int64_t> drawdown_max_bp;  // e.g. -1500 means at least 15% off 52W high (drawdown_52w_bp <= -1500)
    std::optional<std::int64_t> change_min_bp;
    std::optional<std::int64_t> change_max_bp;
    // Sorting & pagination
    std::string sort_by{"market_cap"};  // market_cap|change_pct|drawdown_52w|pe|pb|dividend_yield|revenue_yoy|gross_margin|roe|volume|symbol
    std::string sort_dir{"desc"};       // asc | desc
    int limit{60};
    int offset{0};
};

struct ScreenerPage {
    std::int64_t total{0};
    std::vector<ScreenerStock> items;
};

struct ScreenerSectorCount {
    std::string sector;
    std::int64_t count{0};
};

struct ScreenerMeta {
    std::string last_refresh;
    std::string last_error;
    std::int64_t count{0};
};

struct ScreenerRefreshMask {
    bool price_vol{true};      // price_raw, change_pct_bp, market_cap_m, volume
    bool valuation{true};      // pe_bp, pb_bp, dividend_yield_bp, roe_bp
    bool drawdown_52w{true};   // high_52w_raw, drawdown_52w_bp
    bool growth_margin{true};  // revenue_yoy_bp, gross_margin_bp
};

class ScreenerStore {
public:
    explicit ScreenerStore(std::filesystem::path path);

    // Seed rows without overwriting already-refreshed live metrics (INSERT OR IGNORE).
    void seed_if_missing(core::Market market, const std::vector<ScreenerStock>& rows, const std::string& now_iso);
    // Upsert live rows atomically: overwrites column groups whose upstream succeeded (`mask`) and coalesces others.
    void upsert_batch(core::Market market, const std::vector<ScreenerStock>& rows, const std::string& now_iso,
                      ScreenerRefreshMask mask = {});
    // Update only financialData fields (rev_yoy / gross_margin / roe) for a subset of symbols.
    void patch_financials(core::Market market, const std::vector<ScreenerStock>& rows, const std::string& now_iso);

    [[nodiscard]] ScreenerPage query(const ScreenerQuery& q);
    [[nodiscard]] std::vector<ScreenerSectorCount> list_sectors(core::Market market);
    [[nodiscard]] std::optional<ScreenerStock> find_one(core::Market market, const std::string& symbol);
    [[nodiscard]] std::vector<std::string> list_symbols(core::Market market, int limit = 0, bool stocks_only = false);

    [[nodiscard]] ScreenerMeta get_meta(core::Market market);
    void set_meta(core::Market market, const std::string& last_refresh, const std::string& last_error, const std::string& now_iso);
    void checkpoint();

private:
    std::filesystem::path path_;
    SqliteDb db_;
    std::mutex mutex_;
};

}  // namespace gt::storage
