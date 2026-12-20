// GridTrader route C - M4-C1 custom-ETF grid bots: market view + planning (backend/engine/etf_bot.py ETFMarket,
// _snapshot_etf_market, _etf_market_blocker, _cached_etf_market, _etf_bot_value, _plan_etf_tranches,
// _etf_budget_error, _etf_reference_high, _rebuild_etf_tiers, _replan_unfired_etf_tranches, _sync_etf_rows,
// _bots_of_etf, _assert_etf_deletable, _validate_etf_weights_for_bots, _sync_etf_definition_to_bots).
//
// A custom-ETF bot trades a basket as if it were one stock: every bot price (triggers, average cost, take-profit
// lines, trailing high) is the ETF's synthetic NAV, and its shares live in bot.etf_constituents (never mixed with
// the ETF's manual holdings, manual spot positions or other bots).  One decision = one snapshot (quotes + NAV), so
// the trigger check and the order prices can never disagree.
#pragma once

#include "engine/etf/etf_bot_math.hpp"
#include "engine/etf/etf_nav.hpp"
#include "market/session_info.hpp"

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace gt::engine::etf {

inline constexpr const char* kHaltKill = "帳號急停";
inline constexpr const char* kHaltPaused = "機器人暫停";
inline constexpr const char* kHaltBuyPaused = "已停止加碼";
inline constexpr const char* kHaltSelling = "停利賣出中，不反向買進";
// V-P1-2: permanent rejection halts are NOT auto-resumed by can_resume() on the next tick; only explicit user
// pause/resume clears them.
inline constexpr const char* kHaltRejectPermanent = "券商拒單中止補單";
inline constexpr const char* kHaltRejectCap = "連續拒單已達上限";

[[nodiscard]] inline bool is_resumable_halt(std::string_view reason) noexcept {
    return reason == kHaltKill || reason == kHaltPaused || reason == kHaltBuyPaused || reason == kHaltSelling;
}

struct EtfMarket {
    storage::CustomEtf etf;
    market::MarketSessionInfo session;
    QuoteMap quotes;                   // effective quotes (outside regular hours an extended print is the live price)
    std::map<std::string, Px> prices;  // usable for valuation
    Px nav;
    bool nav_ok{false};
    std::string nav_reason;
};

// _load_bot_etf: the ETF of THIS account (EngineError otherwise).
storage::CustomEtf load_bot_etf(EngineContext& ctx, const std::string& custom_etf_id);
// Real tradable symbols behind a bot (what must be quoted / subscribed).
std::vector<std::string> etf_bot_symbols(const storage::BotConfig& bot, const storage::CustomEtf* etf);
EtfMarket snapshot_market(EngineContext& ctx, const storage::CustomEtf& etf, const storage::BotConfig* bot = nullptr,
                          const QuoteMap* quotes = nullptr);
// Why the basket may not be priced / sent now ("" = fine); every current constituent must pass.
std::string market_blocker(EngineContext& ctx, const EtfMarket& m, bool planning = false, bool for_exit = false,
                           bool allow_thin_buy = false, bool require_nav = true);
// (prices, nav) from cached quotes only (safe inside a transaction); nullopt when not fully known.
struct CachedMarket {
    storage::CustomEtf etf;
    std::map<std::string, Px> prices;
    Px nav;
};
std::optional<CachedMarket> cached_market(EngineContext& ctx, const storage::BotConfig& bot,
                                          const storage::AppSettings* s = nullptr);
// Market value of the bot's own shares; a constituent without a usable price counts at cost.
Money etf_bot_value(const storage::BotConfig& bot, const std::map<std::string, Px>& prices);

struct Shortfall {
    std::int64_t tranche_index{0};
    std::string symbol;
    std::string name_zh;
    Money leg_budget;
    Px est_price;
    Money one_share_cost;
};
struct TranchePlanResult {
    std::vector<storage::TrancheState> tranches;
    std::vector<Shortfall> shortfalls;
    Money min_budget;
};
struct TranchePlanArgs {
    Money budget;
    std::vector<Ratio> weights;
    std::vector<Ratio> drops;
    storage::AnchorMode anchor_mode{storage::AnchorMode::DeepDip};
    Px reference_high;
    Ratio slippage_pct;
    std::optional<Px> t1_anchor;
    std::set<std::int64_t> skip_indexes;
};
// Every batch must buy at least 1 share of every constituent (A1).
TranchePlanResult plan_etf_tranches(EngineContext& ctx, const std::vector<storage::EtfConstituent>& constituents,
                                    const std::map<std::string, Px>& prices, Px nav, const TranchePlanArgs& a,
                                    const storage::AppSettings* s_in = nullptr);
std::string budget_error(EngineContext& ctx, const std::string& ticker, const std::vector<Shortfall>& shortfalls, Money min_budget);
Json shortfall_json(const Shortfall& s);
// _etf_reference_high: requested (>= nav) or the synthetic 52-week NAV high (live accounts need real complete bars).
Px etf_reference_high(EngineContext& ctx, const storage::CustomEtf& etf, const EtfMarket& m, std::optional<Px> requested);

void label_etf_tiers(std::vector<storage::TakeProfitTierState>& tiers);
void rebuild_etf_tiers(storage::BotConfig& bot, bool reset = false);
storage::EtfConstituent blank_row(const storage::EtfConstituent& c);
void apply_etf_replan(storage::BotConfig& bot, const std::vector<storage::TrancheState>& planned, bool allocations);
void replan_unfired(EngineContext& ctx, storage::BotConfig& bot, const storage::CustomEtf& etf,
                    const std::map<std::string, Px>& prices, Px nav, const storage::AppSettings* s = nullptr);
TranchePlanArgs bot_plan_args(const storage::BotConfig& bot);

// ETF-definition protection.
std::vector<storage::BotConfig> bots_of_etf(EngineContext& ctx, const std::string& etf_id);
void assert_etf_deletable(EngineContext& ctx, const storage::CustomEtf& etf);
void validate_etf_weights_for_bots(EngineContext& ctx, const storage::CustomEtf& etf,
                                   const std::vector<storage::EtfConstituent>& new_rows, const QuoteMap& quotes);
void sync_etf_rows(EngineContext& ctx, storage::BotConfig& bot, const storage::CustomEtf& etf);
std::int64_t sync_etf_definition_to_bots(EngineContext& ctx, const storage::CustomEtf& etf, const QuoteMap& quotes);

}  // namespace gt::engine::etf
