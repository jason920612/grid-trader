// GridTrader route C - the global config DB grid_trader.db (backend/database.py, global half of `Database`):
//
//   kv 'settings'                           global settings dict (GLOBAL_SETTING_FIELDS + broker_type)
//   kv 'active_account_id'                  foreground account (fallback: settings.broker_type, then "paper")
//   kv 'session_signing_key'                64 hex chars = 32-byte HMAC key of the device session tokens
//   kv 'access_pin_len'                     length of the configured PIN (UI hint)
//   kv 'legacy_secrets_owner_mode'          account that owns pre-v2 unscoped secrets
//   kv 'legacy_credentials_need_assignment' "1" while legacy credentials still need an explicit account
//   stock_splits / stock_split_sync          merge-only split history shared by every account
//
// It carries the same 12-table schema as every ledger (Python initialises it with the same DDL).  C++ never runs
// the one-time pre-v2 paper migration: a read-write instance refuses a config DB that still needs it
// (needs_legacy_paper_migration()), so a v1 data directory must be opened by the Python backend once first.
#pragma once

#include "core/enums.hpp"
#include "storage/codec_common.hpp"
#include "storage/domain_models.hpp"
#include "storage/ledger_db.hpp"
#include "storage/sqlite.hpp"

#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gt::storage {

// M2 red-team P2-7: the global settings row exists but is not a JSON object.  Fail CLOSED: the PIN / session
// middleware answers 503 and no writer may overwrite the row (a silent `{}` would disable the access PIN).
class ConfigCorruptError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class ConfigDb {
public:
    ConfigDb(std::filesystem::path path, OpenMode mode = OpenMode::ReadWrite, int busy_timeout_ms = 8000);

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    [[nodiscard]] bool available() const noexcept { return db_.has_value(); }
    [[nodiscard]] bool read_only() const noexcept { return mode_ == OpenMode::ReadOnly; }
    // R9-15: non-blocking mutex probe so bounded summary readers never stall behind a held ConfigDb transaction.
    [[nodiscard]] std::unique_lock<std::recursive_mutex> try_lock_guard() noexcept {
        return std::unique_lock<std::recursive_mutex>(mutex_, std::try_to_lock);
    }
    SqliteDb& db();
    void checkpoint();

    std::optional<std::string> get_kv(const std::string& key);
    void set_kv(const std::string& key, const std::string& value, const std::string& now_iso);
    void delete_kv(const std::string& key);
    std::vector<KvEntry> list_kv();

    // M4-C2: fn() runs under the config lock inside ONE `BEGIN IMMEDIATE` transaction (database.py
    // `with self._config_tx()` read-merge-write); every ConfigDb method it calls joins it (reentrant SqliteTx).
    template <class F>
    decltype(auto) atomic(F&& fn) {
        require_writable("atomic");
        const std::lock_guard<std::recursive_mutex> lock(mutex_);
        return db().atomic(std::forward<F>(fn), TxMode::Immediate);
    }

    // kv 'settings' as an object: {} when ABSENT; throws ConfigCorruptError when present but unreadable (P2-7).
    codec::Json global_settings_raw();
    core::BrokerType active_account_id();
    void set_active_account_id(core::BrokerType mode, const std::string& now_iso);
    std::optional<core::BrokerType> legacy_secrets_owner_mode();
    bool legacy_credentials_need_assignment();
    std::int64_t access_pin_len();
    bool needs_legacy_paper_migration();

    // _get_session_signing_key: the stored 64-hex key; a missing / malformed one is replaced by a fresh random key
    // (persisted, except on a read-only instance where it lives in memory only).  Cached after the first call.
    std::string session_signing_key(const std::string& now_iso);

    // ------------------------------------------------------------------------------------------ stock splits
    std::pair<std::vector<StockSplit>, std::string> get_stock_splits(const std::string& symbol);
    std::map<std::string, std::vector<StockSplit>> load_all_stock_splits();
    std::map<std::string, std::string> load_all_split_sync_dates();
    // merge_stock_splits (incl. the <= 5-day same-ratio date-correction replacement); ratios as decimal Ratio.
    void merge_stock_splits(const std::string& symbol, const std::vector<std::pair<std::string, Ratio>>& splits,
                            const std::string& synced_et_date, const std::string& now_iso);

private:
    void require_writable(const char* op) const;
    std::filesystem::path path_;
    OpenMode mode_;
    std::optional<SqliteDb> db_;
    std::recursive_mutex mutex_;
    std::optional<std::string> signing_key_;
};

}  // namespace gt::storage
