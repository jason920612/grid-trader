// GridTrader route C - encrypted external secrets store, a port of backend/secrets_store.py sharing its files:
//
//   <data_dir>/.gridtrader_secret.key   urlsafe-base64 of 32 random bytes (0600 on POSIX), or the master key is
//                                       SHA-256(GRIDTRADER_MASTER_KEY) when that env var is set (non-blank)
//   <data_dir>/.gridtrader_secrets.enc  base64("v1" || nonce || HMAC tag || HMAC-SHA256-CTR ciphertext) of a JSON
//                                       object {storage_key: value}; storage_key = field (global) / "scope:field"
//
// load_all(scope, legacy_fallback_mode) priority per field (Python's four levels):
//   1. strict scoped env  GRIDTRADER_{SCOPE}_{API_KEY|SECRET_KEY|CA_PATH|CA_PASSWORD|PERSON_ID} (or
//      GRIDTRADER_TELEGRAM_BOT_TOKEN for the global telegram_bot_token)
//   2. explicit scoped key in the encrypted file ("{scope}:{field}")
//   3. legacy unscoped env GRIDTRADER_SHIOAJI_* - only for scope "global", the legacy owner scope, or "paper" when no
//      owner is recorded; never for ibkr
//   4. legacy unscoped file key - only when scope == legacy_fallback_mode
// Safety: a store that exists but cannot be decrypted is NEVER overwritten (save_all throws; save_changed throws when
// it would write a real secret, otherwise returns false) - a wrong master key can never wipe credentials.  Writes
// are atomic (temp file + rename) with a fresh random nonce; plaintext buffers are wiped.
// Hardening vs Python: reading never creates a key file (Python would mint a new key when the .enc exists but the
// key file is missing, guaranteeing a decrypt failure).
#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace gt::storage {

class SecretsDecryptError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

using EnvLookup = std::function<std::optional<std::string>(std::string_view name)>;
EnvLookup process_env();  // the real process environment

using SecretMap = std::map<std::string, std::string>;

bool is_valid_secret_scope(std::string_view scope) noexcept;  // "global" + the 7 account ids

class SecretsStore {
public:
    explicit SecretsStore(std::filesystem::path data_dir, EnvLookup env = process_env());
    ~SecretsStore();

    // field -> effective value for the 6 SECRET_FIELDS ("" when unset).  Never throws on decrypt failure (Python
    // _load_stored swallows it); last_decrypt_failed() reports it.
    SecretMap load_all(std::string_view scope, const std::optional<std::string>& legacy_fallback_mode = {});
    void save_all(const SecretMap& values, std::string_view scope);
    bool save_changed(const SecretMap& candidate, std::string_view scope,
                      const std::optional<std::string>& legacy_fallback_mode = {});
    bool has_legacy_unscoped_broker_secrets();
    // V-P1-8 + Audit P1-4: check .gridtrader_secrets.enc framing + HMAC tag without decrypting secret plaintext or
    // touching any SQLite DB.  Updates last_decrypt_failed_ and returns true iff intact (or absent).
    bool verify_integrity();
    [[nodiscard]] bool last_decrypt_failed() const noexcept { return last_decrypt_failed_.load(std::memory_order_acquire); }
    // R9-15: non-blocking mutex probe so bounded summary readers never stall behind a held SecretsStore lock.
    [[nodiscard]] std::unique_lock<std::recursive_mutex> try_lock_guard() noexcept {
        return std::unique_lock<std::recursive_mutex>(mutex_, std::try_to_lock);
    }
    [[nodiscard]] const std::filesystem::path& key_path() const noexcept { return key_path_; }
    [[nodiscard]] const std::filesystem::path& enc_path() const noexcept { return enc_path_; }

    // The raw decrypted map (storage_key -> value).  Throws SecretsDecryptError.
    SecretMap load_stored_strict();
    // Re-encrypts `raw` (storage_key -> value, invalid keys dropped) with a fresh nonce.  Refuses (throws) when an
    // existing store cannot be decrypted with the current master key.
    void rewrite_stored(const SecretMap& raw);

    // Wave 0 P0-5 / V-P1-09: domain-separated 32-byte HMAC signing key for X-Session-Token derived from the 0600
    // master key (never stored in plaintext grid_trader.db).
    // - try_session_signing_key(): read-only lookup for verify_session(); never creates a key file or throws.
    // - session_signing_key(create): for issue_session() after auth; falls back to an ephemeral per-process key on any
    //   storage/decrypt error so emergency kill/login never HTTP 500s.
    std::optional<std::string> try_session_signing_key();
    std::string session_signing_key(bool create = true);
    [[nodiscard]] bool session_key_ephemeral() const noexcept {
        return session_key_ephemeral_.load(std::memory_order_acquire);
    }

private:
    std::optional<std::string> scoped_env(std::string_view field, std::string_view scope) const;
    std::optional<std::string> legacy_env(std::string_view field, std::string_view scope,
                                          const std::optional<std::string>& legacy) const;
    std::optional<std::string> env_override(std::string_view field, std::string_view scope,
                                            const std::optional<std::string>& legacy) const;
    std::string master_key(bool create);
    void write_clean(const SecretMap& clean);

    std::filesystem::path data_dir_;
    std::filesystem::path key_path_;
    std::filesystem::path enc_path_;
    EnvLookup env_;
    std::recursive_mutex mutex_;
    std::optional<std::string> session_key_;
    std::atomic<bool> session_key_ephemeral_{false};
    std::atomic<bool> last_decrypt_failed_{false};
};

// Atomic text file replace (temp + rename) with 0600 permissions on POSIX; used by the secrets / kill marker files.
void write_file_atomic(const std::filesystem::path& path, std::string_view bytes, bool owner_only, bool fsync_file);
std::optional<std::string> read_file(const std::filesystem::path& path);

}  // namespace gt::storage
