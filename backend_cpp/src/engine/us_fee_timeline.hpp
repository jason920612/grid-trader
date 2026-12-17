#pragma once

#include "engine/engine_context.hpp"
#include "engine/tentative_price.hpp"
#include "market/fees_us.hpp"
#include "engine/reservations.hpp"

#include <map>
#include <set>

namespace gt::engine {

void save_grid_edit_basis(EngineContext& ctx, const storage::BotConfig& bot,
                          const std::map<std::int64_t, Money>& basis);
void save_grid_remap(EngineContext& ctx, const std::string& id, Json& checkpoint);
std::optional<BuyReplaySplit> replay_edited_grid_fees(EngineContext& ctx, storage::BotConfig& bot,
    const storage::OrderRecord& order, const std::map<std::string, FillAmounts>& amounts, Money fee_diff);

void save_us_fee_settings(EngineContext& ctx, const storage::OrderFill& fill, const storage::AppSettings& settings);
market::UsFeeParams us_fee_params(const storage::AppSettings& settings);

// A month's actual execution sequence, including volume-only legacy rows.
using UsFeeHistory = std::map<std::string, std::vector<storage::LedgerDb::FeeSlice>>;
UsFeeHistory us_fee_history(EngineContext& ctx, const std::vector<storage::OrderFill>& rows);

struct UsFeePlan {
    Money total{};
    std::vector<Money> marginal;
};

Money next_fill_fee(EngineContext& ctx, const storage::OrderRecord& order, Shares delta, Px price,
                    Money gross, const storage::AppSettings& settings, Money extra_monthly_volume = {},
                    std::optional<Money> used_before = {});

void redistribute_us_minimum(EngineContext& ctx, storage::OrderRecord& order, const storage::AppSettings& s);

struct PendingUsBuy {
    Money gross;
    bool unconfirmed;
    bool broker_open;
    Money booked{}, paid{}, promo{};
};

// Reuse the same ledger snapshot for the cash gate, preview and quantity search.
struct UsBuyBook {
    std::vector<PendingUsBuy> pending;
    Money remaining_cap{}, reserved{};
    Money incremental(Money gross, const storage::AppSettings& settings) const;
};

Money booked_us_promo(EngineContext& ctx, const storage::OrderRecord& order, Money cap);
void reserve_us_buys(EngineContext& ctx, const storage::AppSettings& settings, std::vector<PendingUsBuy>& pending,
                     BuyReservations& reserves, UsBuyBook* us_book);

struct UsFeeInsertion {
    std::optional<Money> used_before;
    UsFeeHistory displaced;
};
UsFeeInsertion us_fee_before_insert(EngineContext& ctx, const std::string& created_at,
                                      const std::optional<std::string>& deal_seq = {},
                                      const std::string& order_id = {});

void verify_downstream_us_fees(EngineContext& ctx, const std::string& origin, const UsFeeHistory& history);
UsFeePlan corrected_us_fees(EngineContext& ctx, const storage::OrderRecord& order,
                            const std::vector<storage::OrderFill>& rows, const UsFeeHistory& history,
                            Money target, const std::vector<std::pair<Px, Money>>& chunks,
                            const storage::AppSettings& settings, bool require_history = false);

// Invoked inside the correction transaction after the principal and owner writes.
void cascade_us_fees(EngineContext& ctx, const std::string& origin, const UsFeeHistory& before,
                     const storage::AppSettings& settings, Json* journal = nullptr, bool require_history = false);
// Reversal needs the downstream owners restored before comparing the origin's snapshot.
void cascade_us_fees_for_reversal(EngineContext& ctx, const std::string& origin, const UsFeeHistory& before,
                                  const storage::AppSettings& settings, const std::map<std::string, Money>& restored_gross,
                                  const std::set<std::string>& restored = {});

}  // namespace gt::engine
