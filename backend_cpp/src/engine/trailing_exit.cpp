// GridTrader route C - M4-B Tier 3 protective exit (see trailing_exit.hpp).
#include "engine/trailing_exit.hpp"

#include "core/civil_time.hpp"
#include "engine/bot_eval_sell.hpp"
#include "engine/bot_legs.hpp"
#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/close_out.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/disposition.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/reservations.hpp"
#include "market/tick_size.hpp"

#include <algorithm>

namespace gt::engine {
namespace {

using core::TierStatus;

bool cancel_retry_not_due(EngineContext& ctx, const storage::OrderRecord& o) { return cancel_cooldown_active(ctx, o); }

void append(std::vector<EngineEvent>& to, const std::vector<EngineEvent>& from) { to.insert(to.end(), from.begin(), from.end()); }

Json bot_payload(const storage::BotConfig& bot) {
    Json p = Json::object();
    p["bot_id"] = bot.id;
    p["bot_name"] = bot.name;
    p["symbol"] = bot.symbol;
    return p;
}

// Cancels every working exit order (skipping in-flight cancels); true when all of them are confirmed gone.
bool cancel_exit_orders(EngineContext& ctx, const std::vector<storage::OrderRecord>& working, const std::string& reason,
                        std::vector<EngineEvent>& events) {
    bool all_gone = true;
    for (const auto& o : working) {
        if (o.status == core::OrderStatus::CancelPending && cancel_retry_not_due(ctx, o)) {
            all_gone = false;  // red-team P2-5 / P2-7: a cancel is already in flight -> never re-hit the API every tick
            continue;
        }
        CancelResult c = request_cancel_order(ctx, o.id, reason);
        append(events, c.events);
        all_gone = all_gone && c.confirmed;
    }
    return all_gone;
}

// M5-Fix P1-B: Tier 3's reserved SELL rows split into live ones and prior-day vanished rows under review - dead at the
// broker, so never cancelled, never an "unclear" blocker and never counted as shares still working.
struct Tier3Rows {
    std::vector<storage::OrderRecord> live;
    std::vector<storage::OrderRecord> stale;
};

Tier3Rows tier3_rows(EngineContext& ctx, const storage::BotConfig& bot) {
    Tier3Rows r;
    for (auto& o : open_tier_sell_orders(ctx, bot, 3)) {
        if (stale_exit_review_row(ctx, o)) {
            r.stale.push_back(std::move(o));
        } else {
            r.live.push_back(std::move(o));
        }
    }
    return r;
}

// remaining_tier_shares without the stale rows (whose shares free_bot_sell_shares releases only against a verified yd).
Shares tier3_unplaced(EngineContext& ctx, const storage::BotConfig& bot) {
    const auto& t3 = bot.tp_tiers[2];
    Shares open_unfilled;
    for (const auto& o : open_tier_sell_orders(ctx, bot, 3, true)) {
        if (!stale_exit_review_row(ctx, o)) open_unfilled = open_unfilled + reserved_quantity(ctx, o);
    }
    return max_shares(t3.planned_shares - t3.filled_shares - open_unfilled, Shares{});
}

// M5-Fix P1-B: an active exit left `unknown` ONLY by prior-day vanished rows (pre-fix data) resumes `exiting`.
bool heal_stale_unknown(EngineContext& ctx, storage::BotConfig& bot) {
    auto& t3 = bot.tp_tiers[2];
    if (t3.status != TierStatus::Unknown || !t3.exit_active || !bot.total_shares.is_positive()) return false;
    const Tier3Rows rows = tier3_rows(ctx, bot);
    if (rows.stale.empty() || any_unclear(rows.live) || !set_tier_status(t3, TierStatus::Exiting)) return false;
    if (rows.live.empty()) {
        t3.staged_order_id.reset();
        t3.staged_at.reset();
    }
    ctx.db().save_bot(bot, ctx.now_iso());
    ctx.touch();
    return true;
}

// M5-Fix P1-B: may the exit send while prior-day vanished rows await review?  TW: only when the broker's yd verifies
// what is still held (free_bot_sell_shares then sizes by it), else fail closed with one alert a day.  US: no broker
// yd exists, so the exit stays blocked until the operator resolves the row (the vanish alert asked for it).
bool stale_rows_allow_send(EngineContext& ctx, const storage::BotConfig& bot, const Tier3Rows& rows, std::vector<EngineEvent>& events) {
    if (rows.stale.empty()) return true;
    if (ctx.market() != core::Market::TW) return false;
    if (stale_exit_rows(ctx, bot).verified) return true;
    Json p = Json::object();
    p["order"] = order_json(rows.stale.front());
    p["reason"] = bot.symbol + " 第 3 段移動停利出場：前一交易日的出場委託已自券商清單消失（待人工核對），目前無法取得券商昨日庫存（yd）"
                  "核實仍持有的股數，為避免重複賣出可能已成交的股數，暫停送出新的出場單；券商庫存可核實後自動續行，請盡速核對成交明細後人工結案";
    auto ev = emit_throttled(ctx, "m5fix_stale_exit:" + bot.id + ":" + tw_today(ctx), make_event("order_needs_review", std::move(p)),
                             86'400'000);
    if (ev) events.push_back(std::move(*ev));
    return false;
}

}  // namespace

bool track_high_water_mark(storage::BotConfig& bot, Px eval_price) {
    if (!bot.total_shares.is_positive() || eval_price <= bot.trailing_high_price) return false;
    bot.trailing_high_price = r2(eval_price);
    if (bot.strategy_type == storage::StrategyType::WideGrid && bot.tp_tiers.size() >= 3) bot.tp_tiers[2].target_price = stop_line(bot);
    return true;
}

Px exit_common_price(EngineContext& ctx, const std::string& symbol, Px last_price) {
    Px raw = scale_pct(last_price, kExitSlipPct, false, core::Round::Floor);
    if (ctx.market() == core::Market::TW) {
        const auto [ld, lu] = tw_price_limits(ctx, symbol);
        (void)lu;
        if (ld && ld->is_positive()) raw = core::max_of(raw, *ld);
    }
    return round_market_price(ctx, raw, symbol, core::Round::Floor, true, core::Action::Sell);
}

std::vector<EngineEvent> cancel_bot_buys_for_exit(EngineContext& ctx, const storage::BotConfig& bot, const std::string& reason) {
    std::vector<EngineEvent> events;
    // red-team P1-1: staged software buys are released, every working BUY of this bot (resting TW ROD tranches, US
    // staged buys, one-tap manual buys) is cancelled so a late buy fill can never land inside a liquidation
    if (auto fresh = ctx.db().get_bot(bot.id)) {
        bool changed = false;
        for (auto& tr : fresh->tranches) {
            if (tr.status != core::TrancheStatus::Staged) continue;
            const std::string sid = tr.staged_order_id.value_or("");
            if (!sid.empty() && sid.rfind("STG-", 0) != 0) continue;  // a live staged order is cancelled below
            set_tranche_status(tr, core::TrancheStatus::Waiting);
            tr.staged_order_id.reset();
            tr.staged_at.reset();
            changed = true;
        }
        if (changed) ctx.db().save_bot(*fresh, ctx.now_iso());
    }
    for (const auto& o : ctx.db().list_open_orders_safe().valid) {
        if (o.bot_id.value_or("") != bot.id || o.action != core::Action::Buy || o.broker_order_id.empty()) continue;
        if (o.status != core::OrderStatus::Submitted && o.status != core::OrderStatus::PartiallyFilled) continue;
        if (o.cycle_count && *o.cycle_count != bot.cycle_count) continue;
        append(events, request_cancel_order(ctx, o.id, reason).events);
    }
    return events;
}

std::vector<EngineEvent> drive_trailing_exit(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, const feeds::Quote& quote,
                                             const market::MarketSessionInfo& session, Px eval_price, bool rth_ready) {
    std::vector<EngineEvent> events;
    // P1-06: never mutate exit_active or issue cancel/chase broker RPCs while Kill Switch is active.
    if (ctx.kill().latched() || ctx.kill().is_active(ctx.settings().kill_switch)) return events;
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot || bot->strategy_type != storage::StrategyType::WideGrid || bot->tp_tiers.size() < 3 || !bot->total_shares.is_positive() ||
        !bot->trailing_armed) {
        return events;
    }
    const std::string cur(ctx.profile().cur());
    auto* t3 = &bot->tp_tiers[2];
    if ((t3->status == TierStatus::Submitted || t3->status == TierStatus::CancelPending) && !t3->exit_active) {
        // legacy rows of the removed reprice machine: a working exit order IS the exiting state
        if (set_tier_status(*t3, TierStatus::Exiting)) {
            t3->exit_active = true;
            t3->reprice_attempts = std::max<std::int64_t>(t3->reprice_attempts, 1);
            ctx.db().save_bot(*bot, ctx.now_iso());
        }
    }
    if (t3->status == TierStatus::Unknown) heal_stale_unknown(ctx, *bot);  // M5-Fix P1-B
    if (t3->status == TierStatus::Unknown || t3->status == TierStatus::Filled || !t3->planned_shares.is_positive()) return events;
    // M4-Fix-2 P1-13 + CRO-P1-03: live / sim US exit state machine requires a verified same-day RTH broker print
    // (allowing thin-symbol exits when ShioajiUSBroker::quote_liveness() confirms the channel is alive).
    if (!us_exit_trigger_grade(ctx, quote, session)) return events;
    // V-P1-07: never flip Armed -> Exiting or cancel a working 08:30 exit order (rebound revert) before rth_ready
    // (blocks TW 08:30-09:00 pre-open trial quotes, RthOpenBuffer, and off-hours prints).
    if (!rth_ready) return events;
    const Px stop = stop_line(*bot);
    t3->target_price = stop;
    if (!t3->exit_active) {
        if (t3->status != TierStatus::Armed || on_user_hold(t3->user_hold_date, session) || eval_price > stop) return events;
        // M5-Fix P1-D: an unexplained reference gap today (the trailing high is not yet scaled for a possible ex-dividend)
        // froze this edge for the day - read only here, on the edge itself
        if (is_bot_corp_action_exit_frozen(ctx, *bot)) return events;  // M5-Fix P1-D + V-P1-07
        if (!set_tier_status(*t3, TierStatus::Exiting)) return events;
        t3->exit_active = true;
        t3->reprice_anchor_price = stop;
        t3->reprice_attempts = 0;
        t3->reprice_cooldown_until.reset();
        t3->pending_reprice = false;
        ctx.db().save_bot(*bot, ctx.now_iso());
        notify_local_buy_reservation_released(ctx);
        ctx.touch();
        Json p = bot_payload(*bot);
        p["reason"] = "移動停利觸發（波段高點 " + cur + fmt2(bot->trailing_high_price) + " 回跌 -" + fmt_g(bot->trailing_stop_pct) + "% 至 " + cur +
                      fmt2(stop) + "，最新成交 " + cur + fmt2(eval_price) + "），進入「出場中」：每讓 " + fmt_g(kExitSlipPct) +
                      "% 追賣到出清為止，站回停利線自動撤回續抱";
        events.push_back(make_event("trailing_exit_started", std::move(p)));
        ctx.emit_and_notify(events.back());
        append(events, cancel_bot_buys_for_exit(ctx, *bot, "移動停利出場中：撤銷尚未成交的買單（出場期間不加碼）"));
        bot = ctx.db().get_bot(bot_id);
        if (!bot || bot->tp_tiers.size() < 3 || !bot->total_shares.is_positive()) return events;
        t3 = &bot->tp_tiers[2];
        t3->target_price = stop;
    }
    // M5-Fix P1-B: only LIVE exit orders are chased / cancelled; a prior-day vanished row under review is dead at the
    // broker (and, still reserved, keeps the exit mode on a rebound below until the operator resolves it)
    const Tier3Rows rows = tier3_rows(ctx, *bot);
    const std::vector<storage::OrderRecord>& working = rows.live;
    if (eval_price > stop) {
        // rebound above the stop line: pull the exit orders and go back to `armed` (keep holding)
        const bool all_gone = cancel_exit_orders(
            ctx, working, "價格 " + cur + fmt2(eval_price) + " 站回移動停利線 " + cur + fmt2(stop) + "，撤銷出場單回到續抱", events);
        bot = ctx.db().get_bot(bot_id);
        if (!bot || bot->tp_tiers.size() < 3 || !bot->total_shares.is_positive()) return events;
        t3 = &bot->tp_tiers[2];
        if (all_gone && open_tier_sell_orders(ctx, *bot, 3).empty() && t3->status != TierStatus::Filled &&
            set_tier_status(*t3, TierStatus::Armed)) {
            t3->exit_active = false;
            t3->staged_order_id.reset();
            t3->staged_at.reset();
            t3->reprice_anchor_price.reset();
            t3->reprice_cooldown_until.reset();
            ctx.db().save_bot(*bot, ctx.now_iso());
            ctx.touch();
            Json p = bot_payload(*bot);
            p["reason"] = "價格 " + cur + fmt2(eval_price) + " 站回移動停利線 " + cur + fmt2(stop) + " 之上，已撤回出場單並回到「已武裝」續抱追蹤";
            events.push_back(make_event("trailing_exit_reverted", std::move(p)));
            ctx.emit(events.back());
        }
        return events;
    }
    const storage::AppSettings s = ctx.settings();
    if (!rth_ready || ctx.kill().latched() || ctx.kill().is_active(s.kill_switch) || in_sell_backoff(ctx, *bot)) return events;
    if (on_user_hold(t3->user_hold_date, session) || any_unclear(working)) return events;  // incl. an in-flight cancel
    const Px desired = exit_common_price(ctx, bot->symbol, eval_price);
    if (!working.empty()) {
        if (session.is_closing_auction) return events;  // 13:25-13:30: never churn cancel / replace in the closing auction
        Px lowest = working.front().limit_price;
        for (const auto& o : working) lowest = core::min_of(lowest, o.limit_price);
        if (!(eval_price < lowest)) return events;  // no new real trade below our price: nothing to chase
        if (iso_in_future(ctx, t3->reprice_cooldown_until)) return events;
        const bool all_gone = cancel_exit_orders(ctx, working,
                                                 "出場中：最新成交 " + cur + fmt2(eval_price) + " 跌破出場限價 " + cur + fmt2(lowest) + "，撤單追價重掛",
                                                 events);
        bot = ctx.db().get_bot(bot_id);
        if (!all_gone || !bot || bot->tp_tiers.size() < 3 || !bot->total_shares.is_positive()) return events;
        t3 = &bot->tp_tiers[2];
        if (t3->status == TierStatus::Filled) return events;
    }
    if (!stale_rows_allow_send(ctx, *bot, rows, events)) return events;  // M5-Fix P1-B
    const Shares qty = min_shares(tier3_unplaced(ctx, *bot), free_bot_sell_shares(ctx, *bot));
    if (!qty.is_positive()) return events;  // same-day-locked shares wait for the next 08:30
    const std::int64_t attempt = t3->reprice_attempts + 1;
    SellExec args;
    args.tier_index = 3;
    args.quantity = qty;
    args.limit = desired;
    args.note = "移動停利出場中（第 " + std::to_string(attempt) + " 次掛單，最新成交 " + cur + fmt2(eval_price) + "，限價 " + cur + fmt2(desired) +
                "，無次數上限追到出清）";
    args.quote_ref = quote.price;
    LegRun res = execute_sell_all_legs(ctx, gw, bot_id, args);
    append(events, res.events);
    if (res.event == "order_submitted" || res.event == "order_filled" || res.event == "order_partial_filled") {
        bot = ctx.db().get_bot(bot_id);
        if (bot && bot->tp_tiers.size() >= 3) {
            auto& t = bot->tp_tiers[2];
            t.reprice_attempts = attempt;
            t.reprice_et_date = session.et_date_str;
            t.reprice_cooldown_until = core::format_iso_utc(ctx.now_ms() + exit_reprice_cooldown_ms(ctx, bot->symbol));
            ctx.db().save_bot(*bot, ctx.now_iso());
            if (attempt > 1) {
                Json p = Json::object();
                p["bot_id"] = bot->id;
                p["symbol"] = bot->symbol;
                p["new_limit"] = px_json(desired);
                p["attempt"] = attempt;
                p["reason"] = "出場中追價第 " + std::to_string(attempt) + " 次：最新成交 " + cur + fmt2(eval_price) + "，新限價 " + cur + fmt2(desired);
                events.push_back(make_event("trailing_exit_repriced", std::move(p)));
                ctx.emit(events.back());
            }
        }
    }
    return events;
}

std::vector<EngineEvent> tw_preopen_exit_carryover(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id,
                                                   const market::MarketSessionInfo& session) {
    std::vector<EngineEvent> events;
    if (ctx.market() != core::Market::TW) return events;
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot || bot->tp_tiers.size() < 3 || !bot->total_shares.is_positive()) return events;
    if (bot->tp_tiers[2].status == TierStatus::Unknown) heal_stale_unknown(ctx, *bot);  // M5-Fix P1-B
    const auto& t3 = bot->tp_tiers[2];
    if (!(t3.exit_active && t3.status == TierStatus::Exiting)) return events;
    // P1-1: never blindly send 08:30 limit-down carryover while today's ex-div / capital-reduction verification is pending/frozen.
    if (corp_action_unverified_today(ctx, bot->symbol) || is_bot_corp_action_exit_frozen(ctx, *bot)) return events;
    if (in_sell_backoff(ctx, *bot) || on_user_hold(t3.user_hold_date, session)) return events;
    // M5-Fix P1-B: a prior-day vanished exit row under review never blocks the carry-over (it is dead at the broker)
    const Tier3Rows rows = tier3_rows(ctx, *bot);
    if (any_unclear(rows.live)) return events;
    const auto band = query_tw_price_limits(ctx, bot->symbol);
    if (!band.contract_ready) return events;
    const bool no_band = !band.limit_down || !band.limit_down->is_positive();
    if (no_band && band.limit_up && band.limit_up->is_positive()) return events;
    // Red-team P2-12: today's reference already back ABOVE the stop line -> never dump at limit-down blindly; the 09:00
    // real opening print decides between holding (revert) and exiting.
    Px ref_today;
    try {
        ref_today = ctx.broker().get_reference_price(bot->symbol).value_or(Px{});
    } catch (const std::exception&) {
        ref_today = Px{};
    }
    if ((no_band && !ref_today.is_positive()) || ref_today > stop_line(*bot)) return events;
    if (!stale_rows_allow_send(ctx, *bot, rows, events)) return events;  // M5-Fix P1-B
    const Shares qty = min_shares(tier3_unplaced(ctx, *bot), free_bot_sell_shares(ctx, *bot));
    if (!qty.is_positive()) return events;
    const Px px = no_band ? exit_common_price(ctx, bot->symbol, ref_today)
                          : market::round_tw_price(*band.limit_down, bot->symbol, core::Round::Ceil);
    SellExec args;
    args.tier_index = 3;
    args.quantity = qty;
    args.limit = px;
    args.note = std::string("移動停利出場中：前日未出清，08:30 以今日") +
                (no_band ? "無漲跌幅參考保護價" : "跌停價") + " NT$" + fmt2(px) + " 排隊開盤集合競價";
    args.allow_odd = true;  // 2026/12/07 reform: odd lots are accepted from 08:30 too -> whole + odd together
    LegRun res = execute_sell_all_legs(ctx, gw, bot_id, args);
    append(events, res.events);
    return events;
}

}  // namespace gt::engine
