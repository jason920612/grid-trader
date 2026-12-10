// GridTrader route C - M4-C1 custom-ETF CRUD (strategy_engine.py create_custom_etf / update_custom_etf /
// delete_custom_etf / list_custom_etfs + the models.py CreateCustomETFRequest / UpdateCustomETFRequest validators).
//
//   validation  2..12 constituents, no duplicates, each weight rounded to 2 dp within [0.01, 100], weights summing to
//               100 % (+/- 0.1); every symbol validated for the ACCOUNT market (a TW ETF only holds TW codes, a US ETF
//               only US tickers); the ticker may not equal a constituent, a built-in catalog symbol or (TW) a
//               numeric listed-stock code format; tickers are unique per account.
//   create      base prices = today's usable quotes (per-symbol session date + provenance), base NAV 100;
//               idempotent per key (kind "custom_etf").
//   update      removing a constituent is refused while it holds shares, has working / review orders, queued
//               compensation rows or tentative-price fills; a weight change is validated against every bot of the
//               ETF (each unfired batch must still buy >= 1 share) and rebases the NAV (rebase_nav).
//   delete      refused while a bot uses the ETF, while any open / review / tentative order or processing row remains,
//               or while constituents hold shares (unless transferred to manual positions with their cost basis);
//               working orders are cancelled first; realized PnL is archived; queued rows are cancelled.
#pragma once

#include "engine/etf/etf_rebase.hpp"

#include <optional>
#include <string>
#include <vector>

namespace gt::engine::etf {

struct ConstituentInput {
    std::string symbol;
    Ratio target_weight_pct;
    std::string name_zh;
    std::string role;
};

struct CreateEtfRequest {
    std::string ticker;
    std::string name;
    std::string theme_id = "custom";
    std::string theme_label;
    std::string thesis;
    Ratio slippage_limit_pct = Ratio::from_raw(35'000'000);  // 0.35
    std::vector<ConstituentInput> constituents;
    std::string idempotency_key;
};

struct UpdateEtfRequest {
    std::optional<std::string> name;
    std::optional<Ratio> slippage_limit_pct;
    std::optional<std::vector<ConstituentInput>> constituents;
};

// models._validate_etf_constituent_list (+ symbol / weight field validators); returns the normalized list.
std::vector<ConstituentInput> validate_constituents(EngineContext& ctx, const std::vector<ConstituentInput>& items);

Json create_custom_etf(EngineContext& ctx, const CreateEtfRequest& req);
std::optional<Json> update_custom_etf(EngineContext& ctx, const std::string& etf_id, const UpdateEtfRequest& req);
bool delete_custom_etf(EngineContext& ctx, const std::string& etf_id, bool transfer_shares_to_manual);
Json list_custom_etfs(EngineContext& ctx);

}  // namespace gt::engine::etf
