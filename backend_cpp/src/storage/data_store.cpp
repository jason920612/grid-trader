// GridTrader route C - data directory wiring (see data_store.hpp).
#include "storage/data_store.hpp"

#include "core/log.hpp"
#include "core/text.hpp"
#include "storage/codec_settings.hpp"

#include <algorithm>
#include <iostream>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace gt::storage {
namespace {

void warn_log(std::string_view event, const std::vector<core::LogField>& fields) noexcept {
    try {
        std::cerr << core::format_log_line(0, core::LogLevel::Warn, event, fields) << '\n';
    } catch (...) {
    }
}

}  // namespace

DataStore::DataStore(DataStoreOptions options) : opts_(std::move(options)) {
    if (opts_.mode == OpenMode::ReadWrite) {
        std::filesystem::create_directories(opts_.data_dir);
#if !defined(_WIN32)
        (void)::chmod(utf8_path(opts_.data_dir).c_str(), 0700);
#endif
    }
    config_ = std::make_unique<ConfigDb>(opts_.data_dir / path_from_utf8(opts_.config_file), opts_.mode,
                                         opts_.busy_timeout_ms);
    secrets_ = std::make_unique<SecretsStore>(opts_.data_dir, opts_.env);
    // Wave 0 P0-5: purge any legacy plaintext session_signing_key from grid_trader.db now that signing keys
    // are derived from the 0600 SecretsStore master key (also rotates out previously exposed keys).
    if (opts_.mode == OpenMode::ReadWrite && config_->available() && config_->get_kv("session_signing_key").has_value()) {
        config_->delete_kv("session_signing_key");
    }
    // P1-26: auto-migrate & scrub any legacy plaintext secrets from grid_trader.db into encrypted SecretsStore
    if (opts_.mode == OpenMode::ReadWrite && config_->available()) {
        try {
            const codec::Json raw = config_->global_settings_raw();
            if (raw.is_object()) {
                SecretMap found;
                for (const auto f : codec::kSecretFields) {
                    const std::string k(f);
                    if (raw.contains(k) && raw.at(k).is_string()) {
                        const std::string v(core::text::py_strip(raw.at(k).get<std::string>()));
                        if (!v.empty()) found[k] = v;
                    }
                }
                if (!found.empty()) {
                    const auto owner = config_->legacy_secrets_owner_mode().value_or(config_->active_account_id());
                    const std::string scope(core::to_string(owner));
                    const auto existing = secrets_->load_all(scope, scope);
                    SecretMap to_migrate;
                    for (const auto& [k, v] : found) {
                        const auto it = existing.find(k);
                        if (it == existing.end() || it->second.empty()) to_migrate[k] = v;
                    }
                    if (!to_migrate.empty()) secrets_->save_changed(to_migrate, scope, scope);
                    config_->atomic([&] {
                        codec::Json clean = config_->global_settings_raw();
                        for (const auto f : codec::kSecretFields) clean[std::string(f)] = "";
                        config_->set_kv("settings", codec::python_json_dumps(clean), "2026-01-01T00:00:00Z");
                    });
                }
            }
        } catch (const std::exception& e) {
            warn_log("legacy_global_secret_migration_failed", {{"error", std::string(e.what())}});
        }
    }
}

std::filesystem::path DataStore::ledger_path(core::BrokerType account) const {
    return LedgerDb::path_for(opts_.data_dir / path_from_utf8(opts_.config_file), account);
}

std::filesystem::path DataStore::kbar_cache_path() const { return opts_.data_dir / "market_kbar_cache.sqlite3"; }

LedgerDb& DataStore::ledger(core::BrokerType account) {
    LedgerDb* ptr = nullptr;
    bool newly_opened = false;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        auto& slot = ledgers_.at(static_cast<std::size_t>(account));
        if (!slot) {
            slot = std::make_unique<LedgerDb>(ledger_path(account), account, opts_.mode, opts_.busy_timeout_ms);
            newly_opened = true;
        }
        ptr = slot.get();
    }
    // P1-26: auto-migrate & scrub any legacy plaintext secrets from account_settings on first ReadWrite open
    if (newly_opened && opts_.mode == OpenMode::ReadWrite && ptr->available()) {
        try {
            const codec::Json raw = ptr->account_settings_raw();
            if (raw.is_object()) {
                SecretMap found;
                bool any_key = false;
                for (const auto f : codec::kSecretFields) {
                    const std::string k(f);
                    if (!raw.contains(k)) continue;
                    any_key = true;
                    if (raw.at(k).is_string()) {
                        const std::string v(core::text::py_strip(raw.at(k).get<std::string>()));
                        if (!v.empty()) found[k] = v;
                    }
                }
                if (any_key) {
                    const std::string scope(core::to_string(account));
                    if (!found.empty()) {
                        const auto owner = config_->legacy_secrets_owner_mode();
                        std::optional<std::string> legacy;
                        if (owner) legacy = std::string(core::to_string(*owner));
                        const auto existing = secrets_->load_all(scope, legacy);
                        SecretMap to_migrate;
                        for (const auto& [k, v] : found) {
                            const auto it = existing.find(k);
                            if (it == existing.end() || it->second.empty()) to_migrate[k] = v;
                        }
                        if (!to_migrate.empty()) secrets_->save_changed(to_migrate, scope, legacy);
                    }
                    ptr->atomic([&] {
                        codec::Json clean = ptr->account_settings_raw();
                        for (const auto f : codec::kSecretFields) clean.erase(std::string(f));
                        ptr->set_kv("account_settings", codec::python_json_dumps(clean), "2026-01-01T00:00:00Z");
                    });
                }
            }
        } catch (const std::exception& e) {
            warn_log("legacy_account_secret_migration_failed",
                     {{"account", std::string(core::to_string(account))}, {"error", std::string(e.what())}});
        }
    }
    return *ptr;
}

AppSettings DataStore::settings_for_acquired(core::BrokerType account, LedgerDb& l, ConfigDb& c, SecretsStore& s) {
    const codec::Json acct_raw = l.account_settings_raw();
    const auto owner = c.legacy_secrets_owner_mode();
    std::optional<std::string> legacy;
    if (owner) legacy = std::string(core::to_string(*owner));
    const auto secrets = s.load_all(core::to_string(account), legacy);
    const bool allow_global_broker = owner.has_value() && *owner == account;
    return codec::merge_settings(c.global_settings_raw(), acct_raw, account,
                                 codec::SecretValues(secrets.begin(), secrets.end()), allow_global_broker);
}

std::optional<DataStore::NonBlockingAccountHandles> DataStore::try_acquire_nonblocking(core::BrokerType account,
                                                                                       int busy_timeout_ms) {
    std::unique_lock<std::mutex> dslk(mutex_, std::try_to_lock);
    if (!dslk.owns_lock() || !config_ || !secrets_) return std::nullopt;
    auto& slot = ledgers_.at(static_cast<std::size_t>(account));
    if (!slot) return std::nullopt;  // R10-14: NEVER lazy-open/migrate SQLite inside non-blocking summary!
    LedgerDb* lp = slot.get();
    ConfigDb* cp = config_.get();
    SecretsStore* sp = secrets_.get();
    auto llk = lp->try_lock_guard();
    if (!llk.owns_lock()) return std::nullopt;
    auto clk = cp->try_lock_guard();
    if (!clk.owns_lock()) return std::nullopt;
    auto slk = sp->try_lock_guard();
    if (!slk.owns_lock()) return std::nullopt;
    const int sql_ms = std::clamp(busy_timeout_ms, 0, 50);
    ScopedBusyTimeout lguard(lp->available() ? &lp->db() : nullptr, sql_ms);
    ScopedBusyTimeout cguard(cp->available() ? &cp->db() : nullptr, sql_ms);
    return NonBlockingAccountHandles{std::move(dslk), std::move(llk), std::move(clk), std::move(slk),
                                     std::move(lguard), std::move(cguard), lp, cp, sp};
}

std::optional<bool> DataStore::try_legacy_credentials_need_assignment_nonblocking(int busy_timeout_ms) {
    std::unique_lock<std::mutex> dslk(mutex_, std::try_to_lock);
    if (!dslk.owns_lock() || !config_) return std::nullopt;
    auto clk = config_->try_lock_guard();
    if (!clk.owns_lock()) return std::nullopt;
    const int sql_ms = std::clamp(busy_timeout_ms, 0, 50);
    ScopedBusyTimeout cguard(config_->available() ? &config_->db() : nullptr, sql_ms);
    try {
        return config_->legacy_credentials_need_assignment();
    } catch (const SqliteError& e) {
        if (e.busy()) return std::nullopt;
        throw;
    }
}

std::optional<LedgerStamp> DataStore::try_ledger_stamp_nonblocking(core::BrokerType account, int busy_timeout_ms) {
    std::unique_lock<std::mutex> dslk(mutex_, std::try_to_lock);
    if (!dslk.owns_lock()) return std::nullopt;
    auto& slot = ledgers_.at(static_cast<std::size_t>(account));
    if (!slot) return std::nullopt;
    LedgerDb* lp = slot.get();
    auto llk = lp->try_lock_guard();
    if (!llk.owns_lock() || !lp->available()) return std::nullopt;
    const int sql_ms = std::clamp(busy_timeout_ms, 0, 50);
    ScopedBusyTimeout lguard(&lp->db(), sql_ms);
    try {
        const LedgerStamp st = lp->mutation_stamp();
        if (!st.valid) return std::nullopt;
        return st;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

AppSettings DataStore::settings_for(core::BrokerType account) {
    if (!config_ || !secrets_) throw std::runtime_error("config database is closed");
    // P1-26: open ledger BEFORE reading SecretsStore so first-open legacy plaintext migration lands in SecretsStore first.
    LedgerDb& l = ledger(account);
    return settings_for_acquired(account, l, *config_, *secrets_);
}

AppSettings DataStore::global_settings() { return settings_for(active_account()); }

AppSettings DataStore::pin_auth_settings() {
    return codec::merge_settings(config_->global_settings_raw(), codec::Json::object(), core::BrokerType::Paper, {});
}

core::BrokerType DataStore::active_account() { return config_->active_account_id(); }

void DataStore::checkpoint_all() {
    // D06-P2: isolate per-DB exceptions so a transient sim/paper checkpoint failure NEVER kills the live server!
    if (config_) {
        try {
            config_->checkpoint();
        } catch (const std::exception& e) {
            warn_log("checkpoint_config_failed", {{"error", std::string(e.what())}});
        }
    }
    std::vector<LedgerDb*> snap;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        snap.reserve(ledgers_.size());
        for (auto& l : ledgers_) {
            if (l) snap.push_back(l.get());
        }
    }
    for (LedgerDb* l : snap) {
        try {
            l->checkpoint();
        } catch (const std::exception& e) {
            warn_log("checkpoint_ledger_failed", {{"db", utf8_path(l->path().filename())}, {"error", std::string(e.what())}});
        }
    }
}

void DataStore::close() {
    const std::lock_guard<std::mutex> lock(mutex_);
    for (auto& l : ledgers_) l.reset();
    config_.reset();
}

}  // namespace gt::storage
