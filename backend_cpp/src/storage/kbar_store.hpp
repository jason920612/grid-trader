// GridTrader route C - persistent long-range daily K-bar cache market_kbar_cache.sqlite3, a port of
// backend/brokers/free_market_data.py KBarHistoryStore (same file, same two tables, same semantics):
//   load(market, symbol)  -> bars ascending + metadata, nullopt when the symbol has no metadata row
//   save(...)             -> sanitize (drop non-positive / malformed, dedupe by date - last wins, high/low widened to
//                            cover open/close, ascending) then atomically replace the symbol's bars + metadata
#pragma once

#include "storage/domain_models.hpp"
#include "storage/ledger_db.hpp"
#include "storage/sqlite.hpp"

#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gt::storage {

struct KbarMeta {
    std::string market;
    std::string symbol;
    std::string source;
    std::string fetched_market_date;
    std::string fetched_at_utc;
    std::string latest_split_date;
    std::int64_t bar_count{0};
};

struct KbarSeries {
    std::vector<KBar> bars;
    KbarMeta meta;
};

std::vector<KBar> sanitize_kbars(const std::vector<KBar>& bars);

class KbarStore {
public:
    explicit KbarStore(std::filesystem::path path, OpenMode mode = OpenMode::ReadWrite);
    [[nodiscard]] bool available() const noexcept { return db_.has_value(); }
    std::optional<KbarSeries> load(const std::string& market, const std::string& symbol);
    void save(const std::string& market, const std::string& symbol, const std::vector<KBar>& bars,
              const std::string& source, const std::string& fetched_market_date, const std::string& latest_split_date,
              const std::string& fetched_at_utc);
    void remove(const std::string& market, const std::string& symbol);
    std::vector<KbarMeta> list_meta();
    // Exact restore of a metadata row + bars (roundtrip tool): no sanitizing, no timestamp.
    void restore(const KbarSeries& series);
    SqliteDb& db();

private:
    std::filesystem::path path_;
    OpenMode mode_;
    std::optional<SqliteDb> db_;
    std::mutex mutex_;
};

}  // namespace gt::storage
