// GridTrader Stage 2 - Pionex-style Classic Spot Grid Bot execution engine & fill settlement.
#include "engine/us_fee_timeline.hpp"
#include "engine/classic_grid_exec.hpp"

#include "engine/bot_legs.hpp"
#include "engine/bot_rules.hpp"
#include "engine/calculator.hpp"
#include "engine/cash_gate.hpp"
#include "engine/classic_grid.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/disposition.hpp"
#include "engine/manual_orders.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/reservations.hpp"
#include "engine/tentative_price.hpp"
#include "market/tick_size.hpp"

#include <algorithm>
#include <map>
#include <set>

namespace gt::engine {
namespace {

constexpr std::size_t kActiveWindowPerSide = 3;
constexpr std::int64_t kInitialBuyLegIndex = -1;
constexpr std::int64_t kTpExitLegIndex = -2;
constexpr std::int64_t kSlExitLegIndex = -3;

void append(std::vector<EngineEvent>& to, const std::vector<EngineEvent>& from) {
    to.insert(to.end(), from.begin(), from.end());
}

void set_bot_status(storage::BotConfig& bot, core::BotStatus to) {
    if (core::can_transition(bot.status, to)) bot.status = to;
}

bool same_order_ref(const std::optional<std::string>& ref, const storage::OrderRecord& o) {
    if (!ref || ref->empty()) return false;
    return *ref == o.id || (!o.broker_order_id.empty() && *ref == o.broker_order_id);
}

bool is_exit_order(const storage::OrderRecord& o) noexcept {
    return o.leg_type == storage::LegType::ManualBot &&
           (o.leg_index == kTpExitLegIndex || o.leg_index == kSlExitLegIndex);
}

// CR-P2-03: Fail-Closed on corrupt reserved order rows so active-window & exit checks never act on partial state.
std::optional<std::vector<storage::OrderRecord>> open_bot_orders_safe(EngineContext& ctx, const std::string& bot_id,
                                                                      bool include_unbooked = false) {
    auto safe = ctx.db().list_reserved_orders_safe(include_unbooked);
    if (!safe.corrupt.empty()) return std::nullopt;
    std::vector<storage::OrderRecord> out;
    for (auto& o : safe.valid) {
        if (o.bot_id.value_or("") == bot_id) out.push_back(std::move(o));
    }
    return out;
}

Px recompute_classic_avg_cost(const storage::BotConfig& bot, const std::map<std::int64_t, Money>& lv_basis) {
    if (!bot.total_shares.is_positive()) return Px{};
    if (!bot.classic_grid) return per_share_2dp(bot.total_cost_basis, bot.total_shares.count());
    Money weighted;
    Shares held;
    for (std::size_t i = 0; i < bot.classic_grid->levels.size(); ++i) {
        const auto& lv = bot.classic_grid->levels[i];
        if (!lv.holding_shares.is_positive()) continue;
        const auto it = lv_basis.find(static_cast<std::int64_t>(i));
        const Money b = (it != lv_basis.end() && it->second.is_positive()) ? it->second : notional_2dp(lv.entry_price, lv.holding_shares);
        if (!b.is_positive()) continue;
        weighted = r2(weighted + b);
        held = held + lv.holding_shares;
    }
    return per_share_2dp(held.is_positive() ? weighted : bot.total_cost_basis,
                         (held.is_positive() ? held : bot.total_shares).count());
}

// CR-P1-01: Persistent TP/SL exit state machine. Never pauses until total_shares == 0 and all orders are terminal,
// so live async cancel confirmation and TW T+0 next-day unlock always finish liquidating safely.
std::vector<EngineEvent> step_tp_or_sl_exit(EngineContext& ctx, OrderGateway& gw, storage::BotConfig& bot,
                                            Px eval_px, bool tw) {
    std::vector<EngineEvent> events;
    auto open_opt = open_bot_orders_safe(ctx, bot.id, false);
    if (!open_opt) return events;
    const bool is_tp = bot.classic_grid->exit_reason == "classic_grid_tp";
    const bool is_manual = bot.classic_grid->exit_reason == "classic_grid_manual_exit";
    const std::string tag = is_manual ? "普通網格手動全部清倉" : (is_tp ? "觸發普通網格自動止盈" : "觸發普通網格自動止損");

    bool cancelled_any = false;
    for (const auto& o : *open_opt) {
        if (is_exit_order(o)) continue;
        if (o.status == core::OrderStatus::Submitted || o.status == core::OrderStatus::PartiallyFilled) {
            append(events, request_cancel_order(ctx, o.id, tag + "：撤銷網格掛單").events);
            cancelled_any = true;
        }
    }
    if (cancelled_any) open_opt = open_bot_orders_safe(ctx, bot.id, false);
    if (!open_opt || any_unclear(*open_opt)) return events;

    bool has_non_exit_open = false;
    bool has_exit_open = false;
    bool any_exit_stale = false;
    std::vector<std::string> open_exit_ids;
    const std::int64_t now_ms = ctx.now_ms();
    std::int64_t chase_cd_ms = kExitRepriceCooldownMs;
    if (tw) {
        if (const auto disp = disposition_info(ctx, bot.symbol); disp && disp->match_interval_min > 0) {
            chase_cd_ms = std::max(chase_cd_ms, disp->match_interval_min * 60'000);
        }
    }
    const bool allow_chase = !(tw && ctx.session().is_closing_auction);
    for (const auto& o : *open_opt) {
        if (is_exit_order(o)) {
            has_exit_open = true;
            if (o.status == core::OrderStatus::Submitted || o.status == core::OrderStatus::PartiallyFilled) {
                open_exit_ids.push_back(o.id);
                // P1-03 + REG-P2-01: chase stale protective exit LMT if market dropped below limit for >= cooldown_ms;
                // cancel all open exit sibling legs (e.g. TW board-lot + odd-lot) together before re-placing!
                if (allow_chase && o.order_type == storage::OrderKind::Lmt && o.limit_price.is_positive() &&
                    eval_px < o.limit_price) {
                    const auto created_ms = core::parse_iso8601_utc_ms(o.created_at, core::NaiveTz::Utc);
                    if (created_ms && (now_ms - *created_ms) >= chase_cd_ms) any_exit_stale = true;
                }
            }
        } else {
            has_non_exit_open = true;
        }
    }
    if (has_non_exit_open) return events;
    if (has_exit_open) {
        if (!any_exit_stale) return events;
        for (const auto& oid : open_exit_ids) {
            append(events, request_cancel_order(ctx, oid, tag + "：市價跌破出場限價逾冷卻時間，自動撤單追價").events);
        }
        open_opt = open_bot_orders_safe(ctx, bot.id, false);
        if (!open_opt || any_unclear(*open_opt) || !open_opt->empty()) return events;
    }

    auto fresh = ctx.db().get_bot(bot.id);
    if (!fresh || !fresh->classic_grid) return events;
    if (!fresh->total_shares.is_positive()) {
        // R31-S1-NEW-P1-01: keep exit_active until unbooked terminal buy fills also settle and sell!
        if (auto all_open = open_bot_orders_safe(ctx, bot.id, true); !all_open || !all_open->empty()) return events;
        fresh->classic_grid->exit_active = false;
        fresh->is_paused = true;
        set_bot_status(*fresh, core::BotStatus::Paused);
        fresh->pause_reason = fresh->classic_grid->exit_reason.empty() ? "classic_grid_sl" : fresh->classic_grid->exit_reason;
        ctx.db().save_bot(*fresh, ctx.now_iso());
        ctx.touch();
        return events;
    }

    const Shares sellable = free_bot_sell_shares(ctx, *fresh);
    if (!sellable.is_positive()) return events;  // e.g. TW T+0 locked until tomorrow 09:00; stay exit_active!
    if (tw) {
        const auto resv = ensure_disposition_sell_reserve(ctx, fresh->symbol, sellable);
        if (!resv.ok) return events;
    }
    const Ratio slip = core::max_of(fresh->slippage_limit_pct, kExitSlipPct);
    const Px limit = round_market_price(ctx, scale_pct(eval_px, slip, false), fresh->symbol,
                                        core::Round::Floor, true, core::Action::Sell);
    // P1-03: use plan_legs(..., adjust_odd_lot=true) so TW intraday odd-lot exit legs respect the odd-lot bid book!
    for (const auto& leg : plan_legs(ctx, core::Action::Sell, sellable, fresh->symbol, limit, eval_px, true)) {
        if (!leg.quantity.is_positive()) continue;
        SubmitIntent in;
        in.origin = OrderOrigin::BotTier;  // CR-P1-08: automated exit, never ManualBot
        in.lock_leg = false;
        in.draft.bot_id = fresh->id;
        in.draft.bot_name = fresh->name;
        in.draft.leg_type = storage::LegType::ManualBot;
        in.draft.leg_index = is_tp ? kTpExitLegIndex : kSlExitLegIndex;
        in.draft.cycle_count = fresh->cycle_count;
        in.draft.symbol = fresh->symbol;
        in.draft.action = core::Action::Sell;
        in.draft.quantity = leg.quantity;
        in.draft.order_type = storage::OrderKind::Lmt;
        in.draft.tif = default_tif(ctx);
        in.draft.limit_price = leg.limit_price;
        in.draft.note = tag + "（市價保護限價清倉）";
        const SubmitOutcome out = gw.submit(std::move(in));
        append(events, out.events);
        if (out.kind == SubmitKind::Unknown || out.kind == SubmitKind::Blocked) break;
    }
    auto after = ctx.db().get_bot(bot.id);
    auto after_open = open_bot_orders_safe(ctx, bot.id, true);
    if (after && after->classic_grid && !after->total_shares.is_positive() && after_open && after_open->empty()) {
        after->classic_grid->exit_active = false;
        after->is_paused = true;
        set_bot_status(*after, core::BotStatus::Paused);
        after->pause_reason = after->classic_grid->exit_reason.empty() ? "classic_grid_sl" : after->classic_grid->exit_reason;
        ctx.db().save_bot(*after, ctx.now_iso());
        ctx.touch();
    }
    return events;
}

}  // namespace

std::vector<EngineEvent> evaluate_classic_grid_bot(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id,
                                                   bool exit_only) {
    std::vector<EngineEvent> events;
    if (!ctx.recovery_complete()) return events;
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot || bot->strategy_type != storage::StrategyType::ClassicGrid || !bot->classic_grid) return events;
    const storage::AppSettings s = ctx.settings();
    if (ctx.kill().latched() || ctx.kill().is_active(s.kill_switch)) return events;
    bool wait_edit_cancel_tp_sl_only = false;
    if (bot_paused(*bot)) {
        // CR-P1-01 + P2-02: keep TP/SL active during auto_reject_cooldown AND classic_grid_edit_wait_cancel!
        if (bot->pause_reason.value_or("") == "classic_grid_edit_wait_cancel") {
            if (!bot->total_shares.is_positive() && !bot->classic_grid->exit_active) return events;
            wait_edit_cancel_tp_sl_only = true;
            exit_only = true;
        } else if (exit_only || (is_exit_only_cooldown(*bot) && bot->total_shares.is_positive())) {
            exit_only = true;
        } else {
            return events;
        }
    }
    const market::MarketSessionInfo session = ctx.session(&s);
    const bool tw = ctx.market() == core::Market::TW;
    // CR-P1-03: enforce V-P1-07 TW 08:30-09:00 pre-open auction & off-hours gate.
    const bool tw_rth_or_paper_free = session.is_rth || (ctx.profile().paper && !s.enforce_rth_in_paper);
    if (tw && !tw_rth_or_paper_free) return events;
    if (tw && corp_action_unverified_today(ctx, bot->symbol)) return events;
    if (ctx.must_queue_for_rth(session, s)) return events;

    const auto quote = safe_quote(ctx, bot->symbol);
    if (!quote) return events;
    // CR-P1-03 + P1-03 (D12): keep strict_tradable for trailing_up/trigger_price, never mutate exit_only on >60s no-trade!
    const bool strict_tradable = quote_tradable(ctx, *quote, true);
    const bool thin_buy_ok = !tw && session.is_rth && us_thin_rth_tradable(ctx, *quote, session);
    const bool quote_buy_frozen = !strict_tradable;
    if (quote_buy_frozen) {
        const bool can_exit = (bot->total_shares.is_positive() || bot->classic_grid->exit_active) &&
                              quote_exit_tradable(ctx, *quote, session);
        if (!can_exit && !thin_buy_ok) return events;
    }
    const bool us_ok = (exit_only || quote_buy_frozen)
                           ? (us_exit_trigger_ok(ctx, *quote, session) || thin_buy_ok)
                           : us_rth_trigger_ok(ctx, *quote, session);
    if (!tw && !ctx.profile().paper && session.is_rth && !us_ok) return events;
    const Px eval_px = quote->price;
    const bool ca_exit_frozen = tw && is_bot_corp_action_exit_frozen(ctx, *bot);

    auto& cg = *bot->classic_grid;
    // 1. Optional start trigger price check.
    if (cg.trigger_price && !cg.trigger_activated) {
        if (!strict_tradable || exit_only) return events;
        const bool hit = cg.trigger_direction_down ? (eval_px <= *cg.trigger_price) : (eval_px >= *cg.trigger_price);
        if (!hit) return events;
        cg.trigger_activated = true;
        bot = ctx.db().save_bot(*bot, ctx.now_iso());
        ctx.touch();
    }

    // 2. Auto Take-Profit / Auto Stop-Loss (CR-P1-01 persistent exit state machine + CR-P1-05 corp-action exit freeze).
    if (!bot->classic_grid->exit_active && !ca_exit_frozen) {
        const bool hit_tp = bot->classic_grid->take_profit_price && eval_px >= *bot->classic_grid->take_profit_price;
        const bool hit_sl = !hit_tp && bot->classic_grid->stop_loss_price && eval_px <= *bot->classic_grid->stop_loss_price;
        if (hit_tp || hit_sl) {
            bot->classic_grid->exit_active = true;
            bot->classic_grid->exit_reason = hit_tp ? "classic_grid_tp" : "classic_grid_sl";
            bot->buy_paused = true;
            bot = ctx.db().save_bot(*bot, ctx.now_iso());
            notify_local_buy_reservation_released(ctx);
            ctx.touch();
            Json p = Json::object();
            p["bot_id"] = bot->id;
            p["symbol"] = bot->symbol;
            p["price"] = px_json(eval_px);
            p["reason"] = bot->name + (hit_tp ? " 觸發普通網格自動止盈" : " 觸發普通網格自動止損");
            EngineEvent ev = make_event(hit_tp ? "classic_grid_take_profit" : "classic_grid_stop_loss", std::move(p));
            ctx.emit_and_notify(ev);
            events.push_back(std::move(ev));
        }
    }
    if (bot->classic_grid->exit_active) {
        append(events, step_tp_or_sl_exit(ctx, gw, *bot, eval_px, tw));
        return events;
    }
    if (wait_edit_cancel_tp_sl_only) return events;  // P2-02: never re-place old grid buys/sells while waiting to edit!

    // 3-4. Only the trailing-up cancellation pass needs a separate live-order snapshot.
    if (bot->classic_grid->trailing_up_enabled && !bot->total_shares.is_positive() && !exit_only && !bot->buy_paused &&
        strict_tradable && !ca_exit_frozen) {
        const auto live = open_bot_orders_safe(ctx, bot_id);
        if (!live || any_unclear(*live)) return events;
        auto tr = step_classic_grid_trailing_up(ctx, *bot, eval_px, s, *live, tw && session.is_closing_auction);
        append(events, std::move(tr.events));
        if (tr.wait_cancel) return events;
        if (tr.shifted) {
            bot = ctx.db().get_bot(bot_id);
            if (!bot || !bot->classic_grid) return events;
        }
    }

    // 5. Unconditional init_in_flight check (CR-P1-06: must NOT be gated by !initial_buy_done so TW split legs never overlap!).
    auto open_opt = open_bot_orders_safe(ctx, bot_id, true);  // Include unbooked executions in level and budget reservations.
    if (!open_opt || any_unclear(*open_opt)) return events;
    const bool init_in_flight = std::any_of(open_opt->begin(), open_opt->end(), [](const auto& o) {
        return o.action == core::Action::Buy && o.leg_type == storage::LegType::ManualBot && o.leg_index == kInitialBuyLegIndex;
    });
    if (init_in_flight) return events;

    if (bot->classic_grid->initial_buy_enabled && !bot->classic_grid->initial_buy_done && !exit_only && !bot->buy_paused &&
        strict_tradable && !in_buy_backoff(ctx, *bot) && !cash_block_backoff_active(ctx, bot->id, kInitialBuyLegIndex)) {
        std::int64_t upper_slots = 0;
        std::int64_t upper_needed = 0;
        const std::int64_t pg = bot->classic_grid->per_grid_shares.count();
        for (const auto& lv : bot->classic_grid->levels) {
            if (lv.buy_price >= eval_px && lv.sell_price > eval_px && lv.holding_shares.count() < pg) {
                if (on_user_hold(ctx.db().get_kv(classic_level_hold_key(*bot, lv.index)), session) ||
                    std::any_of(open_opt->begin(), open_opt->end(), [&](const auto& o) {
                        return o.action == core::Action::Buy && o.leg_index == lv.index;
                    })) return events;
                ++upper_slots;
                upper_needed += (pg - lv.holding_shares.count());
            }
        }
        const Shares init_qty = Shares::of(upper_needed);
        if (!init_qty.is_positive()) {
            bot->classic_grid->initial_buy_done = true;
            ctx.db().save_bot(*bot, ctx.now_iso());
            ctx.touch();
        } else if (!disposition_blocks_buy(ctx, bot->symbol, init_qty)) {
            const Px lim = round_market_price(ctx, scale_pct(eval_px, bot->slippage_limit_pct, true), bot->symbol,
                                              core::Round::Ceil, true, core::Action::Buy);
            // P2-01: enforce per-bot budget_usd fuse on initial/top-up buy too (defense-in-depth alongside account cash_gate).
            Money init_avail = max_money(r2(bot->budget_usd - bot->total_cost_basis), Money{});
            for (const auto& o : *open_opt) {
                if (o.action == core::Action::Buy) {
                    const Shares r = reserved_quantity(ctx, o);
                    if (r.is_positive()) init_avail = max_money(r2(init_avail - buy_cash_reserve_net(ctx, r, o.limit_price, bot->symbol, {}, s)), Money{});
                }
            }
            for (const auto& leg : plan_legs(ctx, core::Action::Buy, init_qty, bot->symbol, lim, eval_px, true)) {
                if (!leg.quantity.is_positive()) continue;
                const Money leg_need = buy_cash_reserve_net(ctx, leg.quantity, leg.limit_price, bot->symbol, {}, s);
                if (leg_need > init_avail) break;
                SubmitIntent in;
                in.origin = OrderOrigin::BotTranche;  // CR-P1-08: automated buy respects RejectBackoff & cash cache
                in.lock_leg = false;
                in.draft.bot_id = bot->id;
                in.draft.bot_name = bot->name;
                in.draft.leg_type = storage::LegType::ManualBot;
                in.draft.leg_index = kInitialBuyLegIndex;
                in.draft.cycle_count = bot->cycle_count;
                in.draft.symbol = bot->symbol;
                in.draft.action = core::Action::Buy;
                in.draft.quantity = leg.quantity;
                in.draft.order_type = storage::OrderKind::Lmt;
                in.draft.tif = default_tif(ctx);
                in.draft.limit_price = leg.limit_price;
                in.draft.note = "普通網格開單底倉買進（配置上方 " + std::to_string(upper_slots) + " 格賣單）";
                const SubmitOutcome out = gw.submit(std::move(in));
                append(events, out.events);
                if (out.kind == SubmitKind::Submitted || out.kind == SubmitKind::Filled) init_avail = max_money(r2(init_avail - leg_need), Money{});
                if (out.kind == SubmitKind::Blocked) { note_cash_block_backoff(ctx, bot->id, kInitialBuyLegIndex); return events; }
                if (out.kind == SubmitKind::Unknown) return events;
            }
            bot = ctx.db().get_bot(bot_id);
            if (!bot || !bot->classic_grid) return events;
            open_opt = open_bot_orders_safe(ctx, bot->id, true);
            if (!open_opt || any_unclear(*open_opt)) return events;
            const bool still_init = std::any_of(open_opt->begin(), open_opt->end(), [](const auto& o) {
                return o.action == core::Action::Buy && o.leg_type == storage::LegType::ManualBot && o.leg_index == kInitialBuyLegIndex;
            });
            if (still_init) return events;
        }
    }

    // 6. Active-window resting BUY & SELL limits (P1-1: never cancel touched/ITM orders; include gap-through held sells).
    std::set<std::int64_t> desired_buy_idx, desired_sell_idx;
    std::vector<std::int64_t> buy_cands, sell_cands;
    for (const auto& lv : bot->classic_grid->levels) {
        if (on_user_hold(ctx.db().get_kv(classic_level_hold_key(*bot, lv.index)), session)) continue;
        if (!lv.holding_shares.is_positive() && lv.buy_price < eval_px) buy_cands.push_back(lv.index);
        else if (lv.holding_shares.is_positive()) sell_cands.push_back(lv.index);
    }
    std::sort(buy_cands.begin(), buy_cands.end(), std::greater<std::int64_t>());
    std::sort(sell_cands.begin(), sell_cands.end());
    for (std::size_t k = 0; k < std::min(buy_cands.size(), kActiveWindowPerSide); ++k) desired_buy_idx.insert(buy_cands[k]);
    for (std::size_t k = 0; k < std::min(sell_cands.size(), kActiveWindowPerSide); ++k) desired_sell_idx.insert(sell_cands[k]);

    std::set<std::int64_t> keep_buy(desired_buy_idx), keep_sell(desired_sell_idx);
    for (std::size_t k = kActiveWindowPerSide; k < std::min(buy_cands.size(), kActiveWindowPerSide + 2); ++k) keep_buy.insert(buy_cands[k]);
    for (std::size_t k = kActiveWindowPerSide; k < std::min(sell_cands.size(), kActiveWindowPerSide + 2); ++k) keep_sell.insert(sell_cands[k]);

    bool pruned = false;
    for (const auto& o : *open_opt) {
        if (o.status != core::OrderStatus::Submitted || session.is_closing_auction) continue;
        const bool ok_idx = o.leg_index >= 0 && static_cast<std::size_t>(o.leg_index) < bot->classic_grid->levels.size();
        if (o.action == core::Action::Buy && o.leg_type == storage::LegType::Tranche) {
            const bool touched_buy = ok_idx && !bot->classic_grid->levels[static_cast<std::size_t>(o.leg_index)].holding_shares.is_positive() &&
                                     o.limit_price.is_positive() && o.limit_price >= eval_px;
            if (bot->buy_paused || exit_only || ((!quote_buy_frozen || thin_buy_ok) && !touched_buy && keep_buy.count(o.leg_index) == 0)) {
                append(events, request_cancel_order(ctx, o.id, "普通網格滑動視窗調整，撤銷遠離價位買單").events);
                pruned = true;
            }
        } else if (o.action == core::Action::Sell && o.leg_type == storage::LegType::TpTier) {
            const bool touched_sell = ok_idx && bot->classic_grid->levels[static_cast<std::size_t>(o.leg_index)].holding_shares.is_positive() &&
                                      o.limit_price.is_positive() && o.limit_price <= eval_px;
            if (!touched_sell && keep_sell.count(o.leg_index) == 0) {
                append(events, request_cancel_order(ctx, o.id, "普通網格滑動視窗調整，撤銷遠離價位賣單").events);
                pruned = true;
            }
        }
    }
    // CR-P2-03: re-read bot & open orders after pruning and abort if any cancel became unclear.
    if (pruned) {
        bot = ctx.db().get_bot(bot_id);
        open_opt = open_bot_orders_safe(ctx, bot_id, true);
        if (!bot || !bot->classic_grid || !open_opt || any_unclear(*open_opt)) return events;
    }

    // Track in-flight remaining shares per level across all legs (handles TW whole+odd split legs accurately).
    std::map<std::int64_t, Shares> open_buy_qty, open_sell_qty;
    for (const auto& o : *open_opt) {
        if (o.action == core::Action::Buy && o.leg_type == storage::LegType::Tranche) {
            open_buy_qty[o.leg_index] = open_buy_qty[o.leg_index] + reserved_quantity(ctx, o);
        } else if (o.action == core::Action::Sell && o.leg_type == storage::LegType::TpTier) {
            open_sell_qty[o.leg_index] = open_sell_qty[o.leg_index] + reserved_quantity(ctx, o);
        }
    }

    // Place missing SELL resting limits first (exits have priority over new buys; CR-P2-03 respects sell backoff).
    if (!in_sell_backoff(ctx, *bot)) {
        Shares remaining_sellable = free_bot_sell_shares(ctx, *bot);
        for (const std::int64_t idx : sell_cands) {
            if (desired_sell_idx.count(idx) == 0 || !remaining_sellable.is_positive()) continue;
            if (idx < 0 || static_cast<std::size_t>(idx) >= bot->classic_grid->levels.size()) continue;
            const auto& lv = bot->classic_grid->levels[static_cast<std::size_t>(idx)];
            const Shares already = open_sell_qty[idx];
            if (already.is_positive()) continue;  // level already has live resting sell leg(s)
            const Shares qty = min_shares(lv.holding_shares, remaining_sellable);
            if (!qty.is_positive()) continue;
            // P1-1: when market gapped/rallied past lv.sell_price, sell at max(lv.sell_price, eval_px*(1-slip)) so TW limit band & bid match cleanly!
            const Px mkt_floor = eval_px > lv.sell_price ? scale_pct(eval_px, bot->slippage_limit_pct, false) : lv.sell_price;
            const Px raw_sell = mkt_floor > lv.sell_price ? mkt_floor : lv.sell_price;
            const Px sell_px = round_market_price(ctx, raw_sell, bot->symbol, core::Round::HalfEven, false, std::nullopt);
            if (tw) {
                const auto [ld, lu] = tw_price_limits(ctx, bot->symbol);
                if ((ld && sell_px < *ld) || (lu && sell_px > *lu)) continue;
                // CR-P1-04: reserve stock before selling disposition stocks on TW.
                if (!ensure_disposition_sell_reserve(ctx, bot->symbol, qty).ok) continue;
            }
            for (const Shares chunk : tw_legs(ctx, qty, true)) {
                if (!chunk.is_positive()) continue;
                SubmitIntent in;
                in.origin = OrderOrigin::BotTier;
                in.lock_leg = false;
                in.draft.bot_id = bot->id;
                in.draft.bot_name = bot->name;
                in.draft.leg_type = storage::LegType::TpTier;
                in.draft.leg_index = idx;
                in.draft.cycle_count = bot->cycle_count;
                in.draft.symbol = bot->symbol;
                in.draft.action = core::Action::Sell;
                in.draft.quantity = chunk;
                in.draft.order_type = storage::OrderKind::Lmt;
                in.draft.tif = default_tif(ctx);
                in.draft.limit_price = sell_px;
                in.draft.note = "普通網格第 #" + std::to_string(idx + 1) + " 格高賣套利（目標 " +
                                std::string(ctx.profile().cur()) + fmt2(sell_px) + "）";
                const SubmitOutcome out = gw.submit(std::move(in));
                append(events, out.events);
                if (out.kind == SubmitKind::Submitted || out.kind == SubmitKind::Filled) {
                    remaining_sellable = max_shares(remaining_sellable - chunk, Shares{});
                    if (out.kind == SubmitKind::Submitted) {
                        if (auto fb = ctx.db().get_bot(bot->id);
                            fb && fb->classic_grid && static_cast<std::size_t>(idx) < fb->classic_grid->levels.size()) {
                            fb->classic_grid->levels[static_cast<std::size_t>(idx)].active_sell_order_id = out.order.id;
                            ctx.db().save_bot(*fb, ctx.now_iso());
                        }
                    }
                } else if (out.kind == SubmitKind::Unknown) { return events; } else if (out.kind == SubmitKind::Blocked) { break; }
            }
        }
    }

    // Place missing BUY resting limits (unless exit_only, buy_paused, backoff, disposition blocked, or budget_usd fuse).
    if (!exit_only && !bot->buy_paused && (strict_tradable || thin_buy_ok) && !in_buy_backoff(ctx, *bot)) {
        // P1-02 defense-in-depth fuse: current bot cost basis + bot's open buy reservations + new order <= bot.budget_usd
        Money bot_open_buy_res;
        for (const auto& o : *open_opt) {
            if (o.action == core::Action::Buy) {
                const Shares rem = reserved_quantity(ctx, o);
                if (rem.is_positive()) {
                    bot_open_buy_res = r2(bot_open_buy_res + buy_cash_reserve_net(ctx, rem, o.limit_price, bot->symbol, {}, s));
                }
            }
        }
        for (const std::int64_t idx : buy_cands) {
            if (desired_buy_idx.count(idx) == 0) continue;
            if (idx < 0 || static_cast<std::size_t>(idx) >= bot->classic_grid->levels.size()) continue;
            if (open_buy_qty[idx].is_positive() || cash_block_backoff_active(ctx, bot->id, idx)) continue;
            const auto& lv = bot->classic_grid->levels[static_cast<std::size_t>(idx)];
            const Shares qty = bot->classic_grid->per_grid_shares;
            if (!qty.is_positive() || disposition_blocks_buy(ctx, bot->symbol, qty)) continue;
            const Money leg_res = buy_cash_reserve_net(ctx, qty, lv.buy_price, bot->symbol, {}, s);
            if (r2(bot->total_cost_basis + bot_open_buy_res + leg_res) > bot->budget_usd) continue;
            if (tw) {
                const auto [ld, lu] = tw_price_limits(ctx, bot->symbol);
                if ((ld && lv.buy_price < *ld) || (lu && lv.buy_price > *lu)) continue;
            }
            bool blocked = false;
            for (const Shares chunk : tw_legs(ctx, qty, true)) {
                if (!chunk.is_positive()) continue;
                SubmitIntent in;
                in.origin = OrderOrigin::BotTranche;
                in.lock_leg = false;
                in.draft.bot_id = bot->id;
                in.draft.bot_name = bot->name;
                in.draft.leg_type = storage::LegType::Tranche;
                in.draft.leg_index = idx;
                in.draft.cycle_count = bot->cycle_count;
                in.draft.symbol = bot->symbol;
                in.draft.action = core::Action::Buy;
                in.draft.quantity = chunk;
                in.draft.order_type = storage::OrderKind::Lmt;
                in.draft.tif = default_tif(ctx);
                in.draft.limit_price = lv.buy_price;
                in.draft.note = "普通網格第 #" + std::to_string(idx + 1) + " 格低買掛單（目標 " +
                                std::string(ctx.profile().cur()) + fmt2(lv.buy_price) + "）";
                const SubmitOutcome out = gw.submit(std::move(in));
                append(events, out.events);
                if (out.kind == SubmitKind::Submitted || out.kind == SubmitKind::Filled) {
                    bot_open_buy_res = r2(bot_open_buy_res + buy_cash_reserve_net(ctx, chunk, lv.buy_price, bot->symbol, {}, s));
                    if (out.kind == SubmitKind::Submitted) {
                        if (auto fb = ctx.db().get_bot(bot->id);
                            fb && fb->classic_grid && static_cast<std::size_t>(idx) < fb->classic_grid->levels.size()) {
                            fb->classic_grid->levels[static_cast<std::size_t>(idx)].active_buy_order_id = out.order.id;
                            ctx.db().save_bot(*fb, ctx.now_iso());
                        }
                    }
                } else if (out.kind == SubmitKind::Blocked) { note_cash_block_backoff(ctx, bot->id, idx); blocked = true; break; }
                else if (out.kind == SubmitKind::Unknown) { return events; }
            }
            if (blocked) break;
        }
    }
    return events;
}

FillResult apply_classic_grid_buy_fill(EngineContext& ctx, storage::BotConfig& bot,
                                       std::optional<std::int64_t> level_index, const FillDelta& d,
                                       storage::OrderRecord& order, const storage::AppSettings& s) {
    require_open_transaction(ctx, "apply_classic_grid_buy_fill");
    const Money gross = d.gross ? r2(*d.gross) : notional_2dp(d.price, d.qty);
    Money fee;
    if (d.fee) { fee = r2(*d.fee); }
    else fee = next_fill_fee(ctx, order, d.qty, d.price, gross, s);
    const Money net_outflow = r2(gross + fee);
    const Money prev_cost = held_gross(bot);
    bot.pure_cost = prev_cost + gross;
    const Shares new_shares = bot.total_shares + d.qty;
    bot.total_shares = new_shares;
    bot.total_cost_basis = r2(bot.total_cost_basis + net_outflow);
    bot.avg_cost = per_share_2dp(prev_cost + gross, std::max<std::int64_t>(new_shares.count(), 1));
    bot.fees_paid_usd = r2(bot.fees_paid_usd + fee);
    // H19: align late old-cycle buy order's cycle_count with active cycle owning the shares.
    if (order.cycle_count && *order.cycle_count < bot.cycle_count) {
        order.cycle_count = bot.cycle_count;
        ctx.db().save_order(order);
    }
    reset_bot_rejects(bot);
    set_bot_status(bot, bot.is_paused ? core::BotStatus::Paused : core::BotStatus::Holding);

    if (bot.classic_grid) {
        auto& cg = *bot.classic_grid;
        auto lv_basis = load_cg_lv_basis(ctx, bot.id);
        auto add_to_level = [&](storage::ClassicGridLevel& lv, Shares give, Money give_gross, Money give_fee) {
            const std::int64_t idx = static_cast<std::int64_t>(&lv - cg.levels.data());
            const Money prev_b = lv.holding_shares.is_positive()
                                     ? (lv_basis.count(idx) ? lv_basis[idx] : notional_2dp(lv.entry_price, lv.holding_shares))
                                     : Money{};
            lv.holding_shares = lv.holding_shares + give;
            lv_basis[idx] = r2(prev_b + give_gross);
            lv.entry_price = per_share_2dp(lv_basis[idx], std::max<std::int64_t>(lv.holding_shares.count(), 1));
            lv.entry_fee_usd = r2(lv.entry_fee_usd + give_fee);
        };
        if (order.leg_type == storage::LegType::ManualBot && order.leg_index == kInitialBuyLegIndex) {
            Shares rem = d.qty, assigned_q;
            const std::int64_t total_n = std::max<std::int64_t>(d.qty.count(), 1);
            Money assigned_gross, assigned_fee;
            std::map<std::int64_t, std::int64_t> init_alloc;
            auto pass_desc = [&](auto&& pred) {
                for (auto it = cg.levels.rbegin(); it != cg.levels.rend() && rem.is_positive(); ++it) {
                    if (!pred(*it) || it->holding_shares >= cg.per_grid_shares) continue;
                    const Shares give = min_shares(rem, max_shares(cg.per_grid_shares - it->holding_shares, Shares{}));
                    if (!give.is_positive()) continue;
                    assigned_q = assigned_q + give;
                    // R8-05: cumulative-diff gross & fee slicing guarantees exact 2dp conservation across levels!
                    const Money tg = (give == rem) ? gross : mul_frac_2dp(gross, assigned_q.count(), total_n);
                    const Money tf = (give == rem) ? fee : mul_frac_2dp(fee, assigned_q.count(), total_n);
                    add_to_level(*it, give, r2(tg - assigned_gross), r2(tf - assigned_fee));
                    assigned_gross = tg; assigned_fee = tf;
                    init_alloc[static_cast<std::int64_t>(&(*it) - cg.levels.data())] += give.count();
                    rem = rem - give;
                }
            };
            pass_desc([&](const auto& lv) { return lv.buy_price >= d.price && lv.sell_price > d.price; });
            pass_desc([&](const auto& lv) { return lv.sell_price > d.price; });
            pass_desc([&](const auto&) { return true; });
            if (rem.is_positive() && !cg.levels.empty()) {
                add_to_level(cg.levels.back(), rem, r2(gross - assigned_gross), r2(fee - assigned_fee));
                init_alloc[static_cast<std::int64_t>(cg.levels.size() - 1)] += rem.count();
            }
            if (!init_alloc.empty()) {
                record_cg_init_alloc(ctx, order.id, init_alloc);
                record_cg_init_fill_alloc(ctx, order.id, order.filled_quantity, init_alloc);
            }
            if (d.is_complete) {
                const auto safe = ctx.db().list_reserved_orders_safe(true);
                bool other_init_open = !safe.corrupt.empty();
                for (const auto& o : safe.valid) {
                    if (o.id != order.id && o.bot_id.value_or("") == bot.id && o.action == core::Action::Buy &&
                        o.leg_type == storage::LegType::ManualBot && o.leg_index == kInitialBuyLegIndex) {
                        other_init_open = true; break;
                    }
                }
                if (!other_init_open) cg.initial_buy_done = true;
            }
        } else if (level_index && *level_index >= 0 && static_cast<std::size_t>(*level_index) < cg.levels.size()) {
            auto& lv = cg.levels[static_cast<std::size_t>(*level_index)];
            add_to_level(lv, d.qty, gross, fee);
            if (d.is_complete && same_order_ref(lv.active_buy_order_id, order)) lv.active_buy_order_id.reset();
        } else if (!cg.levels.empty()) {
            auto* best = &cg.levels.front();
            std::int64_t best_dist = std::abs(best->buy_price.raw() - d.price.raw());
            for (auto& lv : cg.levels) {
                const std::int64_t dist = std::abs(lv.buy_price.raw() - d.price.raw());
                if (dist < best_dist) { best_dist = dist; best = &lv; }
            }
            add_to_level(*best, d.qty, gross, fee);
        }
        save_cg_lv_basis(ctx, bot.id, lv_basis);
        bot.avg_cost = recompute_classic_avg_cost(bot, lv_basis);
    }

    storage::AccountPools pools = ctx.pools();
    pools.broker_cash_usd = r2(pools.broker_cash_usd - net_outflow);
    pools = ctx.save_pools(pools);
    bot = ctx.db().save_bot(bot, ctx.now_iso());

    FillResult r;
    r.broker_cash = pools.broker_cash_usd;
    if (pools.broker_cash_usd.is_negative()) {
        r.alerts.push_back(make_event("cash_overdraft_alert", Json{
            {"symbol", order.symbol}, {"order_id", order.id}, {"broker_cash_usd", money_json(pools.broker_cash_usd)},
            {"message", "🚨 普通網格買進成交後本機交割現金為負（" + std::string(ctx.profile().cur()) +
                            fmt2(pools.broker_cash_usd) + "），請立即核對券商交割戶餘額防違約！"}}));
    }
    r.event = make_event(d.is_complete ? "order_filled" : "order_partial_filled", Json{
        {"order", order_json(order)}, {"bot", bot_json(bot)}, {"delta_qty", d.qty.count()}});
    return r;
}

FillResult apply_classic_grid_sell_fill(EngineContext& ctx, storage::BotConfig& bot,
                                        std::optional<std::int64_t> level_index, const FillDelta& d,
                                        storage::OrderRecord& order, const storage::AppSettings& s) {
    require_open_transaction(ctx, "apply_classic_grid_sell_fill");
    const Money gross = d.gross ? r2(*d.gross) : notional_2dp(d.price, d.qty);
    Money fee;
    if (d.fee) { fee = r2(*d.fee); }
    else fee = next_fill_fee(ctx, order, d.qty, d.price, gross, s);
    // CR-P1-07: guard overfill identically to fills_sell.cpp so overfill proceeds never inflate extractable profit.
    const Shares matched = min_shares(d.qty, bot.total_shares);
    const Shares overfill = max_shares(d.qty - matched, Shares{});
    const Money total_net = r2(gross - fee);
    const Money matched_gross = gross - mul_frac_2dp(gross, overfill.count(), d.qty.count());
    const Money matched_fee = fee - mul_frac_2dp(fee, overfill.count(), d.qty.count());
    if (overfill.is_positive()) {
        auto ov = cashflow_row(ctx, bot, "普通網格超額賣出補帳");
        ov.shares_sold = overfill; ov.sell_price = d.price;
        ov.gross_proceeds_usd = gross - matched_gross; ov.fee_usd = fee - matched_fee;
        ov.principal_returned_usd = ov.gross_proceeds_usd - ov.fee_usd;
        ctx.db().save_ledger_entry(ov);
    }
    const Money matched_net = r2(matched_gross - matched_fee);

    Money level_cost_basis, sold_gross;
    Shares covered_by_levels;
    std::string label = "普通網格賣出";
    std::map<std::int64_t, std::int64_t> sell_alloc;
    auto lv_basis = bot.classic_grid ? load_cg_lv_basis(ctx, bot.id) : std::map<std::int64_t, Money>{};
    auto take_from_level = [&](storage::ClassicGridLevel& lv, Shares want) -> Shares {
        const Shares take = min_shares(want, lv.holding_shares);
        if (!take.is_positive()) return Shares{};
        const Shares prev = lv.holding_shares;
        const std::int64_t idx = bot.classic_grid ? static_cast<std::int64_t>(&lv - bot.classic_grid->levels.data()) : -1;
        const Money prev_b = (idx >= 0 && lv_basis.count(idx)) ? lv_basis[idx] : notional_2dp(lv.entry_price, prev);
        const Money gross_part = (take == prev) ? prev_b : mul_frac_2dp(prev_b, take.count(), prev.count());
        const Money fee_part = (take == prev) ? lv.entry_fee_usd : mul_frac_2dp(lv.entry_fee_usd, take.count(), prev.count());
        sold_gross += gross_part;
        level_cost_basis = r2(level_cost_basis + gross_part + fee_part);
        lv.holding_shares = lv.holding_shares - take;
        lv.entry_fee_usd = lv.holding_shares.is_positive() ? r2(max_money(lv.entry_fee_usd - fee_part, Money{})) : Money{};
        if (idx >= 0) lv_basis[idx] = lv.holding_shares.is_positive() ? r2(max_money(prev_b - gross_part, Money{})) : Money{};
        lv.entry_price = lv.holding_shares.is_positive()
                             ? per_share_2dp(idx >= 0 ? lv_basis[idx] : Money{}, lv.holding_shares.count())
                             : Px{};
        covered_by_levels = covered_by_levels + take;
        if (idx >= 0) sell_alloc[idx] += take.count();
        return take;
    };
    if (bot.classic_grid && matched.is_positive()) {
        auto& cg = *bot.classic_grid;
        Shares rem = matched;
        if (level_index && *level_index >= 0 && static_cast<std::size_t>(*level_index) < cg.levels.size()) {
            auto& lv = cg.levels[static_cast<std::size_t>(*level_index)];
            const Shares took = take_from_level(lv, rem);
            rem = rem - took;
            if (!lv.holding_shares.is_positive() && took.is_positive()) {
                ++lv.completed_cycles;
                ++cg.completed_arbitrage_count;
            }
            if (d.is_complete && same_order_ref(lv.active_sell_order_id, order)) lv.active_sell_order_id.reset();
            label = "普通網格套利 #" + std::to_string(*level_index + 1);
        }
        // Deduct any remaining shares preferring levels without active_sell_order_id first (CR-P1-07).
        for (int pass = 0; pass < 2 && rem.is_positive(); ++pass) {
            for (auto& lv : cg.levels) {
                if (!rem.is_positive()) break;
                const bool has_sell = lv.active_sell_order_id.has_value() && !lv.active_sell_order_id->empty();
                if ((pass == 0 && has_sell) || (pass == 1 && !has_sell)) continue;
                rem = rem - take_from_level(lv, rem);
            }
        }
        if (!sell_alloc.empty()) {
            record_cg_sell_alloc(ctx, order.id, sell_alloc);
            record_cg_sell_fill_alloc(ctx, order.id, order.filled_quantity, sell_alloc);
        }
        save_cg_lv_basis(ctx, bot.id, lv_basis);
    }
    Money basis_for_pnl;
    if (matched.is_positive()) {
        const Shares uncovered = max_shares(matched - covered_by_levels, Shares{});
        const Money fallback_uncov = uncovered.is_positive()
                                         ? (bot.total_cost_basis.is_positive() && bot.total_shares.is_positive()
                                                ? mul_frac_2dp(bot.total_cost_basis, uncovered.count(), bot.total_shares.count())
                                                : notional_2dp(bot.avg_cost, uncovered))
                                         : Money{};
        basis_for_pnl = r2(level_cost_basis + fallback_uncov);
        sold_gross += mul_frac_2dp(held_gross(bot), uncovered.count(), bot.total_shares.count());
        bot.pure_cost = matched == bot.total_shares ? Money{} : max_money(held_gross(bot) - sold_gross, Money{});
    }
    const Money realized = matched.is_positive() ? r2(matched_net - basis_for_pnl) : Money{};
    storage::CashflowEntry cf = cashflow_row(ctx, bot, label);
    cf.shares_sold = matched;
    cf.avg_cost = bot.avg_cost;
    cf.sell_price = d.price;
    cf.gross_proceeds_usd = matched_gross;
    cf.fee_usd = matched_fee;
    cf.realized_profit_usd = realized;
    cf.principal_returned_usd = realized.is_positive() ? basis_for_pnl : matched_net;
    cf.profit_compounded_usd = realized.is_positive() ? realized : Money{};
    if (matched.is_positive()) ctx.db().save_ledger_entry(cf);
    // CR-P0-02: persist order.booked_realized_profit_usd so reverse_fill & tentative_price_correction stay exact!
    order.booked_realized_profit_usd = r2(order.booked_realized_profit_usd + realized);
    ctx.db().save_order(order);
    storage::AccountPools pools = ctx.pools();
    pools.broker_cash_usd = r2(pools.broker_cash_usd + total_net);
    pools = ctx.save_pools(pools);
    // CR-P1-07: deduct the EXACT basis_for_pnl used in realized PnL and recompute avg_cost with zero drift!
    bot.total_shares = max_shares(bot.total_shares - matched, Shares{});
    bot.total_cost_basis = bot.total_shares.is_positive() ? r2(max_money(bot.total_cost_basis - basis_for_pnl, Money{})) : Money{};
    bot.avg_cost = recompute_classic_avg_cost(bot, lv_basis);
    bot.realized_profit_usd = r2(bot.realized_profit_usd + realized);
    bot.fees_paid_usd = r2(bot.fees_paid_usd + matched_fee);
    if (bot.classic_grid && level_index && *level_index >= 0 && matched.is_positive()) {
        bot.classic_grid->realized_grid_profit_usd = r2(bot.classic_grid->realized_grid_profit_usd + realized);
    }
    reset_bot_rejects(bot);
    if (!bot.is_paused) set_bot_status(bot, bot.total_shares.is_positive() ? core::BotStatus::Holding : core::BotStatus::Monitoring);
    bot = ctx.db().save_bot(bot, ctx.now_iso());
    FillResult r;
    r.broker_cash = pools.broker_cash_usd;
    if (overfill.is_positive()) {
        r.alerts.push_back(make_event("sell_overfill_alert", Json{
            {"bot_id", bot.id}, {"symbol", bot.symbol}, {"order_id", order.id}, {"overfill_shares", overfill.count()},
            {"message", "🚨 普通網格賣出成交超賣 " + fmt_qty(overfill) + " 股（超出帳本持倉），未計入可提取套利，請立即對帳！"}}));
    }
    r.event = make_event(d.is_complete ? "order_filled" : "order_partial_filled", Json{
        {"order", order_json(order)}, {"bot", bot_json(bot)}, {"delta_qty", d.qty.count()},
        {"realized_profit_usd", money_json(realized)}});
    return r;
}
bool revert_classic_grid_leg_after_cancel(storage::BotConfig& bot, const storage::OrderRecord& order) {
    if (bot.strategy_type != storage::StrategyType::ClassicGrid || !bot.classic_grid) return false;
    bool changed = false;
    for (auto& lv : bot.classic_grid->levels) {
        if (same_order_ref(lv.active_buy_order_id, order)) { lv.active_buy_order_id.reset(); changed = true; }
        if (same_order_ref(lv.active_sell_order_id, order)) { lv.active_sell_order_id.reset(); changed = true; }
    }
    return changed;
}
}  // namespace gt::engine
