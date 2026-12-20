// GridTrader route C - M4-A reservation ledger: what cash and which shares are already promised, so bots, manual
// orders, spot orders and queued intents can never double-allocate (strategy_engine.py _get_buy_reservations,
// _get_reserved_bot_sell_shares, _get_free_bot_sell_shares, _get_reserved_manual_sell_shares, p1_intents._t0_locked /
// _t1_cap / _tw_yd_map).
//
// Reservations are DERIVED from durable state, never a second bookkeeping that could drift:
//   cash   reserved BUY orders (pending_submit / submitted / partially_filled / cancel_pending / unknown /
//          needs_review: remaining qty x limit incl. fees), staged / in-flight tranches without a tracked order, and
//          queued / processing BUY intents (minus cash-deferred ones).  `unconfirmed` = pending_submit / unknown /
//          needs_review orders, staged / unknown tranches, every queued intent and post-snapshot BUYs the broker
//          balance has not reflected yet.
//   shares reserved SELL orders + in-flight tiers without a tracked order + queued / processing SELL intents; TW
//          additionally locks today's buys (T+0) and caps by the broker's yd_quantity (T+1, unknown = no cap).
// "Releasing" a reservation = the order reaching a terminal status; "keeping it locked" = Unknown / NeedsReview.
#pragma once

#include "engine/engine_context.hpp"

#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>

namespace gt::engine {

// Live remainder, or only the observed fills awaiting posting on a terminal order.
[[nodiscard]] Shares reserved_quantity(EngineContext& ctx, const storage::OrderRecord& o);

struct ReservationExclusions {
    std::string order_id;                                              // exclude_order_id (id or broker id)
    std::set<std::string> comp_ids;                                    // exclude_comp_id(s)
    std::optional<std::pair<std::string, std::int64_t>> staged_bot_leg;  // (bot id, tranche index)
};

// Filled statutory commission also included in the remaining order reserve.
struct TwFeeOverlap {
    Money all{};
    Money unconfirmed{};
};

struct UsBuyBook;

struct BuyReservations {
    Money all;             // every reserved BUY (net incl. fees)
    Money unconfirmed;     // not yet visible in the broker's buying power
    Money broker_open;     // confirmed BUY orders reflected in broker buying power (excludes local Queued comps and unabsorbed post_snap BUYs)
    Money open_buy_gross;  // running extra monthly volume (US fee tier)
    // M4-Fix-1 P0-1: an open (or Unknown / NeedsReview) limit-less MKT BUY that could not be priced from its persisted
    // reservation price, its pre-write notional nor a live reference.  The cash gate fails CLOSED while it is set.
    std::int64_t unpriced_buys{0};
    TwFeeOverlap tw_overlap{};
};

// M4-Fix-1 P0-1: per-share reservation price of an open BUY order row: its limit; for a limit-less MKT row the
// persisted pre-write notional / quantity (filled: the booked average) and today's reference (TW contract limit-up,
// else the live quote), whichever is HIGHER.  nullopt = cannot be priced (never NT$0).
std::optional<Px> buy_reserve_unit_price(EngineContext& ctx, const storage::OrderRecord& o);

BuyReservations buy_reservations(EngineContext& ctx, const storage::AppSettings& s,
                                 const ReservationExclusions& ex = {}, bool read_only = false, UsBuyBook* us_book = nullptr,
                                 const std::map<std::string, Px>* pre_unit_prices = nullptr);
Money tw_open_buy_filled_fee_overlap(EngineContext& ctx, const storage::AppSettings& s,
                                     const ReservationExclusions& ex = {});
// SinoPac US H-account `buying_power` (`raw_avail`) reserves 0.15% statutory rate on active BUY orders (vs promo
// `fee_rate_pct` in `all_res`) and retains initial limit_price * filled_qty (+0.15%) intraday on today's BUY fills.
// Set `include_fill_limit_spread = false` on sync write paths so broker EOD spread release never mints fake cash.
Money us_prefunded_bp_earmark_headroom(EngineContext& ctx, const storage::AppSettings& s,
                                       const ReservationExclusions& ex = {},
                                       bool include_fill_limit_spread = false,
                                       const std::map<std::string, Px>* pre_unit_prices = nullptr);
// _get_free_broker_cash_usd: max(pools.broker_cash - all reservations, 0), 2 dp.
Money free_local_cash(EngineContext& ctx, const storage::AppSettings& s, const ReservationExclusions& ex = {});
// Untriggered buy reserve of active (non-paused, non-buy_paused, non-exiting) bots (WideGrid / CoreDCA / CustomEtf
// waiting tranches + ClassicGrid unplaced buy levels capped by remaining bot budget). Throws CodecError on corrupt DB rows.
Money active_bots_waiting_reserve(EngineContext& ctx, const storage::AppSettings& s);

struct BotSellReservations {
    Shares total;
    Shares today;   // open orders + untracked in-flight tiers + today/processing comps
    Shares future;  // TW queued comps with target_et_date > today (consume T+0-locked shares first)
};
BotSellReservations reserved_bot_sell_split(EngineContext& ctx, const std::string& bot_id,
                                            const std::string& exclude_order_id = {},
                                            const std::string& exclude_comp_id = {});
Shares reserved_bot_sell_shares(EngineContext& ctx, const std::string& bot_id, const std::string& exclude_order_id = {},
                                const std::string& exclude_comp_id = {});
// TW (t1): the T+0 lock and the broker yd cap apply.  M5-Fix P1-B: a prior-day vanished Tier-3 exit row (needs
// review, close_out.hpp stale_exit_review_row) stops reserving ONLY against a verified broker yd, and the sale is then
// capped by what that yd attributes to this bot (yd - today's sells - the bot's live orders - other holders' shares).
Shares free_bot_sell_shares(EngineContext& ctx, const storage::BotConfig& bot, const std::string& exclude_order_id = {},
                            const std::string& exclude_comp_id = {}, bool t1 = true);
// M5-Fix P1-B: the bot's prior-day vanished Tier-3 exit rows: their unfilled shares and whether the broker's yd can
// verify them (TW only; US / paper / no yd -> not verified: they keep reserving and the exit waits for the review).
struct StaleExitRows {
    Shares stale;
    bool verified{false};
};
StaleExitRows stale_exit_rows(EngineContext& ctx, const storage::BotConfig& bot);
struct ManualSellReservations {
    Shares total;
    Shares today;   // open orders + today/processing comps
    Shares future;  // TW queued comps with target_et_date > today (consume T+0-locked shares first)
};
ManualSellReservations reserved_manual_sell_split(EngineContext& ctx, const std::string& symbol,
                                                  const std::string& exclude_comp_id = {});
Shares reserved_manual_sell_shares(EngineContext& ctx, const std::string& symbol, const std::string& exclude_comp_id = {});
// free spot shares: manual position - today reserved - max(future reserved, T+0 lock) on TW, then the T+1 broker cap.
Shares free_manual_sell_shares(EngineContext& ctx, const std::string& symbol, const std::string& exclude_comp_id = {});

// Owner filter of the T+0 lock (shares bought TODAY in Taipei, sellable from the next trading day).
struct T0Owner {
    std::optional<std::string> bot_id;
    bool manual{false};
    std::optional<std::string> custom_etf_id;
    std::string symbol;  // "" = every symbol
};
Shares t0_locked(EngineContext& ctx, const T0Owner& owner);
// V-P1-01: persist today's TW T+0 lock carried over when bot / custom-ETF shares transfer into manual_positions
// (call inside the same LedgerDb::atomic() transaction as the transfer).
void record_manual_t0_transfer_lock(EngineContext& ctx, const std::string& symbol, Shares qty);
// _t1_cap: min(local_free, yesterday's broker shares - everything sold / working today); unknown yd -> no cap.
Shares t1_cap(EngineContext& ctx, Shares local_free, const std::string& symbol);

// Taipei calendar date "YYYY-MM-DD" of now.
std::string tw_today(EngineContext& ctx);

}  // namespace gt::engine
