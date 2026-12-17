// GridTrader route C - encrypted secrets store (see secrets_store.hpp), backend/secrets_store.py parity.
#include "storage/secrets_store.hpp"

#include "core/crypto.hpp"
#include "core/text.hpp"
#include "storage/codec_settings.hpp"
#include "storage/sqlite.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <iterator>

#include <nlohmann/json.hpp>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace gt::storage {
namespace crypto = core::crypto;
namespace {

constexpr std::array<std::string_view, 8> kValidScopes{"global",   "paper",        "shioaji_sim",   "shioaji_live",
                                                        "ibkr",     "paper_tw",     "shioaji_tw_sim", "shioaji_tw_live"};

std::string_view env_name(std::string_view field) noexcept {
    if (field == "shioaji_api_key") return "GRIDTRADER_SHIOAJI_API_KEY";
    if (field == "shioaji_secret_key") return "GRIDTRADER_SHIOAJI_SECRET_KEY";
    if (field == "shioaji_ca_path") return "GRIDTRADER_SHIOAJI_CA_PATH";
    if (field == "shioaji_ca_password") return "GRIDTRADER_SHIOAJI_CA_PASSWORD";
    if (field == "shioaji_person_id") return "GRIDTRADER_SHIOAJI_PERSON_ID";
    if (field == "telegram_bot_token") return "GRIDTRADER_TELEGRAM_BOT_TOKEN";
    return {};
}

std::string_view scoped_suffix(std::string_view field) noexcept {
    if (field == "shioaji_api_key") return "API_KEY";
    if (field == "shioaji_secret_key") return "SECRET_KEY";
    if (field == "shioaji_ca_path") return "CA_PATH";
    if (field == "shioaji_ca_password") return "CA_PASSWORD";
    if (field == "shioaji_person_id") return "PERSON_ID";
    return {};
}

bool is_global_secret(std::string_view f) noexcept { return f == "telegram_bot_token"; }
bool is_broker_secret(std::string_view f) noexcept {
    for (const auto b : codec::kBrokerSecretFields) {
        if (b == f) return true;
    }
    return false;
}

std::string storage_key(std::string_view field, std::string_view scope) {
    if (is_global_secret(field) || scope == "global") return std::string(field);
    return std::string(scope) + ":" + std::string(field);
}

bool is_valid_storage_key(std::string_view key) noexcept {
    if (codec::is_secret_field(key)) return true;
    const auto colon = key.find(':');
    if (colon == std::string_view::npos) return false;
    return is_valid_secret_scope(key.substr(0, colon)) && is_broker_secret(key.substr(colon + 1));
}

std::optional<std::string> non_blank(const std::optional<std::string>& v) {
    if (!v) return std::nullopt;
    const std::string_view s = core::text::py_strip(*v);
    if (s.empty()) return std::nullopt;
    return std::string(s);
}

std::string_view sanitize_scope(std::string_view scope) noexcept {
    return is_valid_secret_scope(scope) ? scope : std::string_view("global");
}

std::string errno_text(int err) {
#if defined(_WIN32)
    char buf[128] = {};
    (void)strerror_s(buf, sizeof(buf), err);
    return std::string(buf) + " (errno " + std::to_string(err) + ")";
#else
    return std::string(std::strerror(err)) + " (errno " + std::to_string(err) + ")";
#endif
}

#if defined(_WIN32)
// UTF-16 -> UTF-8 (strict: an unpaired surrogate is an error, never a silent '?').
std::optional<std::string> utf16_to_utf8(const wchar_t* w) {
    if (w == nullptr) return std::nullopt;
    const std::size_t wlen = std::wcslen(w);
    if (wlen == 0) return std::string();
    if (wlen > static_cast<std::size_t>(INT_MAX)) return std::nullopt;
    const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, static_cast<int>(wlen), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::nullopt;
    std::string out(static_cast<std::size_t>(n), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, static_cast<int>(wlen), out.data(), n, nullptr, nullptr) != n) {
        return std::nullopt;
    }
    return out;
}
#endif

}  // namespace

EnvLookup process_env() {
    return [](std::string_view name) -> std::optional<std::string> {
        const std::string n(name);
#if defined(_WIN32)
        // M2 red-team P2-11: the wide environment block + UTF-8 conversion (a CJK CA path in
        // GRIDTRADER_SHIOAJI_CA_PATH must survive; the ANSI _dupenv_s mangles it to the active code page).
        std::wstring wname;
        wname.reserve(n.size());
        for (const char c : n) {
            if (static_cast<unsigned char>(c) > 0x7F) return std::nullopt;  // variable names are ASCII
            wname.push_back(static_cast<wchar_t>(c));
        }
        wchar_t* buf = nullptr;
        std::size_t len = 0;
        if (_wdupenv_s(&buf, &len, wname.c_str()) != 0 || buf == nullptr) return std::nullopt;
        std::optional<std::string> v = utf16_to_utf8(buf);
        std::free(buf);
        return v;
#else
        const char* v = std::getenv(n.c_str());  // NOLINT(concurrency-mt-unsafe): read-only at startup
        if (v == nullptr) return std::nullopt;
        return std::string(v);
#endif
    };
}

bool is_valid_secret_scope(std::string_view scope) noexcept {
    for (const auto s : kValidScopes) {
        if (s == scope) return true;
    }
    return false;
}

std::optional<std::string> read_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// M2 red-team P2-10: the temporary file gets a RANDOM name and is created with O_CREAT | O_EXCL (never reuses,
// truncates or follows an existing file or symlink planted at a predictable "<name>.tmp"), mode 0600 from the very
// first byte when owner_only (no chmod-after-write window), every write / fsync / close result is checked, and
// only then is it atomically renamed over the target (POSIX: the directory entry is fsync'ed too).
void write_file_atomic(const std::filesystem::path& path, std::string_view bytes, bool owner_only, bool fsync_file) {
    std::filesystem::create_directories(path.parent_path());
    std::filesystem::path tmp = path;
    tmp += path_from_utf8("." + crypto::hex_encode(crypto::random_bytes(12)) + ".tmp");
    const std::string tmp_u8 = utf8_path(tmp);
    const auto discard = [&tmp]() {
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
    };
#if defined(_WIN32)
    (void)owner_only;  // Windows: the data directory ACL governs access (Python os.chmod is a no-op there too)
    int fd = -1;
    const errno_t open_err = _wsopen_s(&fd, tmp.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY | _O_NOINHERIT,
                                       _SH_DENYRW, _S_IREAD | _S_IWRITE);
    if (open_err != 0 || fd < 0) throw std::runtime_error("cannot create " + tmp_u8 + ": " + errno_text(open_err));
    std::size_t off = 0;
    while (off < bytes.size()) {
        const std::size_t chunk = std::min<std::size_t>(bytes.size() - off, 1U << 30);
        const int n = _write(fd, bytes.data() + off, static_cast<unsigned int>(chunk));
        if (n <= 0) {
            const int err = errno;
            (void)_close(fd);
            discard();
            throw std::runtime_error("write " + tmp_u8 + ": " + errno_text(err));
        }
        off += static_cast<std::size_t>(n);
    }
    if (fsync_file && _commit(fd) != 0) {
        const int err = errno;
        (void)_close(fd);
        discard();
        throw std::runtime_error("fsync " + tmp_u8 + ": " + errno_text(err));
    }
    if (_close(fd) != 0) {
        const int err = errno;
        discard();
        throw std::runtime_error("close " + tmp_u8 + ": " + errno_text(err));
    }
#else
    const mode_t mode = owner_only ? static_cast<mode_t>(0600) : static_cast<mode_t>(0666);
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, mode);
    if (fd < 0) throw std::runtime_error("cannot create " + tmp_u8 + ": " + errno_text(errno));
    const auto fail_fd = [&](const char* what) {
        const int err = errno;
        (void)::close(fd);
        discard();
        throw std::runtime_error(std::string(what) + " " + tmp_u8 + ": " + errno_text(err));
    };
    if (owner_only && ::fchmod(fd, 0600) != 0) fail_fd("fchmod");  // exact 0600 regardless of the umask
    std::size_t off = 0;
    while (off < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + off, bytes.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            fail_fd("write");
        }
        if (n == 0) fail_fd("write (no progress)");
        off += static_cast<std::size_t>(n);
    }
    if (fsync_file && ::fsync(fd) != 0) fail_fd("fsync");
    if (::close(fd) != 0) {
        const int err = errno;
        discard();
        throw std::runtime_error("close " + tmp_u8 + ": " + errno_text(err));
    }
#endif
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        discard();
        throw std::runtime_error("rename " + tmp_u8 + " -> " + utf8_path(path) + ": " + ec.message());
    }
#if !defined(_WIN32)
    if (fsync_file) {  // persist the rename itself (best effort: some filesystems refuse directory fsync)
        const int dfd = ::open(path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) {
            (void)::fsync(dfd);
            (void)::close(dfd);
        }
    }
#endif
}

SecretsStore::SecretsStore(std::filesystem::path data_dir, EnvLookup env)
    : data_dir_(std::move(data_dir)),
      key_path_(data_dir_ / ".gridtrader_secret.key"),
      enc_path_(data_dir_ / ".gridtrader_secrets.enc"),
      env_(std::move(env)) {}

SecretsStore::~SecretsStore() {
    if (session_key_) crypto::secure_zero(*session_key_);
}

std::optional<std::string> SecretsStore::scoped_env(std::string_view field, std::string_view scope) const {
    if (is_global_secret(field)) return non_blank(env_(env_name(field)));
    const auto suffix = scoped_suffix(field);
    if (scope != "global" && !suffix.empty()) {
        return non_blank(env_("GRIDTRADER_" + core::text::ascii_upper(scope) + "_" + std::string(suffix)));
    }
    return std::nullopt;
}

std::optional<std::string> SecretsStore::legacy_env(std::string_view field, std::string_view scope,
                                                    const std::optional<std::string>& legacy) const {
    if (!is_broker_secret(field) || scope == "ibkr") return std::nullopt;
    const bool allowed = scope == "global" || (legacy && *legacy == scope) || (!legacy && scope == "paper");
    if (!allowed) return std::nullopt;
    return non_blank(env_(env_name(field)));
}

std::optional<std::string> SecretsStore::env_override(std::string_view field, std::string_view scope,
                                                      const std::optional<std::string>& legacy) const {
    if (auto v = scoped_env(field, scope)) return v;
    return legacy_env(field, scope, legacy);
}

std::string SecretsStore::master_key(bool create) {
    if (auto env_key = non_blank(env_("GRIDTRADER_MASTER_KEY"))) {
        crypto::WipeOnExit<std::string> wipe_env(*env_key);
        auto d = crypto::master_key_from_env(*env_key);
        crypto::WipeOnExit<crypto::Digest> wipe_d(*d);
        return std::string(d->begin(), d->end());
    }
    if (auto text = read_file(key_path_)) {
        crypto::WipeOnExit<std::string> wipe_text(*text);
        auto key = crypto::master_key_from_key_file(*text);
        if (!key) throw SecretsDecryptError(key.error());
        crypto::WipeOnExit<crypto::Bytes> wipe_key(*key);
        return std::string(key->begin(), key->end());
    }
    if (!create) throw SecretsDecryptError("secret key file " + utf8_path(key_path_) + " is missing");
    // V-P1-09: never mint a new key file when an encrypted secrets file already exists (missing key/env var must fail
    // closed instead of creating a conflicting .gridtrader_secret.key).
    std::error_code ec;
    if (std::filesystem::exists(enc_path_, ec) || ec) {
        throw SecretsDecryptError("refusing to create secret key file while encrypted store exists: " +
                                  utf8_path(enc_path_));
    }
    auto key = crypto::random_bytes(32);
    write_file_atomic(key_path_, crypto::urlsafe_base64_encode(key), true, true);
    std::string out(key.begin(), key.end());
    crypto::secure_zero(key);
    return out;
}

std::optional<std::string> SecretsStore::try_session_signing_key() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (session_key_) return *session_key_;
    try {
        std::string mk = master_key(false);
        crypto::WipeOnExit<std::string> wipe_mk(mk);
        crypto::Digest derived =
            crypto::hmac_sha256(crypto::bytes_of(mk), crypto::bytes_of("gridtrader-session-signing-key-v2"));
        crypto::WipeOnExit<crypto::Digest> wipe_d(derived);
        session_key_ = std::string(derived.begin(), derived.end());
        session_key_ephemeral_.store(false, std::memory_order_release);
        return *session_key_;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::string SecretsStore::session_signing_key(bool create) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (session_key_) return *session_key_;
    try {
        std::string mk = master_key(create);
        crypto::WipeOnExit<std::string> wipe_mk(mk);
        crypto::Digest derived =
            crypto::hmac_sha256(crypto::bytes_of(mk), crypto::bytes_of("gridtrader-session-signing-key-v2"));
        crypto::WipeOnExit<crypto::Digest> wipe_d(derived);
        session_key_ = std::string(derived.begin(), derived.end());
        session_key_ephemeral_.store(false, std::memory_order_release);
        return *session_key_;
    } catch (const std::exception&) {
        auto fresh = crypto::random_bytes(32);
        crypto::WipeOnExit<crypto::Bytes> wipe_f(fresh);
        session_key_ = std::string(fresh.begin(), fresh.end());
        session_key_ephemeral_.store(true, std::memory_order_release);
        return *session_key_;
    }
}

bool SecretsStore::verify_integrity() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::error_code ec;
    const bool exists = std::filesystem::exists(enc_path_, ec);
    if (ec) {
        last_decrypt_failed_.store(true, std::memory_order_release);
        return false;
    }
    if (!exists) {
        last_decrypt_failed_.store(false, std::memory_order_release);
        return true;
    }
    const auto sz = std::filesystem::file_size(enc_path_, ec);
    if (ec || sz > 1024U * 1024U) {
        last_decrypt_failed_.store(true, std::memory_order_release);
        return false;
    }
    try {
        std::string key = master_key(false);
        crypto::WipeOnExit<std::string> wipe_key(key);
        const auto file = read_file(enc_path_);
        const bool ok = file && crypto::verify_secrets_file_mac(crypto::bytes_of(key), *file);
        last_decrypt_failed_.store(!ok, std::memory_order_release);
        return ok;
    } catch (const std::exception&) {
        last_decrypt_failed_.store(true, std::memory_order_release);
        return false;
    }
}

SecretMap SecretsStore::load_stored_strict() {
    if (!std::filesystem::exists(enc_path_)) {
        last_decrypt_failed_ = false;
        return {};
    }
    try {
        std::string key = master_key(false);
        crypto::WipeOnExit<std::string> wipe_key(key);
        const auto file = read_file(enc_path_);
        if (!file) throw SecretsDecryptError("cannot read " + utf8_path(enc_path_));
        auto pt = crypto::decode_secrets_file(crypto::bytes_of(key), *file);
        if (!pt) throw SecretsDecryptError(pt.error());
        crypto::WipeOnExit<crypto::Bytes> wipe_pt(*pt);
        const auto doc = nlohmann::json::parse(pt->begin(), pt->end(), nullptr, false);
        if (doc.is_discarded() || !doc.is_object()) throw SecretsDecryptError("Decrypted secrets payload is not a JSON object");
        SecretMap out;
        for (const auto& [k, v] : doc.items()) {
            if (!is_valid_storage_key(k)) continue;
            if (v.is_string()) out[k] = v.get<std::string>();
            else if (v.is_null() || (v.is_boolean() && !v.get<bool>())) out[k] = "";  // str(v or "")
            else out[k] = v.dump();
        }
        last_decrypt_failed_.store(false, std::memory_order_release);
        return out;
    } catch (const SecretsDecryptError&) {
        last_decrypt_failed_.store(true, std::memory_order_release);
        throw;
    } catch (const std::exception& e) {
        last_decrypt_failed_.store(true, std::memory_order_release);
        throw SecretsDecryptError(std::string("無法解密密鑰檔 ") + utf8_path(enc_path_) + ": " + e.what());
    }
}

SecretMap SecretsStore::load_all(std::string_view scope_in, const std::optional<std::string>& legacy) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    const std::string_view sc = sanitize_scope(scope_in);
    SecretMap stored;
    try {
        stored = load_stored_strict();
    } catch (const SecretsDecryptError&) {
        stored.clear();
    }
    SecretMap out;
    for (const auto f : codec::kSecretFields) {
        const std::string field(f);
        if (auto v = scoped_env(f, sc)) {
            out[field] = *v;
            continue;
        }
        const std::string skey = storage_key(f, sc);
        if (const auto it = stored.find(skey); it != stored.end()) {
            out[field] = it->second;
            continue;
        }
        if (auto v = legacy_env(f, sc, legacy)) {
            out[field] = *v;
            continue;
        }
        const auto it = stored.find(field);
        out[field] = (sc != "global" && is_broker_secret(f) && legacy && *legacy == sc && it != stored.end())
                         ? it->second
                         : std::string();
    }
    for (auto& [k, v] : stored) crypto::secure_zero(v);
    return out;
}

void SecretsStore::save_all(const SecretMap& values, std::string_view scope_in) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    const std::string_view sc = sanitize_scope(scope_in);
    SecretMap merged = load_stored_strict();  // P1-19: an unreadable store is never overwritten (throws)
    for (const auto f : codec::kSecretFields) {
        if (const auto it = values.find(std::string(f)); it != values.end()) merged[storage_key(f, sc)] = it->second;
    }
    write_clean(merged);
}

bool SecretsStore::save_changed(const SecretMap& candidate, std::string_view scope_in,
                                const std::optional<std::string>& legacy) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    const std::string_view sc = sanitize_scope(scope_in);
    SecretMap merged;
    try {
        merged = load_stored_strict();
    } catch (const SecretsDecryptError&) {
        for (const auto f : codec::kSecretFields) {
            const auto it = candidate.find(std::string(f));
            if (it == candidate.end()) continue;
            const std::string_view cand = core::text::py_strip(it->second);
            if (!cand.empty() && cand != env_override(f, sc, legacy).value_or("")) {
                throw SecretsDecryptError("無法解密現有密鑰檔，已拒絕覆寫以免遺失憑證；請先確認 GRIDTRADER_MASTER_KEY 正確");
            }
        }
        return false;
    }
    bool dirty = false;
    for (const auto f : codec::kSecretFields) {
        const auto it = candidate.find(std::string(f));
        if (it == candidate.end()) continue;
        const std::string& cand = it->second;
        const std::string skey = storage_key(f, sc);
        const std::string scoped = scoped_env(f, sc).value_or("");
        if (!scoped.empty() && cand == scoped) continue;
        const std::string legacy_value = legacy_env(f, sc, legacy).value_or("");
        if (!legacy_value.empty() && merged.count(skey) == 0 && cand == legacy_value) continue;
        if (const auto m = merged.find(skey); m != merged.end()) {
            if (cand != m->second) {
                m->second = cand;
                dirty = true;
            }
        } else {
            const auto lf = merged.find(std::string(f));
            const bool has_legacy_val = sc != "global" && is_broker_secret(f) && legacy && *legacy == sc &&
                                        ((lf != merged.end() && !lf->second.empty()) || !legacy_value.empty());
            if (!cand.empty() || has_legacy_val) {
                merged[skey] = cand;
                dirty = true;
            }
        }
    }
    if (!dirty) return false;
    write_clean(merged);
    return true;
}

bool SecretsStore::has_legacy_unscoped_broker_secrets() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SecretMap stored;
    try {
        stored = load_stored_strict();
    } catch (const SecretsDecryptError&) {
        return false;
    }
    for (const auto f : codec::kBrokerSecretFields) {
        const auto it = stored.find(std::string(f));
        if (it != stored.end() && !core::text::py_strip(it->second).empty()) return true;
    }
    return false;
}

void SecretsStore::rewrite_stored(const SecretMap& raw) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    (void)load_stored_strict();  // never overwrite an unreadable store
    SecretMap clean;
    for (const auto& [k, v] : raw) {
        if (is_valid_storage_key(k)) clean[k] = v;
    }
    write_clean(clean);
}

void SecretsStore::write_clean(const SecretMap& clean) {
    nlohmann::json doc = nlohmann::json::object();
    for (const auto& [k, v] : clean) doc[k] = v;
    std::string pt = doc.dump();
    crypto::WipeOnExit<std::string> wipe_pt(pt);
    std::string key = master_key(true);
    crypto::WipeOnExit<std::string> wipe_key(key);
    write_file_atomic(enc_path_, crypto::encode_secrets_file(crypto::bytes_of(key), crypto::bytes_of(pt)), true, true);
    last_decrypt_failed_ = false;
}

}  // namespace gt::storage
