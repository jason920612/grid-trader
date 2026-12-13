// GridTrader route C - AppSettings / PoolAllocation <-> Pydantic JSON and the settings split of backend/database.py:
//
//   GLOBAL_SETTING_FIELDS   in grid_trader.db  kv 'settings'           (+ broker_type of the unbound instance)
//   ACCOUNT_SETTING_FIELDS  in grid_trader_{account}.db kv 'account_settings'
//   SECRET_FIELDS           never in SQLite: the encrypted SecretsStore (secrets_store.hpp)
//
// merge_settings() is Database.get_settings(): AppSettings defaults <- global non-secret fields <- account
// non-secret fields <- broker_type / shioaji_simulation of the effective account <- secrets, then validated.
// A legacy plaintext secret still sitting in a raw dict wins over the store value (exactly the value Python's
// get_settings migration would move into the store before reading it back), so a read-only C++ instance sees the
// same settings without writing anything.
#pragma once

#include "storage/codec_common.hpp"
#include "storage/domain_models.hpp"

#include <array>
#include <map>
#include <string>
#include <string_view>

namespace gt::storage::codec {

inline constexpr std::array<std::string_view, 6> kGlobalSettingFields{
    "color_scheme", "default_currency", "telegram_bot_token", "telegram_chat_id", "access_pin", "access_pin_hash"};
inline constexpr std::array<std::string_view, 41> kAccountSettingFields{
    "broker_type", "account_label", "kill_switch", "fee_rate_pct", "monthly_fee_cap_usd", "overflow_fee_rate_pct",
    "overflow_min_fee_usd", "taf_fee_per_share_usd", "taf_max_fee_usd", "sec_fee_rate_per_million", "tw_fee_discount",
    "tw_odd_lot_min_fee_twd", "tw_common_lot_min_fee_twd", "tw_stock_tax_rate_pct", "tw_etf_tax_rate_pct",
    "open_buffer_minutes", "max_buy_gap_chase_pct", "max_sell_gap_drop_pct", "protect_sell_avg_cost",
    "enforce_rth_in_paper", "proximity_stage_pct", "proximity_withdraw_pct", "approach_alert_pct",
    "velocity_guard_enabled", "velocity_threshold_pct", "velocity_window_minutes", "velocity_reversal_pct",
    "velocity_cooldown_minutes", "reconcile_interval_minutes", "cash_reconcile_tolerance_usd", "auto_sync_broker_cash",
    "strict_live_balance_check", "block_buy_on_cash_mismatch", "protect_active_bot_reserve", "buy_cash_buffer_pct",
    "shioaji_api_key", "shioaji_secret_key", "shioaji_ca_path", "shioaji_ca_password", "shioaji_person_id",
    "shioaji_simulation"};
inline constexpr std::array<std::string_view, 5> kBrokerSecretFields{
    "shioaji_api_key", "shioaji_secret_key", "shioaji_ca_path", "shioaji_ca_password", "shioaji_person_id"};
inline constexpr std::array<std::string_view, 1> kGlobalSecretFields{"telegram_bot_token"};
inline constexpr std::array<std::string_view, 6> kSecretFields{
    "shioaji_api_key", "shioaji_secret_key", "shioaji_ca_path", "shioaji_ca_password", "shioaji_person_id",
    "telegram_bot_token"};
bool is_secret_field(std::string_view f) noexcept;

AppSettings decode_settings(const Json& j);
Json encode_settings(const AppSettings& s);

using SecretValues = std::map<std::string, std::string>;  // field -> value (SecretsStore::load_all)
AppSettings merge_settings(const Json& global_raw, const Json& account_raw, core::BrokerType effective_mode,
                           const SecretValues& secrets, bool allow_global_broker_plaintext = true);

AccountPools decode_pools(const Json& j);
Json encode_pools(const AccountPools& p);
AccountPools pools_from_text(std::string_view text);
std::string pools_to_text(const AccountPools& p);

// database.py default_pools_for_account: simulated cash only for the allow-list (paper, shioaji_sim, paper_tw,
// shioaji_tw_sim); every other account starts at 0 and unconfirmed.
AccountPools default_pools_for_account(core::BrokerType mode);
bool is_simulation_account(core::BrokerType mode) noexcept;
bool is_shioaji_sim_account(core::BrokerType mode) noexcept;
bool is_shioaji_account(core::BrokerType mode) noexcept;
// database.py is_pools_unconfirmed
bool is_pools_unconfirmed(const AccountPools& p, bool is_simulation);

}  // namespace gt::storage::codec
