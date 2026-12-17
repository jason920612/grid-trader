// GridTrader route C - M4-C1 custom-ETF grid bots: baskets (backend/engine/etf_bot.py _etf_inflight, _etf_baskets,
// _find_etf_basket, _etf_missing, _refresh_etf_basket_status, _unfire_etf_basket, _halt_etf_baskets,
// _hold_etf_leg_after_user_cancel, _note_etf_leg_failure, _free_etf_bot_shares, _split_etf_order,
// _execute_etf_bot_leg, _send_etf_basket, _record_etf_send, _etf_basket_event, _close_etf_comp).
//
// One trigger produces several orders, so a tranche / tier is a BASKET (etf_basket_id) of etf_legs.  What still has
// to be sent is always DERIVED (planned - filled - live orders - queued rows): there is no separate gap counter a
// crash, a late fill or an external cancel could leave wrong.  Every constituent order goes through OrderGateway
// (kill switch, guards, anti-default cash gate, free-share gate, durable PendingSubmit pre-write); one failing leg
// never blocks the others, except when the broker itself is unclear (unknown / offline) or the kill switch fires.
#pragma once

#include "engine/etf/etf_bot_plan.hpp"
#include "engine/order_gateway.hpp"

#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gt::engine::etf {

struct EtfInflight {
    std::vector<storage::OrderRecord> orders;              // reserved orders of the bot
    std::vector<storage::QueuedCompensationOrder> comps;   // queued / processing ETF rows of the bot
    std::map<std::string, Shares> unbooked{};
    [[nodiscard]] Shares reserved(const storage::OrderRecord& order) const;
};
EtfInflight etf_inflight(EngineContext& ctx, const std::string& bot_id);

enum class BasketStatus : std::uint8_t { Waiting, Armed, Submitted, CancelPending, Unknown, Filled, Other };

// A fired basket = a tranche (BUY) or a take-profit tier (SELL); pointers into a BotConfig the caller owns.
struct BasketRef {
    storage::LegType kind{storage::LegType::Tranche};
    std::int64_t index{0};
    storage::TrancheState* tr{nullptr};
    storage::TakeProfitTierState* tp{nullptr};

    [[nodiscard]] std::vector<storage::EtfBasketLeg>& legs() const { return tr != nullptr ? tr->etf_legs : tp->etf_legs; }
    [[nodiscard]] std::optional<std::string>& basket_id() const { return tr != nullptr ? tr->etf_basket_id : tp->etf_basket_id; }
    [[nodiscard]] std::optional<std::string>& fired_date() const { return tr != nullptr ? tr->etf_fired_date : tp->etf_fired_date; }
    [[nodiscard]] std::optional<Px>& fired_nav() const { return tr != nullptr ? tr->etf_fired_nav : tp->etf_fired_nav; }
    [[nodiscard]] Shares& planned() const { return tr != nullptr ? tr->planned_shares : tp->planned_shares; }
    [[nodiscard]] Shares& filled() const { return tr != nullptr ? tr->filled_shares : tp->filled_shares; }
    [[nodiscard]] std::optional<std::string>& staged_order_id() const { return tr != nullptr ? tr->staged_order_id : tp->staged_order_id; }
    [[nodiscard]] std::optional<std::string>& staged_at() const { return tr != nullptr ? tr->staged_at : tp->staged_at; }
    [[nodiscard]] std::optional<Px>& fill_price() const { return tr != nullptr ? tr->fill_price : tp->fill_price; }
    [[nodiscard]] std::optional<std::string>& filled_at() const { return tr != nullptr ? tr->filled_at : tp->filled_at; }
    [[nodiscard]] bool is_t3() const { return tp != nullptr && tp->tier == 3; }
    [[nodiscard]] bool skipped() const { return tr && tr->status == core::TrancheStatus::Skipped; }
    [[nodiscard]] core::Action action() const { return tr != nullptr ? core::Action::Buy : core::Action::Sell; }
    [[nodiscard]] BasketStatus status() const;
    // Derived from the real orders (not a lifecycle transition): written directly.
    void set_status(BasketStatus s) const;
};

std::vector<BasketRef> baskets(storage::BotConfig& bot);
std::optional<BasketRef> find_basket(storage::BotConfig& bot, std::optional<storage::LegType> kind, std::int64_t index);
Shares etf_missing(const BasketRef& b, const storage::EtfBasketLeg& leg, const EtfInflight& inflight,
                   const std::string& exclude_comp_id = {});
// Sets each fired basket's status from its real orders (mutates `bot`; the caller saves).
void refresh_basket_status(EngineContext& ctx, storage::BotConfig& bot);
void refresh_etf_bot(EngineContext& ctx, const std::string& bot_id);
void unfire_basket(const BasketRef& b);
// Stop automatic refills after a non-transient interruption (resume only when the NAV line is hit again).
void halt_baskets(EngineContext& ctx, const std::string& bot_id, const std::string& reason,
                  std::optional<core::Action> action = std::nullopt);
std::optional<std::string> hold_leg_after_user_cancel(EngineContext& ctx, storage::BotConfig& bot, std::optional<storage::LegType> kind,
                                                      std::int64_t index, const std::string& symbol, const std::string& hold_date);
// An asynchronous rejection only delays that constituent; it never pauses the bot (its stops must live on).
void note_leg_failure(EngineContext& ctx, const storage::OrderRecord& order, const std::string& message);
bool permanent_leg_rejection(const storage::OrderRecord& order);
bool halt_rejected_leg(storage::BotConfig& bot, const storage::OrderRecord& order);
bool leg_held(const storage::EtfBasketLeg& l, const market::MarketSessionInfo& session);
Shares free_etf_bot_shares(EngineContext& ctx, const storage::BotConfig& bot, const std::string& symbol,
                           const std::string& exclude_comp_id = {});
void close_etf_comp(EngineContext& ctx, storage::QueuedCompensationOrder& c, core::CompStatus status, const std::string& note);

// One constituent send.  outcome: ok | rejected | unknown | cash | kill | offline | disposition | deferred.
struct LegRow {
    std::string symbol;
    core::Action action{core::Action::Buy};
    Shares quantity;
    Px limit_price;
    std::optional<Px> fill_price;
    Shares sent;
    Shares filled;
    std::string outcome = "ok";
    std::string status = "skipped";  // skipped | submitted | filled | rejected | needs_review | deferred
    std::string message;
    std::optional<BlockCode> block_code;
    std::optional<core::RejectCategory> reject_category;
};
Json leg_row_json(const LegRow& r);

struct LegArgs {
    storage::LegType kind{storage::LegType::Tranche};
    std::int64_t index{0};
    std::string basket_id;
    std::string symbol;
    core::Action action{core::Action::Buy};
    Shares quantity;
    Px ref_price;
    std::string note;
    std::string comp_id;
    std::set<std::string> exclude_comp_ids;
    std::string idempotency_key;
    std::optional<Px> price_bound;  // BUY cap / SELL floor: a gap rests AT it (Wave 2, never cancelled)
};
LegRow execute_etf_bot_leg(EngineContext& ctx, OrderGateway& gw, const storage::BotConfig& bot, const LegArgs& a,
                           std::vector<EngineEvent>& events, std::vector<LegRow>* receipts = nullptr);
std::vector<LegRow> send_etf_basket(EngineContext& ctx, OrderGateway& gw, const storage::BotConfig& bot, storage::LegType kind,
                                    std::int64_t index, const std::string& basket_id, core::Action action,
                                    const std::vector<std::pair<std::string, Shares>>& qtys, const std::map<std::string, Px>& prices,
                                    const std::string& note, const std::string& idempotency_key, std::vector<EngineEvent>& events);
// Writes leg outcomes back, then queues same-day refills for transient failures (etf_bot_queue.hpp).
std::vector<EngineEvent> record_etf_send(EngineContext& ctx, const std::string& bot_id, storage::LegType kind, std::int64_t index,
                                         const std::vector<LegRow>& rows);
EngineEvent etf_basket_event(EngineContext& ctx, const storage::BotConfig& bot, core::Action action, const std::string& reason,
                             const std::vector<LegRow>& rows, const std::string& title, bool emit = true,
                             const std::string& basket_id = {});

}  // namespace gt::engine::etf
