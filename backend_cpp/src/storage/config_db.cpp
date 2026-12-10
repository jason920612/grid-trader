// GridTrader route C - global config DB (see config_db.hpp).
#include "storage/config_db.hpp"

#include "core/civil_time.hpp"
#include "core/crypto.hpp"
#include "core/text.hpp"
#include "storage/schema.hpp"

#include <set>

namespace gt::storage {
namespace {

constexpr const char* kUpsertKv =
    "INSERT INTO kv_store(key, value, updated_at) VALUES (?, ?, ?) "
    "ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at";

std::string upper_strip(std::string_view s) { return std::string(core::text::py_strip(core::text::ascii_upper(s))); }

std::int64_t abs64(std::int64_t v) { return v < 0 ? -v : v; }

}  // namespace

ConfigDb::ConfigDb(std::filesystem::path path, OpenMode mode, int busy_timeout_ms)
    : path_(std::move(path)), mode_(mode) {
    OpenOptions o;
    o.busy_timeout_ms = busy_timeout_ms;
    if (mode_ == OpenMode::ReadOnly) {
        if (!std::filesystem::exists(path_)) return;
        o.create = false;
        o.wal = false;
        db_.emplace(SqliteDb::open(path_, o));
        return;
    }
    db_.emplace(SqliteDb::open(path_, o));
    apply_ledger_schema(*db_);
    if (needs_legacy_paper_migration()) {
        throw std::runtime_error("grid_trader.db still holds pre-v2 paper trading data (paper_migrated_v2 missing): "
                                 "start the Python backend once to run its one-time migration first");
    }
}

SqliteDb& ConfigDb::db() {
    if (!db_) throw std::runtime_error("config DB " + utf8_path(path_) + " is not available");
    return *db_;
}

void ConfigDb::checkpoint() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (db_ && !read_only()) db_->checkpoint_passive();
}

void ConfigDb::require_writable(const char* op) const {
    if (mode_ == OpenMode::ReadOnly) throw ReadOnlyViolation(std::string("read-only config DB: ") + op);
}

std::optional<std::string> ConfigDb::get_kv(const std::string& key) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!db_) return std::nullopt;
    SqliteStmt st = db_->prepare("SELECT value FROM kv_store WHERE key = ?");
    st.bind_text(1, key);
    return st.step() ? std::optional<std::string>(st.col_text(0)) : std::nullopt;
}

void ConfigDb::set_kv(const std::string& key, const std::string& value, const std::string& now_iso) {
    require_writable("set_kv");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    db_->prepare(kUpsertKv).bind_text(1, key).bind_text(2, value).bind_text(3, now_iso).run();
    tx.commit();
}

void ConfigDb::delete_kv(const std::string& key) {
    require_writable("delete_kv");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    SqliteStmt st = db().prepare("DELETE FROM kv_store WHERE key = ?");
    st.bind_text(1, key);
    (void)st.step();
    tx.commit();
}

std::vector<KvEntry> ConfigDb::list_kv() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<KvEntry> out;
    if (!db_) return out;
    SqliteStmt st = db_->prepare("SELECT key, value, updated_at FROM kv_store ORDER BY key");
    while (st.step()) out.push_back({st.col_text(0), st.col_text(1), st.col_text(2)});
    return out;
}

codec::Json ConfigDb::global_settings_raw() {
    const auto raw = get_kv("settings");
    if (!raw) return codec::Json::object();
    auto j = codec::Json::parse(*raw, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        // P2-7 fail closed: never read a corrupt row as {} (that would silently turn the access PIN off)
        throw ConfigCorruptError("global settings (kv 'settings') in " + utf8_path(path_) +
                                 " is not a JSON object: refusing to continue with defaults");
    }
    return j;
}

core::BrokerType ConfigDb::active_account_id() {
    const auto raw = get_kv("active_account_id");
    if (raw) {
        if (const auto m = core::parse_enum<core::BrokerType>(core::text::py_strip(*raw))) return *m;
    }
    codec::Json s;
    try {
        s = global_settings_raw();
    } catch (const ConfigCorruptError&) {
        return core::BrokerType::Paper;  // read-only view selection; every guarded request is refused with 503
    }
    const auto it = s.find("broker_type");
    if (it != s.end() && it->is_string()) {
        if (const auto m = core::parse_enum<core::BrokerType>(core::text::py_strip(it->get<std::string>()))) return *m;
    }
    return core::BrokerType::Paper;
}

void ConfigDb::set_active_account_id(core::BrokerType mode, const std::string& now_iso) {
    require_writable("set_active_account_id");
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    const std::string id(core::to_string(mode));
    db_->prepare(kUpsertKv).bind_text(1, "active_account_id").bind_text(2, id).bind_text(3, now_iso).run();
    codec::Json data = global_settings_raw();
    data["broker_type"] = id;
    db_->prepare(kUpsertKv).bind_text(1, "settings").bind_text(2, codec::python_json_dumps(data)).bind_text(3, now_iso).run();
    tx.commit();
}

std::optional<core::BrokerType> ConfigDb::legacy_secrets_owner_mode() {
    const auto raw = get_kv("legacy_secrets_owner_mode");
    if (!raw) return std::nullopt;
    return core::parse_enum<core::BrokerType>(core::text::py_strip(*raw));
}

bool ConfigDb::legacy_credentials_need_assignment() { return get_kv("legacy_credentials_need_assignment") == "1"; }

std::int64_t ConfigDb::access_pin_len() {
    const auto raw = get_kv("access_pin_len");
    if (!raw) return 0;
    const std::string_view s = core::text::py_strip(*raw);
    if (!core::text::all_ascii_digits(s) || s.size() > 9) return 0;
    return std::stoll(std::string(s));
}

bool ConfigDb::needs_legacy_paper_migration() {
    if (!db_ || get_kv("paper_migrated_v2") == "1") return false;
    for (const auto t : kTradingTables) {
        SqliteStmt st = db_->prepare("SELECT 1 FROM " + std::string(t) + " LIMIT 1");
        if (st.step()) return true;
    }
    for (const char* k : {"pools", "demo_seeded_once", "velocity_guard_state"}) {
        if (get_kv(k)) return true;
    }
    return false;
}

std::string ConfigDb::session_signing_key(const std::string& now_iso) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (signing_key_) return *signing_key_;
    if (const auto raw = get_kv("session_signing_key")) {
        const std::string_view s = core::text::py_strip(*raw);
        if (s.size() == 64) {
            if (auto key = core::crypto::hex_decode(s)) {
                signing_key_ = std::string(key->begin(), key->end());
                core::crypto::secure_zero(*key);
                return *signing_key_;
            }
        }
    }
    auto fresh = core::crypto::random_bytes(32);
    if (!read_only() && db_) set_kv("session_signing_key", core::crypto::hex_encode(fresh), now_iso);
    signing_key_ = std::string(fresh.begin(), fresh.end());
    core::crypto::secure_zero(fresh);
    return *signing_key_;
}

// ------------------------------------------------------------------------------------------------ stock splits
std::pair<std::vector<StockSplit>, std::string> ConfigDb::get_stock_splits(const std::string& symbol) {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    const std::string sym = upper_strip(symbol);
    std::pair<std::vector<StockSplit>, std::string> out;
    if (sym.empty() || !db_) return out;
    SqliteStmt st = db_->prepare(
        "SELECT symbol, split_date, ratio, updated_at FROM stock_splits WHERE symbol = ? ORDER BY split_date ASC");
    st.bind_text(1, sym);
    while (st.step()) {
        out.first.push_back({st.col_text(0), st.col_text(1),
                             Ratio::from_raw(codec::column_real(st, 2, Ratio::kDecimals, "stock_splits.ratio")),
                             st.col_text(3)});
    }
    SqliteStmt sy = db_->prepare("SELECT synced_et_date FROM stock_split_sync WHERE symbol = ?");
    sy.bind_text(1, sym);
    if (sy.step()) out.second = sy.col_text(0);
    return out;
}

std::map<std::string, std::vector<StockSplit>> ConfigDb::load_all_stock_splits() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::map<std::string, std::vector<StockSplit>> out;
    if (!db_) return out;
    SqliteStmt st = db_->prepare(
        "SELECT symbol, split_date, ratio, updated_at FROM stock_splits ORDER BY symbol ASC, split_date ASC");
    while (st.step()) {
        out[upper_strip(st.col_text(0))].push_back(
            {st.col_text(0), st.col_text(1), Ratio::from_raw(codec::column_real(st, 2, Ratio::kDecimals, "ratio")),
             st.col_text(3)});
    }
    return out;
}

std::map<std::string, std::string> ConfigDb::load_all_split_sync_dates() {
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::map<std::string, std::string> out;
    if (!db_) return out;
    SqliteStmt st = db_->prepare("SELECT symbol, synced_et_date FROM stock_split_sync");
    while (st.step()) out[upper_strip(st.col_text(0))] = std::string(core::text::py_strip(st.col_text(1)));
    return out;
}

void ConfigDb::merge_stock_splits(const std::string& symbol, const std::vector<std::pair<std::string, Ratio>>& splits,
                                  const std::string& synced_et_date, const std::string& now_iso) {
    require_writable("merge_stock_splits");
    const std::string sym = upper_strip(symbol);
    const std::string sync_d(core::text::py_strip(synced_et_date));
    if (sym.empty()) return;
    std::vector<std::pair<std::string, Ratio>> clean;
    for (const auto& [raw_date, ratio] : splits) {
        const std::string sd(core::text::py_strip(raw_date));
        const bool date_ok = sd.size() == 10 && sd[4] == '-' && sd[7] == '-';
        // r > 0 and abs(r - 1.0) > 1e-6  (1e-6 = 100 Ratio units)
        if (date_ok && ratio.is_positive() && abs64(ratio.raw() - Ratio::kScale) > 100) clean.emplace_back(sd, ratio);
    }
    const std::lock_guard<std::recursive_mutex> lock(mutex_);
    SqliteTx tx(db());
    if (!clean.empty()) {
        std::vector<std::pair<std::string, Ratio>> existing;
        {
            SqliteStmt st = db_->prepare("SELECT split_date, ratio FROM stock_splits WHERE symbol = ?");
            st.bind_text(1, sym);
            while (st.step()) {
                existing.emplace_back(st.col_text(0), Ratio::from_raw(codec::column_real(st, 1, Ratio::kDecimals, "ratio")));
            }
        }
        std::set<std::string> incoming;
        for (const auto& [sd, r] : clean) incoming.insert(sd);
        std::set<std::string> to_replace;
        for (const auto& [new_sd, new_r] : clean) {
            const auto new_dt = core::parse_iso_date(new_sd);
            if (!new_dt) continue;
            for (const auto& [old_sd, old_r] : existing) {
                if (old_sd == new_sd || incoming.count(old_sd) != 0) continue;
                // abs(old - new) / max(abs(new), 1e-9) <= 0.001  <=>  1000 * |old - new| <= |new|  (new > 0)
                if (abs64(old_r.raw() - new_r.raw()) * 1000 <= abs64(new_r.raw())) {
                    const auto old_dt = core::parse_iso_date(old_sd);
                    if (!old_dt) continue;
                    if (abs64(core::days_from_civil(*new_dt) - core::days_from_civil(*old_dt)) <= 5) to_replace.insert(old_sd);
                }
            }
        }
        for (const auto& old_sd : to_replace) {
            db_->prepare("DELETE FROM stock_splits WHERE symbol = ? AND split_date = ?").bind_text(1, sym).bind_text(2, old_sd).run();
        }
    }
    for (const auto& [sd, r] : clean) {
        SqliteStmt st = db_->prepare(
            "INSERT INTO stock_splits(symbol, split_date, ratio, updated_at) VALUES (?, ?, ?, ?) "
            "ON CONFLICT(symbol, split_date) DO UPDATE SET ratio = excluded.ratio, updated_at = excluded.updated_at");
        st.bind_text(1, sym).bind_text(2, sd);
        codec::bind_real(st, 3, r.raw(), Ratio::kDecimals);
        st.bind_text(4, now_iso).run();
    }
    if (!sync_d.empty()) {
        db_->prepare("INSERT INTO stock_split_sync(symbol, synced_et_date, synced_at_utc) VALUES (?, ?, ?) "
                     "ON CONFLICT(symbol) DO UPDATE SET synced_et_date = CASE WHEN excluded.synced_et_date > "
                     "stock_split_sync.synced_et_date THEN excluded.synced_et_date ELSE stock_split_sync.synced_et_date END, "
                     "synced_at_utc = excluded.synced_at_utc")
            .bind_text(1, sym)
            .bind_text(2, sync_d)
            .bind_text(3, now_iso)
            .run();
    }
    tx.commit();
}

}  // namespace gt::storage
