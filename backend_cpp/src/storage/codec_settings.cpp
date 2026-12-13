// GridTrader route C - settings / pools codecs (see codec_settings.hpp).  Bounds = backend/models.py Field(...).
#include "storage/codec_settings.hpp"

namespace gt::storage::codec {
namespace {

Bounds range(double ge, double le) {
    Bounds b;
    b.ge = ge;
    b.le = le;
    return b;
}

}  // namespace

bool is_secret_field(std::string_view f) noexcept {
    for (const auto s : kSecretFields) {
        if (s == f) return true;
    }
    return false;
}

AppSettings decode_settings(const Json& j) {
    const Reader r(j, "AppSettings");
    AppSettings s;
    s.broker_type = r.en<core::BrokerType>("broker_type", s.broker_type);
    s.account_label = r.str("account_label", "");
    s.color_scheme = r.en<ColorScheme>("color_scheme", s.color_scheme);
    s.kill_switch = r.boolean("kill_switch", false);
    s.fee_rate_pct = r.dec<Ratio>("fee_rate_pct", s.fee_rate_pct, range(0.0, 5.0));
    s.monthly_fee_cap_usd = r.dec<Money>("monthly_fee_cap_usd", s.monthly_fee_cap_usd, range(0.0, 10'000'000.0));
    s.overflow_fee_rate_pct = r.dec<Ratio>("overflow_fee_rate_pct", s.overflow_fee_rate_pct, range(0.0, 10.0));
    s.overflow_min_fee_usd = r.dec<Money>("overflow_min_fee_usd", s.overflow_min_fee_usd, range(0.0, 500.0));
    s.taf_fee_per_share_usd = r.dec<Ratio>("taf_fee_per_share_usd", s.taf_fee_per_share_usd, range(0.0, 0.05));
    s.taf_max_fee_usd = r.dec<Money>("taf_max_fee_usd", s.taf_max_fee_usd, range(0.0, 100.0));
    s.sec_fee_rate_per_million = r.dec<Ratio>("sec_fee_rate_per_million", s.sec_fee_rate_per_million, range(0.0, 500.0));
    s.tw_fee_discount = r.dec<Ratio>("tw_fee_discount", s.tw_fee_discount, range(0.0, 1.0));
    s.tw_odd_lot_min_fee_twd = r.dec<Money>("tw_odd_lot_min_fee_twd", s.tw_odd_lot_min_fee_twd, range(0.0, 500.0));
    s.tw_common_lot_min_fee_twd =
        r.dec<Money>("tw_common_lot_min_fee_twd", s.tw_common_lot_min_fee_twd, range(0.0, 500.0));
    s.tw_stock_tax_rate_pct = r.dec<Ratio>("tw_stock_tax_rate_pct", s.tw_stock_tax_rate_pct, range(0.0, 5.0));
    s.tw_etf_tax_rate_pct = r.dec<Ratio>("tw_etf_tax_rate_pct", s.tw_etf_tax_rate_pct, range(0.0, 5.0));
    s.default_currency = r.en<Currency>("default_currency", s.default_currency);
    s.open_buffer_minutes = r.integer("open_buffer_minutes", s.open_buffer_minutes, range(0.0, 30.0));
    s.max_buy_gap_chase_pct = r.dec<Ratio>("max_buy_gap_chase_pct", s.max_buy_gap_chase_pct, range(0.1, 25.0));
    s.max_sell_gap_drop_pct = r.dec<Ratio>("max_sell_gap_drop_pct", s.max_sell_gap_drop_pct, range(0.1, 25.0));
    s.protect_sell_avg_cost = r.boolean("protect_sell_avg_cost", true);
    s.enforce_rth_in_paper = r.boolean("enforce_rth_in_paper", false);
    s.proximity_stage_pct = r.dec<Ratio>("proximity_stage_pct", s.proximity_stage_pct, range(0.0, 10.0));
    s.proximity_withdraw_pct = r.dec<Ratio>("proximity_withdraw_pct", s.proximity_withdraw_pct, range(0.2, 25.0));
    s.approach_alert_pct = r.dec<Ratio>("approach_alert_pct", s.approach_alert_pct, range(0.2, 25.0));
    s.velocity_guard_enabled = r.boolean("velocity_guard_enabled", false);
    s.velocity_threshold_pct = r.dec<Ratio>("velocity_threshold_pct", s.velocity_threshold_pct, range(0.5, 25.0));
    s.velocity_window_minutes = r.dec<Ratio>("velocity_window_minutes", s.velocity_window_minutes, range(0.5, 60.0));
    s.velocity_reversal_pct = r.dec<Ratio>("velocity_reversal_pct", s.velocity_reversal_pct, range(0.1, 10.0));
    s.velocity_cooldown_minutes =
        r.dec<Ratio>("velocity_cooldown_minutes", s.velocity_cooldown_minutes, range(0.5, 60.0));
    s.reconcile_interval_minutes = r.integer("reconcile_interval_minutes", s.reconcile_interval_minutes, range(1.0, 120.0));
    s.cash_reconcile_tolerance_usd =
        r.dec<Money>("cash_reconcile_tolerance_usd", s.cash_reconcile_tolerance_usd, range(0.0, 100'000.0));
    s.auto_sync_broker_cash = r.boolean("auto_sync_broker_cash", false);
    s.strict_live_balance_check = r.boolean("strict_live_balance_check", true);
    s.block_buy_on_cash_mismatch = r.boolean("block_buy_on_cash_mismatch", true);
    s.protect_active_bot_reserve = r.boolean("protect_active_bot_reserve", true);
    s.buy_cash_buffer_pct = r.dec<Ratio>("buy_cash_buffer_pct", s.buy_cash_buffer_pct, range(0.0, 20.0));
    s.shioaji_api_key = r.str("shioaji_api_key", "");
    s.shioaji_secret_key = r.str("shioaji_secret_key", "");
    s.shioaji_ca_path = r.str("shioaji_ca_path", "");
    s.shioaji_ca_password = r.str("shioaji_ca_password", "");
    s.shioaji_person_id = r.str("shioaji_person_id", "");
    s.shioaji_simulation = r.boolean("shioaji_simulation", true);
    s.telegram_bot_token = r.str("telegram_bot_token", "");
    s.telegram_chat_id = r.str("telegram_chat_id", "");
    s.access_pin = r.str("access_pin", "");
    s.access_pin_hash = r.str("access_pin_hash", "");
    return s;
}

Json encode_settings(const AppSettings& s) {
    Writer w;
    w.en("broker_type", s.broker_type).str("account_label", s.account_label).en("color_scheme", s.color_scheme);
    w.boolean("kill_switch", s.kill_switch).dec("fee_rate_pct", s.fee_rate_pct);
    w.dec("monthly_fee_cap_usd", s.monthly_fee_cap_usd).dec("overflow_fee_rate_pct", s.overflow_fee_rate_pct);
    w.dec("overflow_min_fee_usd", s.overflow_min_fee_usd).dec("taf_fee_per_share_usd", s.taf_fee_per_share_usd);
    w.dec("taf_max_fee_usd", s.taf_max_fee_usd).dec("sec_fee_rate_per_million", s.sec_fee_rate_per_million);
    w.dec("tw_fee_discount", s.tw_fee_discount).dec("tw_odd_lot_min_fee_twd", s.tw_odd_lot_min_fee_twd);
    w.dec("tw_common_lot_min_fee_twd", s.tw_common_lot_min_fee_twd).dec("tw_stock_tax_rate_pct", s.tw_stock_tax_rate_pct);
    w.dec("tw_etf_tax_rate_pct", s.tw_etf_tax_rate_pct).en("default_currency", s.default_currency);
    w.integer("open_buffer_minutes", s.open_buffer_minutes).dec("max_buy_gap_chase_pct", s.max_buy_gap_chase_pct);
    w.dec("max_sell_gap_drop_pct", s.max_sell_gap_drop_pct).boolean("protect_sell_avg_cost", s.protect_sell_avg_cost);
    w.boolean("enforce_rth_in_paper", s.enforce_rth_in_paper).dec("proximity_stage_pct", s.proximity_stage_pct);
    w.dec("proximity_withdraw_pct", s.proximity_withdraw_pct).dec("approach_alert_pct", s.approach_alert_pct);
    w.boolean("velocity_guard_enabled", s.velocity_guard_enabled).dec("velocity_threshold_pct", s.velocity_threshold_pct);
    w.dec("velocity_window_minutes", s.velocity_window_minutes).dec("velocity_reversal_pct", s.velocity_reversal_pct);
    w.dec("velocity_cooldown_minutes", s.velocity_cooldown_minutes);
    w.integer("reconcile_interval_minutes", s.reconcile_interval_minutes);
    w.dec("cash_reconcile_tolerance_usd", s.cash_reconcile_tolerance_usd);
    w.boolean("auto_sync_broker_cash", s.auto_sync_broker_cash);
    w.boolean("strict_live_balance_check", s.strict_live_balance_check);
    w.boolean("block_buy_on_cash_mismatch", s.block_buy_on_cash_mismatch);
    w.boolean("protect_active_bot_reserve", s.protect_active_bot_reserve).dec("buy_cash_buffer_pct", s.buy_cash_buffer_pct);
    w.str("shioaji_api_key", s.shioaji_api_key).str("shioaji_secret_key", s.shioaji_secret_key);
    w.str("shioaji_ca_path", s.shioaji_ca_path).str("shioaji_ca_password", s.shioaji_ca_password);
    w.str("shioaji_person_id", s.shioaji_person_id).boolean("shioaji_simulation", s.shioaji_simulation);
    w.str("telegram_bot_token", s.telegram_bot_token).str("telegram_chat_id", s.telegram_chat_id);
    w.str("access_pin", s.access_pin).str("access_pin_hash", s.access_pin_hash);
    return w.take();
}

AppSettings merge_settings(const Json& global_raw, const Json& account_raw, core::BrokerType effective_mode,
                           const SecretValues& secrets, bool allow_global_broker_plaintext) {
    Json merged = encode_settings(AppSettings{});
    const auto plaintext = [](const Json& raw, std::string_view f) -> std::string {
        if (!raw.is_object()) return {};
        const auto it = raw.find(std::string(f));
        return (it != raw.end() && it->is_string()) ? it->get<std::string>() : std::string();
    };
    for (const auto f : kGlobalSettingFields) {
        if (!is_secret_field(f) && global_raw.is_object() && global_raw.contains(std::string(f))) {
            merged[std::string(f)] = global_raw.at(std::string(f));
        }
    }
    for (const auto f : kAccountSettingFields) {
        if (!is_secret_field(f) && account_raw.is_object() && account_raw.contains(std::string(f))) {
            merged[std::string(f)] = account_raw.at(std::string(f));
        }
    }
    merged["broker_type"] = std::string(core::to_string(effective_mode));
    merged["shioaji_simulation"] = is_shioaji_sim_account(effective_mode);
    for (const auto f : kSecretFields) {
        // P1-26: encrypted SecretsStore ALWAYS takes precedence over any stale legacy SQLite plaintext so key rotation
        // never silently reverts; global plaintext broker secrets NEVER bleed into non-owner accounts!
        std::string v;
        if (const auto it = secrets.find(std::string(f)); it != secrets.end()) v = it->second;
        if (v.empty()) v = plaintext(account_raw, f);
        if (v.empty()) {
            const bool is_global_secret = std::find(kGlobalSecretFields.begin(), kGlobalSecretFields.end(), f) != kGlobalSecretFields.end();
            if (is_global_secret || allow_global_broker_plaintext) v = plaintext(global_raw, f);
        }
        merged[std::string(f)] = v;
    }
    return decode_settings(merged);
}

AccountPools decode_pools(const Json& j) {
    const Reader r(j, "PoolAllocation");
    Bounds ge0;
    ge0.ge = 0.0;
    Bounds pct;
    pct.ge = 0.0;
    pct.le = 100.0;
    AccountPools p;
    p.version = r.integer("version", 1);
    p.total_capital_usd = r.dec<Money>("total_capital_usd", Money{}, ge0);
    p.core_stock_target_pct = r.dec<Ratio>("core_stock_target_pct", p.core_stock_target_pct, pct);
    p.emergency_reserve_target_pct = r.dec<Ratio>("emergency_reserve_target_pct", p.emergency_reserve_target_pct, pct);
    p.wide_grid_target_pct = r.dec<Ratio>("wide_grid_target_pct", p.wide_grid_target_pct, pct);
    // D06-P1-8 + D07-P2-5: require critical cash fields and reject negative reserves/skimmed (never default to paper seed!)
    p.emergency_cash_usd = r.dec<Money>("emergency_cash_usd", ge0);
    p.broker_cash_usd = r.dec<Money>("broker_cash_usd");  // may be negative (T+2 overdraft)
    p.skimmed_cash_pool_usd = r.dec<Money>("skimmed_cash_pool_usd", Money{}, ge0);
    p.sgov_parked_usd = r.dec<Money>("sgov_parked_usd", Money{}, ge0);
    p.balance_confirmed = r.opt_bool("balance_confirmed");
    return p;
}

Json encode_pools(const AccountPools& p) {
    Writer w;
    w.integer("version", p.version).dec("total_capital_usd", p.total_capital_usd);
    w.dec("core_stock_target_pct", p.core_stock_target_pct);
    w.dec("emergency_reserve_target_pct", p.emergency_reserve_target_pct);
    w.dec("wide_grid_target_pct", p.wide_grid_target_pct).dec("emergency_cash_usd", p.emergency_cash_usd);
    w.dec("broker_cash_usd", p.broker_cash_usd).dec("skimmed_cash_pool_usd", p.skimmed_cash_pool_usd);
    w.dec("sgov_parked_usd", p.sgov_parked_usd).opt_bool("balance_confirmed", p.balance_confirmed);
    return w.take();
}

AccountPools pools_from_text(std::string_view text) { return decode_pools(parse_json(text)); }
std::string pools_to_text(const AccountPools& p) { return dump_json(encode_pools(p)); }

bool is_simulation_account(core::BrokerType mode) noexcept {
    switch (mode) {
        case core::BrokerType::Paper:
        case core::BrokerType::ShioajiSim:
        case core::BrokerType::PaperTw:
        case core::BrokerType::ShioajiTwSim:
            return true;
        case core::BrokerType::ShioajiLive:
        case core::BrokerType::Ibkr:
        case core::BrokerType::ShioajiTwLive:
            return false;
    }
    return false;
}

bool is_shioaji_sim_account(core::BrokerType mode) noexcept {
    return mode == core::BrokerType::ShioajiSim || mode == core::BrokerType::ShioajiTwSim;
}

bool is_shioaji_account(core::BrokerType mode) noexcept {
    return mode == core::BrokerType::ShioajiSim || mode == core::BrokerType::ShioajiLive ||
           mode == core::BrokerType::ShioajiTwSim || mode == core::BrokerType::ShioajiTwLive;
}

AccountPools default_pools_for_account(core::BrokerType mode) {
    AccountPools p;
    if (!is_simulation_account(mode)) {
        p.balance_confirmed = false;
        return p;
    }
    if (core::market_of(mode) == core::Market::TW) {
        p.total_capital_usd = Money::from_units(1'000'000);
        p.emergency_cash_usd = Money::from_units(300'000);
        p.broker_cash_usd = Money::from_units(700'000);
    } else {
        p.total_capital_usd = Money::from_units(77'089);
        p.emergency_cash_usd = Money::from_units(23'127);
        p.broker_cash_usd = Money::from_units(53'962);
    }
    p.balance_confirmed = true;
    return p;
}

bool is_pools_unconfirmed(const AccountPools& p, bool is_simulation) {
    if (is_simulation) return false;
    if (p.balance_confirmed == true) return false;
    if (p.balance_confirmed == false) return true;
    const Money placeholder = Money::from_units(23'127);
    const Money diff = p.emergency_cash_usd - placeholder;
    const bool near = (diff.is_negative() ? -diff : diff) < Money::from_raw(100);  // abs(... - 23127) < 0.01
    return p.version <= 1 && p.broker_cash_usd.is_zero() && p.sgov_parked_usd.is_zero() &&
           p.skimmed_cash_pool_usd.is_zero() && near;
}

}  // namespace gt::storage::codec
