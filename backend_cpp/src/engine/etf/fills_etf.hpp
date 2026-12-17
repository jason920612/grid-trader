// GridTrader route C - M4-C1 custom-ETF fill settlement (strategy_engine.py _apply_custom_etf_fill and
// etf_bot.py _apply_etf_bot_buy_fill / _apply_etf_bot_sell_fill / _etf_skim_delta / _start_next_etf_cycle /
// _maybe_arm_etf_trailing / _align_etf_avg_cost).
//
// Like fills.hpp, every function MUST run inside LedgerDb::atomic() (require_open_transaction): constituent shares,
// exact cost basis, realized PnL, skim, cash pools, basket legs and the cashflow audit row land together or not at
// all; events are RETURNED, never emitted from inside the transaction.
//   manual ETF  (leg_type custom_etf, bot_id = ETF id): the ETF's own constituent rows; BUY cash -= gross + fee,
//               SELL cash += gross - fee with pro-rata cost basis and an audit row; an over-fill is alerted, never
//               dropped; a fill for an unknown constituent adds it at 0.01 % weight.
//   ETF bot     the bot's OWN constituent rows; avg_cost is the basket cost on the NAV scale (so nav / avg - 1 is the
//               basket return); take-profit skim on the NET profit of the whole basket (a later loser gives back what
//               was over-skimmed); flat + auto_reset rolls the cycle.
#pragma once

#include "engine/fills.hpp"
#include "engine/tentative_price.hpp"

#include <map>
#include <optional>
#include <string>
#include <utility>

namespace gt::engine {
struct CorrectionCapture;
}

namespace gt::engine::etf {

// Split only a proven cross-constituent close. Returned executions have already
// debited cash. The caller reapplies their positions after the normal rollover.
using ReopeningBuys = std::vector<std::pair<storage::OrderRecord, FillDelta>>;
ReopeningBuys detach_reopening_buys(EngineContext& ctx, storage::BotConfig& bot,
                                     const storage::OrderRecord& sale, const FillDelta& d);

Money basket_skim_delta(EngineContext& ctx, const storage::BotConfig& bot, const storage::OrderRecord& order,
                        Money delta_realized, Money skimmed_pool);

// A custom_etf-leg fill; a fill for a deleted ETF is settled into spot / cash (late_fill_recovered), never dropped.
FillResult apply_custom_etf_fill(EngineContext& ctx, storage::OrderRecord& order, const FillDelta& d, const storage::AppSettings& s);
FillResult apply_etf_bot_buy_fill(EngineContext& ctx, storage::BotConfig& bot, std::optional<std::int64_t> tranche_index,
                                  const FillDelta& d, storage::OrderRecord& order, const storage::AppSettings& s);
FillResult apply_etf_bot_sell_fill(EngineContext& ctx, storage::BotConfig& bot, std::optional<std::int64_t> tier_index,
                                   const FillDelta& d, storage::OrderRecord& order, const storage::AppSettings& s);

// M4-Fix-1 P1-12: the broker finalized a tentative fill price - move cash, cost basis / avg cost, realized PnL, skim
// and the audit row by EXACTLY the difference (inside LedgerDb::atomic(); `pools` is saved by the caller).
//   custom ETF leg  strategy_engine._apply_tentative_price_correction custom_etf branch (deleted ETF: manual
//                   position / archived ETF realized PnL)
//   ETF bot order   etf_bot._apply_etf_bot_price_correction
struct PriceCorrection {
    Money cash_delta;  // BUY: positive when cheaper; SELL: positive when higher
    Money gross_diff;  // new gross - old gross
    Money fee_diff;    // new fee - old fee
    Px old_price;
    Px new_price;
    std::map<std::string, std::pair<Money, Money>> per_fill_diffs;  // fill_id -> (cost_diff, gross_diff)
    std::map<std::string, FillAmounts> per_fill_amounts;            // R11-16: exact old/new per-fill amounts
    bool fee_only{false};
};
void apply_custom_etf_price_correction(EngineContext& ctx, storage::OrderRecord& order, storage::AccountPools& pools,
                                       const PriceCorrection& c, CorrectionCapture* corr_cap = nullptr);
void apply_etf_bot_price_correction(EngineContext& ctx, storage::BotConfig& bot, storage::OrderRecord& order,
                                    storage::AccountPools& pools, const PriceCorrection& c, const std::string& label,
                                    CorrectionCapture* corr_cap = nullptr);

bool maybe_arm_etf_trailing(storage::BotConfig& bot, Px nav);
void align_etf_avg_cost(storage::BotConfig& bot, Px nav, Money market_value);
// Events that are UI-only (emitted, never pushed to Telegram).
[[nodiscard]] bool is_silent_fill_alert(const std::string& type) noexcept;

}  // namespace gt::engine::etf
