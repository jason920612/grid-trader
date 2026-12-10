// GridTrader route C - M4-C2 settings writer: backend/database.py Database.save_settings(settings,
// sync_active_mode=False, fields_to_update=...) of a FIXED-mode (multi-account) Database bound to `account`, and
// Database.reset_active_ledger.
//
//   secrets   SECRET_FIELDS in fields_to_update -> SecretsStore::save_changed(scope = account, legacy owner = config
//             kv 'legacy_secrets_owner_mode'); a non-blank Shioaji credential saved on a Shioaji account clears config
//             kv legacy_credentials_need_assignment ("1" -> "0").
//   global    non-secret GLOBAL_SETTING_FIELDS in fields_to_update -> read-merge-write of config kv 'settings' in ONE
//             BEGIN IMMEDIATE: every secret key scrubbed to "", broker_type kept at the previous valid account id
//             (else "paper"): a bound account never re-points the global foreground account.
//   account   non-secret ACCOUNT_SETTING_FIELDS in fields_to_update -> read-merge-write of the ledger kv
//             'account_settings' in ONE BEGIN IMMEDIATE: secret keys removed, broker_type / shioaji_simulation forced
//             to the account.
// Values are AppSettings' Pydantic dump (codec::encode_settings); payloads are written like Python
// json.dumps(obj, ensure_ascii=False) (codec::python_json_dumps) keeping dict insertion order, i.e. byte-identical
// rows.  Fields outside fields_to_update are never touched (P1-3: concurrent PIN / Telegram / kill-switch writers are
// never clobbered).  Hardening vs Python: a present-but-corrupt global settings row is never overwritten
// (ConfigCorruptError, M2 red-team P2-7; checked before any write) and a read-only DataStore throws ReadOnlyViolation.
#pragma once

#include "core/enums.hpp"
#include "storage/data_store.hpp"
#include "storage/domain_models.hpp"
#include "storage/ledger_db.hpp"

#include <set>
#include <string>

namespace gt::storage {

void save_settings(DataStore& store, core::BrokerType account, const AppSettings& s,
                   const std::set<std::string>& fields_to_update, const std::string& now_iso);

// reset_active_ledger: ONE transaction deleting bots, pending_signals, orders, order_fills, cashflow_ledger,
// manual_positions, manual_realized_pnl, custom_etfs, compensation_queue and the kv rows pools /
// velocity_guard_state / archived_custom_etf_realized_pnl_usd, then kv demo_seeded_once = '1' (P2-1: never re-seed).
void reset_ledger(LedgerDb& ledger, const std::string& now_iso);

}  // namespace gt::storage
