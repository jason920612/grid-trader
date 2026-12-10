// GridTrader route C - M4-C2 settings writer (see settings_writer.hpp).
#include "storage/settings_writer.hpp"

#include "core/text.hpp"
#include "storage/codec_settings.hpp"

#include <optional>
#include <string_view>
#include <vector>

namespace gt::storage {
namespace {

bool wanted(const std::set<std::string>& fields, std::string_view f) { return fields.count(std::string(f)) != 0; }

// str(existing_cfg.get("broker_type") or "paper").strip() when it is an account id, else "paper".  A non-string
// value can never str() to an account id, so only strings are considered.
std::string previous_global_broker(const codec::Json& existing) {
    const auto it = existing.find("broker_type");
    if (it == existing.end() || !it->is_string()) return "paper";
    const std::string_view v = core::text::py_strip(it->get_ref<const std::string&>());
    return core::parse_enum<core::BrokerType>(v) ? std::string(v) : std::string("paper");
}

}  // namespace

void save_settings(DataStore& store, core::BrokerType account, const AppSettings& s,
                   const std::set<std::string>& fields_to_update, const std::string& now_iso) {
    if (store.read_only()) throw ReadOnlyViolation("read-only data store: save_settings");
    const std::string mode(core::to_string(account));
    ConfigDb& cfg = store.config();
    const codec::Json values = codec::encode_settings(s);  // AppSettings.model_dump()
    std::vector<std::string> global_fields;
    std::vector<std::string> account_fields;
    for (const auto f : codec::kGlobalSettingFields) {
        if (!codec::is_secret_field(f) && wanted(fields_to_update, f)) global_fields.emplace_back(f);
    }
    for (const auto f : codec::kAccountSettingFields) {
        if (!codec::is_secret_field(f) && wanted(fields_to_update, f)) account_fields.emplace_back(f);
    }
    if (!global_fields.empty()) (void)cfg.global_settings_raw();  // P2-7: refuse a corrupt row BEFORE any write

    // 0) secrets (strictly scoped to fields_to_update)
    SecretMap secret_vals;
    for (const auto f : codec::kSecretFields) {
        if (wanted(fields_to_update, f)) secret_vals[std::string(f)] = values.at(std::string(f)).get<std::string>();
    }
    if (!secret_vals.empty()) {
        std::optional<std::string> legacy;
        if (const auto owner = cfg.legacy_secrets_owner_mode()) legacy = std::string(core::to_string(*owner));
        store.secrets().save_changed(secret_vals, mode, legacy);
        bool broker_credential = false;
        for (const auto f : codec::kBrokerSecretFields) {
            const auto it = secret_vals.find(std::string(f));
            if (it != secret_vals.end() && !core::text::py_strip(it->second).empty()) broker_credential = true;
        }
        if (codec::is_shioaji_account(account) && broker_credential && cfg.legacy_credentials_need_assignment()) {
            cfg.set_kv("legacy_credentials_need_assignment", "0", now_iso);
        }
    }

    // 1) global fields -> config kv 'settings' (read-merge-write)
    // P1-26: also scrub residual plaintext secrets from grid_trader.db whenever ANY secret field is rotated/cleared.
    const bool scrub_secrets = !secret_vals.empty();
    if (!global_fields.empty() || scrub_secrets) {
        cfg.atomic([&] {
            const codec::Json existing = cfg.global_settings_raw();
            bool has_plain = false;
            if (existing.is_object()) {
                for (const auto f : codec::kSecretFields) {
                    const std::string k(f);
                    if (existing.contains(k) && existing.at(k).is_string() && !existing.at(k).get<std::string>().empty()) {
                        has_plain = true;
                        break;
                    }
                }
            }
            if (!global_fields.empty() || has_plain) {
                codec::Json payload = existing;
                for (const auto f : codec::kSecretFields) payload[std::string(f)] = "";
                for (const auto& f : global_fields) payload[f] = values.at(f);
                payload["broker_type"] = previous_global_broker(existing);
                cfg.set_kv("settings", codec::python_json_dumps(payload), now_iso);
            }
        });
    }

    // 2) account fields -> ledger kv 'account_settings' (read-merge-write)
    if (!account_fields.empty() || scrub_secrets) {
        LedgerDb& ledger = store.ledger(account);
        ledger.atomic([&] {
            codec::Json payload = ledger.account_settings_raw();
            bool has_plain = false;
            if (payload.is_object()) {
                for (const auto f : codec::kSecretFields) {
                    if (payload.contains(std::string(f))) {
                        has_plain = true;
                        break;
                    }
                }
            }
            if (!account_fields.empty() || has_plain) {
                for (const auto f : codec::kSecretFields) payload.erase(std::string(f));
                for (const auto& f : account_fields) payload[f] = values.at(f);
                payload["broker_type"] = mode;
                payload["shioaji_simulation"] = codec::is_shioaji_sim_account(account);
                ledger.set_kv("account_settings", codec::python_json_dumps(payload), now_iso);
            }
        });
    }
}

void reset_ledger(LedgerDb& ledger, const std::string& now_iso) {
    ledger.atomic([&] {
        SqliteDb& db = ledger.db();
        for (const char* t : {"bots", "pending_signals", "orders", "order_fills", "cashflow_ledger", "manual_positions",
                              "manual_realized_pnl", "custom_etfs", "compensation_queue"}) {
            db.exec(std::string("DELETE FROM ") + t);
        }
        db.exec("DELETE FROM kv_store WHERE key IN ('pools', 'velocity_guard_state', 'archived_custom_etf_realized_pnl_usd') OR key LIKE 'pos_prot:%'");
        db.prepare("INSERT INTO kv_store(key, value, updated_at) VALUES ('demo_seeded_once', '1', ?) "
                   "ON CONFLICT(key) DO UPDATE SET value = '1', updated_at = excluded.updated_at")
            .bind_text(1, now_iso)
            .run();
    });
}

}  // namespace gt::storage
