// GridTrader route C - M4-B one grid-bot evaluation pass (see bot_evaluate.hpp).
#include "engine/bot_evaluate.hpp"

#include "engine/bot_eval_sell.hpp"
#include "engine/bot_legs.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/bot_rules.hpp"
#include "engine/calculator.hpp"
#include "engine/classic_grid_exec.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/etf/etf_bot_triggers.hpp"
#include "engine/trailing_exit.hpp"
#include "engine/tw_resting.hpp"
#include "engine/us_proximity.hpp"
#include "engine/watcher_index.hpp"

#include <algorithm>

namespace gt::engine {
namespace {

void append(std::vector<EngineEvent>& to, const std::vector<EngineEvent>& from) { to.insert(to.end(), from.begin(), from.end()); }

// M4 P1-6 strategy_engine.evaluate_all_bots: an isolated evaluate_bot failure alerts from the 2nd consecutive one
// (bot_eval_error, repeated at most every 10 min while it keeps failing); the first clean pass after an alert
// pushes bot_eval_recovered.  Both are Telegram-critical kinds (EngineContext::emit routes them).
std::optional<EngineEvent> note_bot_eval_failure(EngineContext& ctx, const storage::BotConfig& bot, std::string_view what) {
    auto& rt = ctx.runtime();
    const std::int64_t n = ++rt.bot_eval_error_counts[bot.id];
    if (n < 2) return std::nullopt;
    const std::int64_t now = ctx.mono_ms();
    const auto it = rt.bot_eval_alert_mono.find(bot.id);
    if (it != rt.bot_eval_alert_mono.end() && now - it->second < 600'000) return std::nullopt;
    rt.bot_eval_alert_mono[bot.id] = now;
    std::string detail;
    std::size_t cps = 0;
    for (const char c : what) {  // str(exc)[:180] in code points
        if ((static_cast<unsigned char>(c) & 0xC0U) != 0x80U && ++cps > 180) break;
        detail.push_back(c);
    }
    Json p = Json::object();
    p["event"] = "bot_eval_error";
    p["bot_id"] = bot.id;
    p["bot_name"] = bot.name;
    p["symbol"] = bot.symbol;
    p["reason"] = "連續 " + std::to_string(n) + " 次評估異常（將於下輪自動重試，不影響其餘機器人）：" + detail;
    EngineEvent ev = make_event("bot_eval_error", std::move(p));
    ctx.emit(ev);
    return ev;
}

std::optional<EngineEvent> note_bot_eval_success(EngineContext& ctx, const storage::BotConfig& bot) {
    auto& rt = ctx.runtime();
    const auto cnt = rt.bot_eval_error_counts.find(bot.id);
    if (cnt == rt.bot_eval_error_counts.end()) return std::nullopt;
    rt.bot_eval_error_counts.erase(cnt);
    if (rt.bot_eval_alert_mono.erase(bot.id) == 0) return std::nullopt;
    Json p = Json::object();
    p["event"] = "bot_eval_recovered";
    p["bot_id"] = bot.id;
    p["bot_name"] = bot.name;
    p["symbol"] = bot.symbol;
    p["reason"] = "機器人已恢復正常評估與盯盤保護";
    EngineEvent ev = make_event("bot_eval_recovered", std::move(p));
    ctx.emit(ev);
    return ev;
}

// P3-1 / R3 P3-2: a held symbol untradable for >= 5 minutes during RTH -> alert (15 min throttle).
void track_untradable(EngineContext& ctx, const storage::BotConfig& bot, const feeds::Quote& q, const market::MarketSessionInfo& session,
                      std::vector<EngineEvent>& events) {
    auto& rt = ctx.runtime();
    if (!session.is_rth || !bot.total_shares.is_positive()) {
        rt.untradable_since_mono.erase(bot.id);
        return;
    }
    const std::int64_t now_m = ctx.mono_ms();
    const std::int64_t since = rt.untradable_since_mono.emplace(bot.id, now_m).first->second;
    const auto last = rt.untradable_last_alert_mono.find(bot.id);
    if (now_m - since < 300'000 || (last != rt.untradable_last_alert_mono.end() && now_m - last->second < 900'000)) return;
    rt.untradable_last_alert_mono[bot.id] = now_m;
    const std::int64_t mins = std::max<std::int64_t>((now_m - since) / 60'000, 5);
    const bool tw = ctx.profile().tw();
    std::string why;
    if (q.is_halted) {
        why = "標的暫停交易 (halted/suspended)";
    } else if (!q.rth_session_ready) {
        why = std::string("尚未收到今日") + (tw ? "盤中" : "正規盤") + "有效開盤報價 (rth_session_ready=False)";
    } else if (q.is_stale) {
        why = "即時報價逾時過期 (stale)";
    } else {
        why = "報價來源非有效即時盤中報價 (source=" + std::string(feeds::to_string(q.source)) + ")";
    }
    Json p = Json::object();
    p["bot_id"] = bot.id;
    p["bot_name"] = bot.name;
    p["symbol"] = bot.symbol;
    p["held_shares"] = bot.total_shares.count();
    p["untradable_minutes"] = mins;
    p["reason"] = "持股機器人 " + bot.name + "（" + bot.symbol + "，持倉 " + std::to_string(bot.total_shares.count()) + " 股）" +
                  (tw ? "於盤中已連續 " + std::to_string(mins) + " 分鐘無法取得可交易報價（" + why +
                            "），期間移動停利暫停觸發（已掛出的停利 ROD 限價單仍在交易所有效），請留意盤況！"
                      : "於正規盤已連續 " + std::to_string(mins) + " 分鐘無法取得可交易報價（" + why + "），期間移動停利與自動出場暫停觸發，請留意盤況！");
    events.push_back(make_event("quote_untradable_alert", std::move(p)));
    ctx.emit_and_notify(events.back());
}

// swing_high + flat: the reference high follows new highs and all unfilled tranches are re-planned (V-06: incl. TW Submitted).
bool follow_swing_high(EngineContext& ctx, storage::BotConfig& bot, Px eval_price, const storage::AppSettings& s) {
    if (bot.total_shares.is_positive() || bot.anchor_mode != storage::AnchorMode::SwingHigh || eval_price <= bot.reference_high) return false;
    const bool tw = ctx.market() == core::Market::TW;
    for (const auto& tr : bot.tranches) {
        if (tr.status == core::TrancheStatus::CancelPending || tr.status == core::TrancheStatus::Unknown ||
            tr.status == core::TrancheStatus::Staged || (!tw && tr.status == core::TrancheStatus::Submitted)) {
            return false;
        }
    }
    bot.reference_high = r2(eval_price);
    calc::TranchePlanInput plan;
    plan.budget = bot.budget_usd;
    plan.tranche_weights = bot.tranche_weights;
    plan.buy_drops_pct = bot.buy_drops_pct;
    plan.anchor_mode = bot.anchor_mode;
    plan.reference_high = bot.reference_high;
    plan.current_price = eval_price;
    plan.fee_rate = calc::effective_buy_fee_rate(ctx.market(), s);
    plan.market = ctx.market();
    plan.symbol = bot.symbol;
    const auto recalc = calc::compute_tranche_plan(plan);
    for (std::size_t i = 0; i < recalc.size() && i < bot.tranches.size(); ++i) {
        const bool can_replan = bot.tranches[i].status == core::TrancheStatus::Waiting ||
                                (tw && bot.tranches[i].status == core::TrancheStatus::Submitted &&
                                 !bot.tranches[i].filled_shares.is_positive());
        if (!can_replan) continue;
        bot.tranches[i].trigger_price = recalc[i].trigger_price;
        bot.tranches[i].planned_shares = recalc[i].planned_shares;
    }
    return true;
}

}  // namespace

std::vector<EngineEvent> evaluate_bot(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id) {
    std::vector<EngineEvent> events;
    // V-P1-16: defense-in-depth — never evaluate bots or mutate resting orders/tranches before startup recovery finishes.
    if (!ctx.recovery_complete()) return events;
    flush_unsent_rollbacks(ctx);
    // P1-06: unconditionally halt all automated strategy evaluation and broker RPC mutations while Kill Switch is active.
    if (ctx.kill().latched() || ctx.kill().is_active(ctx.settings().kill_switch)) return events;
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) return events;
    bool exit_only = false;
    if (bot_paused(*bot)) {
        // Wave 1 (4) + P1-2: keep protective exits active during auto_reject_cooldown AND classic_grid_edit_wait_cancel!
        const bool cooldown_exit = is_exit_only_cooldown(*bot) && bot->total_shares.is_positive() && !bot->custom_etf_id;
        if (!cooldown_exit && !is_classic_grid_wait_edit_exit_eligible(*bot)) {
            ctx.runtime().untradable_since_mono.erase(bot->id);
            return events;
        }
        exit_only = true;
    }
    if (bot->custom_etf_id) {
        append(events, etf::evaluate_etf_bot(ctx, gw, bot_id));  // M4-C1: NAV triggers of a basket bot
        return events;
    }
    if (bot->strategy_type == storage::StrategyType::ClassicGrid) {
        const storage::AppSettings s = ctx.settings();
        const market::MarketSessionInfo session = ctx.session(&s);
        const bool tw = ctx.market() == core::Market::TW;
        // CR-P1-03: enforce V-P1-07 TW 08:30-09:00 pre-open auction & off-hours gate for ClassicGrid too.
        const bool tw_rth_or_paper_free = session.is_rth || (ctx.profile().paper && !s.enforce_rth_in_paper);
        if (tw && !tw_rth_or_paper_free) return events;
        append(events, evaluate_classic_grid_bot(ctx, gw, bot_id, exit_only));
        return events;
    }
    const storage::AppSettings s = ctx.settings();
    const market::MarketSessionInfo session = ctx.session(&s);
    const bool tw = ctx.market() == core::Market::TW;
    if (tw) {
        // Wave 2 (A5): resting ROD orders need only today's band (no live print): before the quote gate
        append(events, place_tw_resting_orders(ctx, gw, bot_id, session, exit_only));
        bot = ctx.db().get_bot(bot_id);
        if (!bot) return events;
    }
    // V-P1-07: during TW 08:30-09:00 pre-open auction & off-hours, only place_tw_resting_orders may run;
    // never let indicative trial quotes / prior closes mutate HWM or trigger/revert trailing exits before RTH.
    const bool tw_rth_or_paper_free = session.is_rth || (ctx.profile().paper && !s.enforce_rth_in_paper);
    if (tw && !tw_rth_or_paper_free) return events;
    const auto quote = safe_quote(ctx, bot->symbol);
    if (!quote) return events;
    const bool strict_tradable = quote_tradable(ctx, *quote, session.is_rth);
    const bool thin_us_buy = !tw && session.is_rth && us_buy_trigger_ok(ctx, *quote, session);
    bool strict_ok = strict_tradable || thin_us_buy;
    if (!strict_ok && bot->total_shares.is_positive() && quote_exit_tradable(ctx, *quote, session)) {
        strict_ok = true;  // Wave 1 (5): stream alive + today's contract -> exits keep working, new buys stay blocked
        exit_only = true;
    }
    if (!strict_ok) {
        track_untradable(ctx, *bot, *quote, session, events);
        return events;
    }
    // M6 final-audit P1: on live/sim US accounts during RTH, a fresh Yahoo fallback passes quote_tradable()
    // above, yet us_rth_trigger_ok() requires ShioajiUs. Do not erase untradable_since_mono while a held US
    // bot is stuck on non-broker fallback quotes in RTH — alert the operator instead of silently freezing stops.
    if (!tw && !ctx.profile().paper && session.is_rth && bot->total_shares.is_positive() &&
        !us_exit_trigger_ok(ctx, *quote, session)) {
        track_untradable(ctx, *bot, *quote, session, events);
    } else {
        ctx.runtime().untradable_since_mono.erase(bot->id);
    }
    const Px eval_price = quote->price;  // US: the regular-session print only (never extended / overnight)
    // V-P1-07 + V-P1-11: prints allowed to move reference / trailing high require strict_tradable + RTH (never fallback).
    const bool tw_live_ready = tw_rth_or_paper_free && !ctx.must_queue_for_rth(session, s);
    const bool hwm_ok = strict_tradable && (tw ? (tw_live_ready && !corp_action_unverified_today(ctx, bot->symbol))
                                               : us_rth_trigger_ok(ctx, *quote, session));
    const bool block_buy = bot->buy_paused || exit_only || bot_exit_active(*bot);
    if (bot->buy_paused) {
        append(events, withdraw_bot_staged_orders(ctx, bot_id, "已停止加碼（只賣不買），撤銷預掛買單", core::Action::Buy));
        bot = ctx.db().get_bot(bot_id);
        if (!bot) return events;
    }
    bool changed = false;
    if (hwm_ok) {
        changed = follow_swing_high(ctx, *bot, eval_price, s);
        changed = track_high_water_mark(*bot, eval_price) || changed;
    }
    if (changed) {
        ctx.db().save_bot(*bot, ctx.now_iso());
        ctx.touch();
    }
    if (!tw) append(events, evaluate_us_buys(ctx, gw, bot_id, *quote, session, eval_price, block_buy));
    bot = ctx.db().get_bot(bot_id);
    if (!bot || (bot_paused(*bot) && !is_exit_only_cooldown(*bot))) return events;
    if (bot->strategy_type != storage::StrategyType::WideGrid || !bot->total_shares.is_positive() || !bot->avg_cost.is_positive() ||
        bot->tp_tiers.size() < 3) {
        return events;
    }
    if (!tw) {
        const auto tp = evaluate_us_take_profits(ctx, gw, bot_id, *quote, session, eval_price);
        if (!tp.empty()) {
            append(events, tp);
            return events;
        }
        bot = ctx.db().get_bot(bot_id);
        if (!bot) return events;
    }
    if (hwm_ok) arm_trailing_if_ready(ctx, *bot, eval_price);
    const bool rth_ready = tw ? tw_live_ready : us_exit_trigger_ok(ctx, *quote, session);
    append(events, drive_trailing_exit(ctx, gw, bot_id, *quote, session, eval_price, rth_ready));
    return events;
}

namespace {

void evaluate_one(EngineContext& ctx, OrderGateway& gw, const storage::BotConfig& b, std::vector<EngineEvent>& events) {
    // P2-12: isolate auto-recovery exceptions so a recovery error can never skip evaluate_bot() exits!
    try {
        if (auto rec = attempt_bot_auto_recovery(ctx, b.id)) events.push_back(*rec);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "bot_auto_recovery_failed", {{"bot_id", b.id}, {"error", std::string(e.what())}});
    }
    try {
        append(events, evaluate_bot(ctx, gw, b.id));
        if (auto ok = note_bot_eval_success(ctx, b)) events.push_back(*ok);
    } catch (const std::exception& e) {
        ctx.runtime().last_eval_errors.push_back("bot " + b.id + ": " + e.what());
        log_event(core::LogLevel::Error, "bot_evaluation_failed", {{"bot_id", b.id}, {"error", std::string(e.what())}});
        if (auto err = note_bot_eval_failure(ctx, b, e.what())) events.push_back(*err);
    }
}

}  // namespace

std::vector<EngineEvent> evaluate_bots(EngineContext& ctx, OrderGateway& gw, const std::string& symbol) {
    std::vector<EngineEvent> events;
    if (symbol.empty()) {
        for (const auto& b : ctx.db().list_bots_safe().valid) evaluate_one(ctx, gw, b, events);
        return events;
    }
    // M5 per-symbol path (eval_mode = event): the watcher index names the bots of this symbol - single-symbol bots and
    // every custom-ETF bot whose own constituents OR the linked ETF's members contain it - so a tick never decodes the
    // whole bots table.  The index is exact on the strand (rebuilt when the mutation counter moved).
    const auto w = current_watchers(ctx);
    const std::vector<std::string>* ids = w->bots_of(normalize_watch_symbol(ctx.market(), symbol));
    if (ids == nullptr) return events;
    const std::vector<std::string> order = *ids;  // the set may be republished while these bots trade
    for (const auto& id : order) {
        std::optional<storage::BotConfig> b;
        try {
            b = ctx.db().get_bot(id);
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Error, "bot_evaluation_failed", {{"bot_id", id}, {"error", std::string(e.what())}});
            continue;  // a corrupt row (list_bots_safe skips it too)
        }
        if (b) evaluate_one(ctx, gw, *b, events);
    }
    return events;
}

}  // namespace gt::engine
