// GridTrader route C - M4-C2 account operations behind PUT /api/settings, POST /api/paper/reset and the startup demo
// seed (backend/engine/strategy_engine.py):
//
//   reset_paper_sandbox   reset_paper_sandbox (1127-1148): paper / paper_tw ledger AND paper broker only, else
//                         EngineError with Python's exact message (the route answers 403).  Clears the simulated price
//                         overrides (md), wipes the ledger (storage::reset_ledger), forgets the paper broker's resting /
//                         cancelled orders, resets the last reconciliation, the live balance cache (post-snapshot BUYs
//                         included) and the cash-block alert state, emits "refresh" {"reset": true} and touches the
//                         snapshot.  Returns {"ok": true, "message": "已清空模擬盤測試帳本與部位"}.
//   apply_settings        apply_settings_atomic (1234-1286) of a bound (multi-account) engine: kill_switch is dropped
//                         from the patch, a PIN hash override / clear sets access_pin_hash + access_pin, the patch is
//                         merged into the stored settings, proximity_withdraw_pct must exceed proximity_stage_pct, the
//                         AppSettings rules are applied, and ONLY the patched fields are persisted
//                         (storage::save_settings).  broker_changed = a shioaji_* value differs from the stored one.
//                         A broker_type other than the bound account is refused (use the account switcher);
//                         confirm_live_switch is therefore never consulted.  Every Python ValueError / ValidationError
//                         (and SecretsDecryptError, which main.py also maps to 400) -> EngineError(message).
//                         `settings` = the settings re-read after the save (what reload_broker would use).
//   seed_initial_demo_data_if_empty  (1394-1540) US `paper` only, once (ledger kv demo_seeded_once): SMH wide grid
//                         holding a filled first tranche (+ its order, fill chunk and the cash debit) and a GRID wide grid
//                         monitoring.  Quotes are read first, then every write lands in ONE ledger transaction.
#pragma once

#include "engine/engine_context.hpp"
#include "storage/data_store.hpp"

#include <optional>
#include <string>

namespace gt::engine {

Json reset_paper_sandbox(EngineContext& ctx, feeds::MarketDataProvider* md);

struct ApplySettingsResult {
    bool broker_changed{false};
    storage::AppSettings settings;
};
ApplySettingsResult apply_settings(EngineContext& ctx, storage::DataStore& store, const Json& patch,
                                   bool confirm_live_switch, const std::optional<std::string>& pin_hash_override,
                                   bool clear_pin);

bool seed_initial_demo_data_if_empty(EngineContext& ctx);

}  // namespace gt::engine
