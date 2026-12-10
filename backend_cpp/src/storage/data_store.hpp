// GridTrader route C - one data directory: the global config DB, the seven account ledgers (opened lazily), the
// shared SecretsStore, the K-bar cache path and the kill markers.  Mirrors how backend/engine/account_manager.py
// wires one `Database` per account onto the same files.
//
//   settings_for(account)  = Database(fixed_mode=account).get_settings(): global raw + that account's raw
//                            account_settings + its scoped secrets (legacy owner fallback) -> AppSettings
//   global_settings()      = the config DB view (_global_db().get_settings()) used by the PIN / session middleware:
//                            the active account's settings (the PIN fields are global anyway)
#pragma once

#include "core/enums.hpp"
#include "storage/config_db.hpp"
#include "storage/domain_models.hpp"
#include "storage/ledger_db.hpp"
#include "storage/secrets_store.hpp"

#include <array>
#include <filesystem>
#include <memory>
#include <mutex>

namespace gt::storage {

inline constexpr std::array<core::BrokerType, 7> kAccountIds{
    core::BrokerType::Paper,   core::BrokerType::ShioajiSim,   core::BrokerType::ShioajiLive, core::BrokerType::Ibkr,
    core::BrokerType::PaperTw, core::BrokerType::ShioajiTwSim, core::BrokerType::ShioajiTwLive};

struct DataStoreOptions {
    std::filesystem::path data_dir;
    std::string config_file = "grid_trader.db";
    OpenMode mode = OpenMode::ReadOnly;
    EnvLookup env = process_env();
    int busy_timeout_ms = 8000;
};

class DataStore {
public:
    explicit DataStore(DataStoreOptions options);
    [[nodiscard]] const std::filesystem::path& data_dir() const noexcept { return opts_.data_dir; }
    [[nodiscard]] bool read_only() const noexcept { return opts_.mode == OpenMode::ReadOnly; }
    ConfigDb& config() { return *config_; }
    LedgerDb& ledger(core::BrokerType account);
    SecretsStore& secrets() { return *secrets_; }
    [[nodiscard]] std::filesystem::path kbar_cache_path() const;
    [[nodiscard]] std::filesystem::path ledger_path(core::BrokerType account) const;

    AppSettings settings_for(core::BrokerType account);
    AppSettings global_settings();
    // V-P1-8: PIN/session auth view reading ONLY grid_trader.db global_settings_raw() — zero ledger DB access and
    // zero SecretsStore decryption so a busy/corrupt foreground ledger can never lock out emergency kill-switch.
    AppSettings pin_auth_settings();
    core::BrokerType active_account();
    void checkpoint_all();
    // V-13: close every open SQLite handle (config + all 7 ledgers) during AppServer::stop() BEFORE releasing
    // .gridtrader.lock, while keeping the DataStore object alive so outer references never dangle.
    void close();

private:
    DataStoreOptions opts_;
    std::unique_ptr<ConfigDb> config_;
    std::unique_ptr<SecretsStore> secrets_;
    std::array<std::unique_ptr<LedgerDb>, 7> ledgers_;
    std::mutex mutex_;
};

}  // namespace gt::storage
