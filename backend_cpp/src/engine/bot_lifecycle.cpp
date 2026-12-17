// GridTrader route C - M4-B grid-bot lifecycle (see bot_lifecycle.hpp).
#include "engine/etf/etf_bot_triggers.hpp"
#include "engine/etf/etf_bot_exit.hpp"
#include "engine/etf/etf_bot_plan.hpp"
#include "engine/bot_lifecycle.hpp"

#include "core/text.hpp"
#include "engine/bot_eval_sell.hpp"
#include "engine/bot_legs.hpp"
#include "engine/bot_rules.hpp"
#include "engine/calculator.hpp"
#include "engine/cash_gate.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/order_sync.hpp"
#include "engine/pools.hpp"
#include "engine/previews.hpp"
#include "engine/reservations.hpp"
#include "engine/tentative_price.hpp"
#include "engine/us_proximity.hpp"
#include "market/tick_size.hpp"
#include "storage/idempotency.hpp"

#include <algorithm>

namespace gt::engine {
namespace {

using core::TierStatus;
using core::TrancheStatus;

void append(std::vector<EngineEvent>& to, const std::vector<EngineEvent>& from) { to.insert(to.end(), from.begin(), from.end()); }

bool working(core::OrderStatus s) { return s == core::OrderStatus::Submitted || s == core::OrderStatus::PartiallyFilled; }

std::optional<storage::OrderRecord> find_order(EngineContext& ctx, const std::string& id) {
    auto o = ctx.db().get_order_by_id(id);
    return o ? o : ctx.db().get_order_by_broker_id(id);
}

// _reset_tier3_resting_order_reprice_cap (P3-5): a resumed Tier 3 order may be re-priced again.
void reset_tier3_order_cap(EngineContext& ctx, const storage::BotConfig& bot) {
    for (const auto& t : bot.tp_tiers) {
        if (t.tier != 3 || (t.status != TierStatus::Submitted && t.status != TierStatus::Exiting) || !t.staged_order_id) continue;
        auto o = find_order(ctx, *t.staged_order_id);
        if (o && working(o->status) && o->reprice_attempts >= 3) {
            o->reprice_attempts = 0;
            ctx.db().save_order(*o);
        }
    }
}

void clear_backoffs(storage::BotConfig& b) {
    b.auto_resume_at.reset();
    b.auto_recovery_attempts = 0;
    b.consecutive_rejects = 0;
    b.reject_backoff_until.reset();
    b.sell_consecutive_rejects = 0;
    b.sell_reject_backoff_until.reset();
}

void mark_user_paused(EngineContext& ctx, storage::BotConfig& b, const std::string& reason_code) {
    b.is_paused = true;
    bot_transition(b, core::BotStatus::Paused);
    b.pause_reason = reason_code;
    b.auto_resume_at.reset();
    ctx.runtime().untradable_since_mono.erase(b.id);
}

void resume(EngineContext& ctx, storage::BotConfig& b) {
    const bool was_paused = bot_paused(b);
    if (b.pause_reason.value_or("") == "corporate_action" && b.buy_pause_reason.value_or("") != "corporate_action") b.corporate_action_note.clear();
    b.is_paused = false;
    b.pause_reason.reset();
    clear_backoffs(b);
    if (was_paused) {
        reset_tier3_reprice_state(b, true, false);
        reset_tier3_order_cap(ctx, b);
        clear_user_holds(b);
        // V-P1-2: explicit user manual pause->resume allows retrying previously reject-halted ETF legs
        for (auto& tr : b.tranches) {
            for (auto& l : tr.etf_legs) {
                if (!l.halt_reason.empty() && !etf::is_resumable_halt(l.halt_reason)) {
                    l.halt_reason = etf::kHaltPaused;
                    l.attempts = 0;
                    l.last_error.clear();
                }
            }
        }
        for (auto& tp : b.tp_tiers) {
            for (auto& l : tp.etf_legs) {
                if (!l.halt_reason.empty() && !etf::is_resumable_halt(l.halt_reason)) {
                    l.halt_reason = etf::kHaltPaused;
                    l.attempts = 0;
                    l.last_error.clear();
                }
            }
        }
        ctx.runtime().untradable_since_mono.erase(b.id);
    }
    bot_transition(b, derive_active_bot_status(b));
}

EngineEvent withdrawn(const storage::BotConfig& bot, const char* action, const std::string& leg, Px price, const std::string& reason) {
    Json p = Json::object();
    p["bot_id"] = bot.id;
    p["bot_name"] = bot.name;
    p["symbol"] = bot.symbol;
    p["action"] = action;
    p["leg"] = leg;
    p["price"] = px_json(price);
    p["reason"] = reason;
    return make_event("order_withdrawn", std::move(p));
}

// Cancels a staged leg's order: software stages (STG-) are released at once; a live one needs the broker's confirm.
bool cancel_stage(EngineContext& ctx, const std::optional<std::string>& sid, const std::string& reason, std::vector<EngineEvent>& evs) {
    if (!sid || sid->empty() || sid->rfind("STG-", 0) == 0) return true;
    const auto rec = find_order(ctx, *sid);
    if (!rec) {
        append(evs, sync_broker_orders(ctx));
        return false;
    }
    CancelResult c = request_cancel_order(ctx, rec->id, reason);
    append(evs, c.events);
    return c.confirmed;
}

Px protective_sell_limit(EngineContext& ctx, const storage::BotConfig& bot, Shares qty) {
    const auto q = safe_quote(ctx, bot.symbol);
    if (!q || !q->price.is_positive()) throw EngineError("無法取得 " + bot.symbol + " 有效報價，清倉賣出未送出");
    if (!ctx.profile().tw()) {
        const Ratio slip = core::max_of(bot.slippage_limit_pct, kExitSlipPct);
        return round_market_price(ctx, scale_pct(q->price, slip, false, core::Round::Floor), bot.symbol, core::Round::Floor, true,
                                  core::Action::Sell);
    }
    // p1_intents._tw_protective_limit(SELL): odd-lot best bid or reference - 1 %, floored at limit-down
    Px px = scale_pct(q->price, Ratio::from_units(1), false, core::Round::Ceil);
    if (qty.count() < Shares::kTwLot) {
        std::optional<broker::OddLotQuote> odd;
        try {
            odd = ctx.broker().get_odd_lot_quote(bot.symbol);
        } catch (const std::exception&) {
            odd.reset();
        }
        const bool fresh = odd && odd->book_age_ms && *odd->book_age_ms >= 0 && *odd->book_age_ms <= 180'000;
        if (fresh && odd->bid1 && odd->bid1->is_positive()) px = core::max_of(*odd->bid1, px);
    }
    const auto [ld, lu] = tw_price_limits(ctx, bot.symbol);
    (void)lu;
    if (ld && ld->is_positive()) px = core::max_of(px, *ld);
    return market::round_tw_price(px, bot.symbol, core::Round::Ceil);
}

}  // namespace

Json CloseBotResult::to_json() const {
    Json j = Json::object();
    j["cancelled"] = cancelled;
    j["cancel_pending"] = cancel_pending;
    j["failed"] = failed;
    j["sell"] = sell.to_json();
    if (!etf_basket.is_null()) j["etf_basket"] = etf_basket;
    return j;
}

CreateBotResult create_bot(EngineContext& ctx, OrderGateway& gw, const CreateBotRequest& req) {
    if (req.custom_etf_id && !req.custom_etf_id->empty()) return etf::create_etf_bot(ctx, gw, req);  // M4-C1 basket bot
    CreateBotResult out;
    const std::string key(core::text::py_strip(req.idempotency_key));
    if (!key.empty()) {
        if (auto cached = storage::get_idempotency_result(ctx.db(), key)) {
            if (cached->value("kind", "") == "bot" && cached->contains("bot_id")) {
                if (auto existing = ctx.db().get_bot((*cached)["bot_id"].get<std::string>())) {
                    out.bot = *existing;
                    out.idempotent_replay = true;
                    return out;
                }
            }
        }
    }
    const AccountProfile& prof = ctx.profile();
    const std::string sym = validate_symbol_for_market(ctx.market(), req.symbol);
    if (!req.budget_usd.is_positive()) throw EngineError("總預算必須大於 0");
    if (req.tranche_weights.empty() || req.tranche_weights.size() != req.buy_drops_pct.size()) {
        throw EngineError("分批權重與跌幅設定數量必須一致");
    }
    if (req.strategy_type == storage::StrategyType::WideGrid && req.tp2_pct <= req.tp1_pct) {
        throw EngineError("第 2 階停利 (" + fmt_g(req.tp2_pct) + "%) 必須大於第 1 階停利 (" + fmt_g(req.tp1_pct) + "%)");
    }
    const auto q = safe_quote(ctx, sym);
    if (!q) throw EngineError("無法取得 " + sym + " 報價，禁止建立機器人");
    const storage::AppSettings s = ctx.settings();
    // P2-3: refuse creating a new bot while Kill Switch is engaged (idempotent replays above still succeed).
    if (ctx.kill().latched() || ctx.kill().is_active(s.kill_switch)) {
        throw EngineError("緊急停止（Kill Switch）啟動中，禁止建立新機器人");
    }
    const market::MarketSessionInfo session = ctx.session(&s);
    const bool has_ref = req.reference_high && req.reference_high->is_positive();
    if (!prof.paper && q->is_halted) throw EngineError(sym + " 目前暫停交易，請待恢復交易後再建立機器人");
    feeds::Quote qv = *q;
    if (!prof.paper && !has_ref) {
        const auto preopen_ref = !session.is_rth ? tw_preopen_lmt_reference(ctx, sym, qv, session) : std::nullopt;
        const bool ok = session.is_rth ? (quote_tradable(ctx, qv, false) || us_thin_rth_tradable(ctx, qv, session))
                                       : (quote_usable_for_offhours(ctx, qv) || preopen_ref.has_value());
        if (!ok) throw EngineError("目前尚未取得 " + sym + " 的有效即時行情，暫時無法建立機器人；請待行情更新後重試");
        if (!quote_usable_for_offhours(ctx, qv) && preopen_ref) qv.price = *preopen_ref;
        qv = ensure_live_52w_reference(ctx, sym, std::move(qv));
        if (req.anchor_mode == storage::AnchorMode::SwingHigh && (!qv.high_52w.is_positive() || !qv.high_52w_is_live)) {
            throw EngineError("暫時無法取得 " + sym + " 的即時 52 週高點，因此「52W 高點回檔」模式暫無法建立；"
                              "行情恢復後將自動解除，您也可改用「深跌階梯加碼」模式或手動輸入參考高點");
        }
    }
    if (!qv.price.is_positive()) throw EngineError("無法取得 " + sym + " 有效報價，禁止建立機器人");
    const Px ref_high = has_ref ? *req.reference_high
                                : ((prof.paper || (qv.high_52w_is_live && qv.high_52w.is_positive())) ? qv.high_52w : qv.price);
    const std::size_t existing_count = ctx.db().list_bots_safe().valid.size() + 1;
    const std::string label = req.strategy_type == storage::StrategyType::WideGrid
                                  ? "寬網格"
                                  : (req.strategy_type == storage::StrategyType::ClassicGrid ? "普通網格" : "核心分批");
    std::string name(core::text::py_strip(req.name));
    if (name.empty()) name = sym + " " + label + " #" + std::to_string(existing_count);
    calc::TranchePlanInput plan;
    plan.budget = req.budget_usd;
    plan.tranche_weights = req.tranche_weights;
    plan.buy_drops_pct = req.buy_drops_pct;
    plan.anchor_mode = req.anchor_mode;
    plan.reference_high = ref_high;
    plan.current_price = qv.price;
    plan.fee_rate = calc::effective_buy_fee_rate(ctx.market(), s);
    plan.market = ctx.market();
    plan.symbol = sym;
    auto tranches = calc::compute_tranche_plan(plan);
    const std::string untradable = calc::tranche_plan_untradable_reason(tranches, req.anchor_mode);
    if (!untradable.empty()) throw EngineError(untradable);
    if (req.immediate_first_tranche && !tranches.empty() && tranches.front().planned_shares.is_positive()) {
        auto& t0 = tranches.front();
        t0.immediate_cap_pct = s.max_buy_gap_chase_pct;
        t0.immediate_anchor_price = qv.price;
        std::string d = market::target_trading_date_for_session(session, ctx.market());
        t0.immediate_anchor_date = d.empty() ? session.et_date_str : d;
    }
    storage::BotConfig bot;
    bot.id = new_id("bot-" + core::text::ascii_lower(sym) + "-", 6);
    bot.name = name;
    bot.symbol = sym;
    bot.strategy_type = req.strategy_type;
    bot.anchor_mode = req.anchor_mode;
    bot.broker_mode = ctx.broker().broker_type();
    bot.status = core::BotStatus::Monitoring;
    bot.budget_usd = r2(req.budget_usd);
    bot.tranche_weights = req.tranche_weights;
    bot.buy_drops_pct = req.buy_drops_pct;
    bot.tp1_pct = req.tp1_pct;
    bot.tp2_pct = req.tp2_pct;
    bot.trailing_stop_pct = req.trailing_stop_pct;
    bot.skim_ratio_pct = req.skim_ratio_pct;
    bot.slippage_limit_pct = req.slippage_limit_pct;
    bot.reference_high = r2(core::max_of(ref_high, q->price));
    bot.tranches = std::move(tranches);
    if (req.strategy_type == storage::StrategyType::WideGrid) {
        calc::TpTierInput tin{Shares{}, Px{}, req.tp1_pct, req.tp2_pct, req.trailing_stop_pct, Px{}, false, nullptr, ctx.market(), sym};
        bot.tp_tiers = calc::compute_tp_tiers(tin);
    }
    if (!key.empty()) bot.idempotency_key = key;
    ctx.db().atomic([&] {
        bot = ctx.db().save_bot(bot, ctx.now_iso());
        if (!key.empty()) {
            Json payload = Json::object();
            payload["kind"] = "bot";
            payload["bot_id"] = bot.id;
            storage::save_idempotency_result(ctx.db(), key, payload, ctx.now_iso());
        }
    });
    ctx.touch();
    ctx.emit(make_event("bot_created", bot_json(bot)));
    if (req.immediate_first_tranche && !bot.tranches.empty() && bot.tranches.front().planned_shares.is_positive()) {
        out.first_tranche = handle_buy_trigger(ctx, gw, bot.id, bot.tranches.front().index, *q, "開單立即觸發第 1 批建倉");
        std::vector<EngineEvent> accepted;
        for (const auto& e : out.first_tranche.events) {
            if (e.type == "order_submitted" || e.type == "order_filled") accepted.push_back(e);
        }
        ctx.notify(accepted);
    }
    out.bot = ctx.db().get_bot(bot.id).value_or(bot);
    return out;
}

std::optional<storage::BotConfig> update_bot(EngineContext& ctx, const std::string& bot_id, const UpdateBotRequest& req) {
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) return std::nullopt;
    const storage::AppSettings s = ctx.settings();
    const Ratio eff_tp1 = req.tp1_pct.value_or(bot->tp1_pct);
    const Ratio eff_tp2 = req.tp2_pct.value_or(bot->tp2_pct);
    if (bot->strategy_type == storage::StrategyType::WideGrid && eff_tp2 <= eff_tp1) {
        throw EngineError("第 2 階停利 (" + fmt_g(eff_tp2) + "%) 必須大於第 1 階停利 (" + fmt_g(eff_tp1) + "%)");
    }
    const bool grid_changed =
        (req.anchor_mode && *req.anchor_mode != bot->anchor_mode) ||
        (req.budget_usd && req.budget_usd->is_positive() && r2(*req.budget_usd) != bot->budget_usd) ||
        (req.buy_drops_pct && req.buy_drops_pct->size() == bot->tranche_weights.size() && *req.buy_drops_pct != bot->buy_drops_pct) ||
        (req.reference_high && req.reference_high->is_positive() && r2(*req.reference_high) != bot->reference_high);
    const bool tp_changed = (req.tp1_pct && *req.tp1_pct != bot->tp1_pct) || (req.tp2_pct && *req.tp2_pct != bot->tp2_pct) ||
                            (req.trailing_stop_pct && *req.trailing_stop_pct != bot->trailing_stop_pct);
    std::vector<storage::OrderRecord> reserved;
    const auto res_safe = ctx.db().list_reserved_orders_safe();
    for (auto& o : res_safe.valid) {
        if (o.bot_id.value_or("") == bot->id) reserved.push_back(std::move(o));
    }
    if (grid_changed) {
        const bool inflight = std::any_of(bot->tranches.begin(), bot->tranches.end(), [](const auto& t) {
            return t.status == TrancheStatus::Staged || t.status == TrancheStatus::Submitted || t.status == TrancheStatus::CancelPending ||
                   t.status == TrancheStatus::Unknown;
        });
        if (!reserved.empty() || inflight || !res_safe.corrupt.empty()) {
            throw EngineError("機器人尚有在途或待核對委託，禁止修改總預算／跌幅／基準高點等結構參數，請先撤單後再調整");
        }
    }
    if (tp_changed && bot->strategy_type == storage::StrategyType::WideGrid) {
        bool active = !res_safe.corrupt.empty() || std::any_of(reserved.begin(), reserved.end(), [](const auto& o) {
                          return o.action == core::Action::Sell && o.leg_type == storage::LegType::TpTier;
                      });
        active = active || std::any_of(bot->tp_tiers.begin(), bot->tp_tiers.end(), [](const auto& t) {
                     return t.status == TierStatus::Staged || t.status == TierStatus::Submitted || t.status == TierStatus::CancelPending ||
                            t.status == TierStatus::Unknown ||
                            (t.status != TierStatus::Filled && (t.etf_fired_date.has_value() || t.etf_basket_id.has_value()));
                 });
        for (const char* st : {"queued", "resting_limit", "processing"}) {
            const auto cs = ctx.db().list_compensation_orders_safe(std::string(st));
            if (!cs.corrupt.empty()) active = true;
            for (const auto& c : cs.valid) {
                active = active || (c.bot_id.value_or("") == bot->id && c.action == core::Action::Sell && c.leg_type == storage::LegType::TpTier);
            }
        }
        if (active) throw EngineError("機器人尚有在途停利委託或鎖價補償單，請先取消或結案後再修改 TP1／TP2／移動停利參數");
    }
    const std::optional<feeds::Quote> q = grid_changed ? safe_quote(ctx, bot->symbol) : std::nullopt;
    if (req.buy_paused && *req.buy_paused != bot->buy_paused) {
        if (*req.buy_paused) {
            *bot = halt_bot_buys(ctx, bot_id, "使用者停止加碼（只賣不買），自動撤銷在途買單與買進補償單");
        } else {
            bot->buy_paused = false;
            bot->buy_pause_reason.reset();  // the user confirmed the corporate-action price basis (red-team P1-2)
            if (bot->pause_reason.value_or("") != "corporate_action") bot->corporate_action_note.clear();
            for (auto& tr : bot->tranches) tr.user_hold_date.reset();
            ctx.db().save_bot(*bot, ctx.now_iso());
            clear_bot_corp_action_exit_freeze(ctx, *bot);  // M5-Fix P1-D + V-P1-07: per-bot isolation
        }
    }
    if (req.paused) {
        if (*req.paused) {
            pause_bot_resources(ctx, bot_id, "使用者設定機器人暫停，自動撤銷在途掛單與補償單");
            bot = ctx.db().get_bot(bot_id);
            if (!bot) return std::nullopt;
            mark_user_paused(ctx, *bot, "user");
        } else {
            resume(ctx, *bot);
        }
    }
    if (req.name) {
        const std::string n(core::text::py_strip(*req.name));
        if (!n.empty()) bot->name = n;
    }
    if (req.anchor_mode) bot->anchor_mode = *req.anchor_mode;
    if (bot->strategy_type == storage::StrategyType::ClassicGrid) {
        if (req.anchor_mode || req.budget_usd || req.buy_drops_pct || req.tp1_pct || req.tp2_pct ||
            req.trailing_stop_pct || req.skim_ratio_pct || req.reference_high) {
            throw EngineError("普通網格（Classic Grid）不適用寬網格分批／三階停利參數修改");
        }
    }
    if (req.budget_usd && req.budget_usd->is_positive()) bot->budget_usd = r2(*req.budget_usd);
    if (req.buy_drops_pct && req.buy_drops_pct->size() == bot->tranche_weights.size()) bot->buy_drops_pct = *req.buy_drops_pct;
    if (req.tp1_pct) bot->tp1_pct = *req.tp1_pct;
    if (req.tp2_pct) bot->tp2_pct = *req.tp2_pct;
    if (req.trailing_stop_pct) bot->trailing_stop_pct = *req.trailing_stop_pct;
    if (req.skim_ratio_pct) bot->skim_ratio_pct = *req.skim_ratio_pct;
    if (req.slippage_limit_pct) bot->slippage_limit_pct = *req.slippage_limit_pct;
    if (req.reference_high && req.reference_high->is_positive()) bot->reference_high = r2(*req.reference_high);
    if (grid_changed) {
        // P1-13: custom-ETF bots replan synthetic NAV tranches via etf::replan_unfired, never single-stock calculator!
        if (bot->custom_etf_id) {
            const auto etf = etf::load_bot_etf(ctx, *bot->custom_etf_id);
            const auto mkt = etf::snapshot_market(ctx, etf, &*bot);
            if (!mkt.nav_ok || !mkt.nav.is_positive()) {
                throw EngineError("無法取得自組 ETF " + bot->symbol + " 有效合成淨值，無法重新規劃網格參數");
            }
            etf::replan_unfired(ctx, *bot, mkt.etf, mkt.prices, mkt.nav, &s);
        } else {
            calc::TranchePlanInput plan;
            plan.budget = bot->budget_usd;
            plan.tranche_weights = bot->tranche_weights;
            plan.buy_drops_pct = bot->buy_drops_pct;
            plan.anchor_mode = bot->anchor_mode;
            plan.reference_high = bot->reference_high;
            plan.current_price = (q && q->price.is_positive()) ? q->price
                                                               : (bot->t1_anchor_price.value_or(bot->reference_high.is_positive() ? bot->reference_high
                                                                                                                                    : Px::from_units(100)));
            plan.t1_anchor_price = bot->t1_anchor_price;
            plan.fee_rate = calc::effective_buy_fee_rate(ctx.market(), s);
            plan.market = ctx.market();
            plan.symbol = bot->symbol;
            const auto recalc = calc::compute_tranche_plan(plan);
            for (std::size_t i = 0; i < recalc.size() && i < bot->tranches.size(); ++i) {
                auto& tr = bot->tranches[i];
                if (tr.status != TrancheStatus::Waiting) continue;
                tr.trigger_price = recalc[i].trigger_price;
                tr.allocated_usd = recalc[i].allocated_usd;
                tr.planned_shares = recalc[i].planned_shares;
                tr.drop_pct = recalc[i].drop_pct;
            }
        }
    }
    if (bot->strategy_type == storage::StrategyType::WideGrid) {
        // P1-13: custom-ETF bots MUST use etf::rebuild_etf_tiers so etf_legs/etf_basket_id/etf_fired_* are preserved
        if (bot->custom_etf_id) etf::rebuild_etf_tiers(*bot);
        else refresh_tp_tiers(ctx, *bot);
    }
    *bot = ctx.db().save_bot(*bot, ctx.now_iso());
    if ((req.paused && *req.paused) || (req.buy_paused && *req.buy_paused) || req.budget_usd) {
        notify_local_buy_reservation_released(ctx);
    }
    ctx.touch();
    ctx.emit(make_event("bot_updated", bot_json(*bot)));
    return bot;
}

std::optional<storage::BotConfig> set_bot_paused(EngineContext& ctx, const std::string& bot_id, std::optional<bool> paused) {
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) return std::nullopt;
    const bool currently = bot_paused(*bot);
    const bool target = paused.value_or(!currently);
    if (target == currently) {
        if (target && bot->pause_reason.value_or("") != "user") {
            // R1-P1-1: an explicit pause upgrades a recoverable system cooldown into a permanent user pause
            pause_bot_resources(ctx, bot_id, "使用者將冷卻暫停改為永久暫停，自動撤銷在途掛單與補償單");
            bot = ctx.db().get_bot(bot_id);
            if (!bot) return std::nullopt;
            mark_user_paused(ctx, *bot, "user");
            *bot = ctx.db().save_bot(*bot, ctx.now_iso());
            ctx.touch();
            ctx.emit(make_event("bot_updated", bot_json(*bot)));
        }
        return bot;
    }
    if (!target) {
        resume(ctx, *bot);
    } else {
        pause_bot_resources(ctx, bot_id, "使用者暫停機器人，自動撤銷在途掛單與補償單");
        bot = ctx.db().get_bot(bot_id);
        if (!bot) return std::nullopt;
        mark_user_paused(ctx, *bot, "user");
    }
    *bot = ctx.db().save_bot(*bot, ctx.now_iso());
    if (target) notify_local_buy_reservation_released(ctx);
    ctx.touch();
    ctx.emit(make_event("bot_updated", bot_json(*bot)));
    return bot;
}

std::vector<EngineEvent> withdraw_bot_staged_orders(EngineContext& ctx, const std::string& bot_id, const std::string& reason,
                                                    std::optional<core::Action> side) {
    std::vector<EngineEvent> evs;
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) return evs;
    if (!side || *side == core::Action::Buy) {
        std::vector<std::int64_t> idx;
        for (const auto& tr : bot->tranches) {
            if (tr.status == TrancheStatus::Staged) idx.push_back(tr.index);
            if (tr.status == TrancheStatus::Submitted && !live_stage_orders(ctx, *bot, storage::LegType::Tranche, tr.index).empty()) {
                idx.push_back(tr.index);
            }
        }
        for (const std::int64_t i : idx) {
            bot = ctx.db().get_bot(bot_id);
            if (!bot) return evs;
            auto* tr = find_tranche(*bot, i);
            if (tr == nullptr) continue;
            bool ok = true;
            if (tr->status == TrancheStatus::Staged) {
                ok = cancel_stage(ctx, tr->staged_order_id, reason, evs);
            } else {
                for (const auto& o : live_stage_orders(ctx, *bot, storage::LegType::Tranche, i)) {
                    CancelResult c = request_cancel_order(ctx, o.id, reason);
                    append(evs, c.events);
                    ok = ok && c.confirmed;
                }
            }
            bot = ctx.db().get_bot(bot_id);
            if (!bot) return evs;
            tr = find_tranche(*bot, i);
            if (tr == nullptr || !ok || tr->status == TrancheStatus::Filled) continue;
            if (tr->status == TrancheStatus::Staged) {
                const bool done = tr->planned_shares.is_positive() && tr->filled_shares >= tr->planned_shares;
                set_tranche_status(*tr, done ? TrancheStatus::Filled : TrancheStatus::Waiting);
                tr->staged_order_id.reset();
                tr->staged_at.reset();
                ctx.db().save_bot(*bot, ctx.now_iso());
            }
            evs.push_back(withdrawn(*bot, "BUY", "B" + std::to_string(i), tr->trigger_price, reason));
            ctx.emit(evs.back());
        }
    }
    if (!side || *side == core::Action::Sell) {
        std::vector<std::int64_t> idx;
        for (const auto& t : bot->tp_tiers) {
            if (t.status == TierStatus::Staged) idx.push_back(t.tier);
            if (t.status == TierStatus::Submitted && !live_stage_orders(ctx, *bot, storage::LegType::TpTier, t.tier).empty()) idx.push_back(t.tier);
        }
        for (const std::int64_t i : idx) {
            bot = ctx.db().get_bot(bot_id);
            if (!bot) return evs;
            auto* t = find_tier(*bot, i);
            if (t == nullptr) continue;
            bool ok = true;
            if (t->status == TierStatus::Staged) {
                ok = cancel_stage(ctx, t->staged_order_id, reason, evs);
            } else {
                for (const auto& o : live_stage_orders(ctx, *bot, storage::LegType::TpTier, i)) {
                    CancelResult c = request_cancel_order(ctx, o.id, reason);
                    append(evs, c.events);
                    ok = ok && c.confirmed;
                }
            }
            bot = ctx.db().get_bot(bot_id);
            if (!bot) return evs;
            t = find_tier(*bot, i);
            if (t == nullptr || !ok || t->status == TierStatus::Filled) continue;
            if (t->status == TierStatus::Staged) {
                const bool done = t->planned_shares.is_positive() && t->filled_shares >= t->planned_shares;
                set_tier_status(*t, done ? TierStatus::Filled : TierStatus::Waiting);
                t->staged_order_id.reset();
                t->staged_at.reset();
                if (bot->strategy_type == storage::StrategyType::WideGrid && bot->total_shares.is_positive()) refresh_tp_tiers(ctx, *bot);
                ctx.db().save_bot(*bot, ctx.now_iso());
            }
            evs.push_back(withdrawn(*bot, "SELL", "TP" + std::to_string(i), t->target_price.value_or(Px{}), reason));
            ctx.emit(evs.back());
        }
    }
    ctx.touch();
    return evs;
}

std::vector<EngineEvent> pause_bot_resources(EngineContext& ctx, const std::string& bot_id, const std::string& reason) {
    std::vector<EngineEvent> evs;
    try {  // M5-Fix P2-11: a failing staged-leg withdrawal never stops the live-order cancels below
        evs = withdraw_bot_staged_orders(ctx, bot_id, reason);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "pause_withdraw_staged_failed", {{"bot_id", bot_id}, {"error", std::string(e.what())}});
    }
    for (const auto& o : ctx.db().list_open_orders_safe().valid) {
        if (o.bot_id.value_or("") != bot_id || !working(o.status)) continue;
        if (const auto c = try_cancel_order(ctx, o.id, reason)) append(evs, c->events);  // M5-Fix P2-11: isolated per order
    }
    const std::int64_t cancelled_comps = ctx.db().cancel_compensation_orders_for_bot(bot_id, reason, ctx.now_iso());
    if (cancelled_comps > 0) notify_local_buy_reservation_released(ctx);
    etf::halt_baskets(ctx, bot_id, etf::kHaltPaused);  // audit P1-9: a resume never refills an old partial basket
    if (auto fresh = ctx.db().get_bot(bot_id); fresh && reset_tier3_reprice_state(*fresh, false, false)) ctx.db().save_bot(*fresh, ctx.now_iso());
    ctx.touch();
    return evs;
}

storage::BotConfig halt_bot_buys(EngineContext& ctx, const std::string& bot_id, const std::string& reason) {
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) throw EngineError("找不到機器人");
    bot->buy_paused = true;  // persisted FIRST so nothing re-buys while the cancels are in flight
    ctx.db().save_bot(*bot, ctx.now_iso());
    try {  // M5-Fix P2-11: a failing staged-leg withdrawal never stops the live BUY cancels below
        withdraw_bot_staged_orders(ctx, bot_id, reason, core::Action::Buy);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "halt_withdraw_staged_failed", {{"bot_id", bot_id}, {"error", std::string(e.what())}});
    }
    for (const auto& o : ctx.db().list_open_orders_safe().valid) {  // M5-Fix P2-11: one throwing order never stops the others
        if (o.bot_id.value_or("") == bot_id && o.action == core::Action::Buy && working(o.status)) (void)try_cancel_order(ctx, o.id, reason);
    }
    (void)ctx.db().cancel_compensation_orders_for_bot(bot_id, reason, ctx.now_iso(), core::Action::Buy);
    notify_local_buy_reservation_released(ctx);
    etf::halt_baskets(ctx, bot_id, etf::kHaltBuyPaused, core::Action::Buy);  // audit P1-9
    ctx.touch();
    return ctx.db().get_bot(bot_id).value_or(*bot);
}

CloseBotResult close_bot(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, const CloseBotRequest& req) {
    CloseBotResult r;
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) throw EngineError("找不到機器人");
    if (req.mode == CloseMode::LimitSell && (!req.limit_price || !req.limit_price->is_positive())) {
        throw EngineError("限價清倉必須填入大於 0 的限價");
    }
    if (bot->custom_etf_id) {
        // M4-Fix-2 P1-23: a basket has no single price; refuse an unsendable exit before anything is paused
        if (req.mode == CloseMode::LimitSell) throw EngineError("自組 ETF 機器人為整籃清倉，不支援單一限價，請改用保護限價清倉");
        if (req.mode == CloseMode::ProtectiveSell && bot->total_shares.is_positive()) etf::assert_etf_exit_sendable(ctx, *bot);
    }
    const std::string reason = req.reason.empty() ? "使用者結束機器人：撤銷全部掛單" : req.reason;
    std::vector<std::string> watched;
    for (const auto& o : ctx.db().list_open_orders_safe().valid) {
        if (o.bot_id.value_or("") == bot_id && working(o.status)) watched.push_back(o.id);
    }
    append(r.events, pause_bot_resources(ctx, bot_id, reason));
    for (const auto& id : watched) {
        const auto o = ctx.db().get_order_by_id(id);
        if (!o) continue;
        if (o->status == core::OrderStatus::Cancelled || o->status == core::OrderStatus::Expired) {
            ++r.cancelled;
        } else if (o->status == core::OrderStatus::CancelPending) {
            ++r.cancel_pending;
        } else if (o->status != core::OrderStatus::Filled) {
            ++r.failed;
        }
    }
    bot = ctx.db().get_bot(bot_id);
    if (!bot) return r;
    mark_user_paused(ctx, *bot, "user");
    *bot = ctx.db().save_bot(*bot, ctx.now_iso());
    notify_local_buy_reservation_released(ctx);
    ctx.touch();
    if (bot->custom_etf_id && req.mode != CloseMode::CancelOnly && bot->total_shares.is_positive()) {
        if (auto ev = etf::sell_all_etf_bot(ctx, gw, bot_id, "結束機器人清倉賣出", "")) {
            r.etf_basket = ev->payload;
            r.events.push_back(std::move(*ev));
        }
    } else if (req.mode != CloseMode::CancelOnly && bot->total_shares.is_positive()) {
        const Shares free = free_bot_sell_shares(ctx, *bot);
        if (free.is_positive()) {
            const std::string cur(ctx.profile().cur());
            SellExec args;
            args.quantity = free;
            args.limit = req.mode == CloseMode::LimitSell ? *req.limit_price : protective_sell_limit(ctx, *bot, free);
            args.note = "結束機器人清倉賣出（" + std::string(req.mode == CloseMode::LimitSell ? "指定限價 " : "保護限價 ") + cur + fmt2(args.limit) + "）";
            r.sell = execute_sell_all_legs(ctx, gw, bot_id, args);
            append(r.events, r.sell.events);
        }
    }
    Json p = r.to_json();
    p["bot_id"] = bot_id;
    p["reason"] = reason;
    ctx.emit(make_event("bot_closed", std::move(p)));
    return r;
}

bool delete_bot(EngineContext& ctx, const std::string& bot_id, bool transfer_shares_to_manual) {
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) return false;
    sync_broker_orders(ctx);  // settle anything already filled first
    auto check_delete_guards = [&](const storage::BotConfig& b) {
        if (b.total_shares.is_positive() && !transfer_shares_to_manual) {
            throw EngineError(b.custom_etf_id
                                  ? ("自組 ETF 機器人仍持有成分股（" + etf::etf_held_text(b) +
                                     "），禁止直接刪除以免庫存孤兒化；請先全數賣出，或選擇「將持股轉入手動現股」後再刪除。")
                                  : ("機器人仍持有 " + fmt_qty(b.total_shares) + " 股 " + b.symbol + "（均價 " +
                                     std::string(ctx.profile().cur()) + fmt2(b.avg_cost) +
                                     "），禁止直接刪除以免庫存孤兒化；請先全數賣出，或選擇「將持股轉入手動現股」後再刪除。"));
        }
        assert_no_pending_price_finalization(ctx, bot_id, {}, false, "機器人");
        if (!transfer_shares_to_manual || !b.total_shares.is_positive()) return;
        if (b.custom_etf_id) {
            for (const auto& c : b.etf_constituents)
                if (c.shares.is_positive()) assert_no_pending_price_finalization(ctx, std::nullopt, c.symbol, false, "目標手動現股 " + c.symbol + " ");
        } else {
            assert_no_pending_price_finalization(ctx, std::nullopt, b.symbol, false, "目標手動現股 " + b.symbol + " ");
        }
    };
    if (auto cur = ctx.db().get_bot(bot_id)) check_delete_guards(*cur);  // R7-32: fail BEFORE cancelling live orders!
    withdraw_bot_staged_orders(ctx, bot_id, "刪除機器人，自動撤銷預掛單");
    for (const auto& o : ctx.db().list_open_orders_safe().valid)
        if (o.bot_id.value_or("") == bot_id) request_cancel_order(ctx, o.id, "刪除機器人自動撤單");
    std::vector<storage::OrderRecord> remaining_rows;
    for (auto& o : ctx.db().list_open_orders_safe().valid)
        if (o.bot_id.value_or("") == bot_id) remaining_rows.push_back(std::move(o));
    for (auto& o : ctx.db().list_needs_review_orders(bot_id)) remaining_rows.push_back(std::move(o));
    if (!remaining_rows.empty()) {
        std::string ids;
        for (const auto& o : remaining_rows) ids += (ids.empty() ? "" : ", ") + (o.broker_order_id.empty() ? o.id : o.broker_order_id);
        throw EngineError("機器人仍有 " + std::to_string(remaining_rows.size()) + " 筆未確認撤銷／待核對委託（" + ids +
                          "），禁止刪除！請待券商確認撤單或成交後再刪。");
    }
    bot = ctx.db().get_bot(bot_id);
    if (!bot) return false;
    check_delete_guards(*bot);
    bool deleted = false;
    std::int64_t cancelled_comps = 0;
    ctx.db().atomic([&] {
        cancelled_comps = ctx.db().cancel_compensation_orders_for_bot(bot_id, "機器人已刪除，自動取消排隊補償單", ctx.now_iso());
        if (bot->custom_etf_id && transfer_shares_to_manual) etf::transfer_etf_bot_shares_to_manual(ctx, *bot);
        else if (bot->total_shares.is_positive() && transfer_shares_to_manual) transfer_bot_shares_to_manual(ctx, bot_id);
        deleted = ctx.db().delete_bot(bot_id);
        if (deleted) { ctx.db().delete_kv("cg_lv_basis:" + bot_id); ctx.db().delete_kv("cg_edit_ckpt:" + bot_id); }
    });
    if (deleted || cancelled_comps > 0) notify_local_buy_reservation_released(ctx);
    ctx.touch();
    if (deleted) {
        ctx.runtime().untradable_since_mono.erase(bot_id);
        ctx.runtime().untradable_last_alert_mono.erase(bot_id);
        Json p = Json::object();
        p["bot_id"] = bot_id;
        p["transferred_to_manual"] = transfer_shares_to_manual;
        ctx.emit(make_event("bot_deleted", std::move(p)));
    }
    return deleted;
}

Json list_archived_bots(EngineContext& ctx) {
    const auto raw = ctx.db().get_kv("archived_bots");
    if (!raw) return Json::array();
    Json j = Json::parse(*raw, nullptr, false);
    return (j.is_discarded() || !j.is_array()) ? Json::array() : j;
}

Json archive_bot(EngineContext& ctx, const std::string& bot_id, bool transfer_shares_to_manual) {
    const auto bot = ctx.db().get_bot(bot_id);
    if (!bot) throw EngineError("找不到機器人");
    Json rec = Json::object();
    rec["bot_id"] = bot->id;
    rec["name"] = bot->name;
    rec["symbol"] = bot->symbol;
    rec["strategy_type"] = std::string(storage::enum_name(bot->strategy_type));
    rec["cycle_count"] = bot->cycle_count;
    rec["realized_profit_usd"] = money_json(bot->realized_profit_usd);
    rec["skimmed_profit_usd"] = money_json(bot->skimmed_profit_usd);
    rec["fees_paid_usd"] = money_json(bot->fees_paid_usd);
    rec["transferred_shares"] = transfer_shares_to_manual ? bot->total_shares.count() : 0;
    rec["config"] = bot_json(*bot);
    rec["archived_at"] = ctx.now_iso();
    if (!delete_bot(ctx, bot_id, transfer_shares_to_manual)) throw EngineError("機器人封存失敗（刪除未完成）");
    Json all = list_archived_bots(ctx);
    all.push_back(rec);
    ctx.db().set_kv("archived_bots", all.dump(), ctx.now_iso());
    ctx.emit(make_event("bot_archived", rec));
    return rec;
}

std::optional<EngineEvent> attempt_bot_auto_recovery(EngineContext& ctx, const std::string& bot_id) {
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot || !bot_paused(*bot) || bot->pause_reason.value_or("") != "auto_reject_cooldown") return std::nullopt;
    if (!bot->auto_resume_at || !core::parse_iso8601_utc_ms(*bot->auto_resume_at, core::NaiveTz::Utc)) {
        bot->auto_resume_at = core::format_iso_utc(ctx.now_ms() + 15 * core::kMsPerMinute);
        ctx.db().save_bot(*bot, ctx.now_iso());
        return std::nullopt;
    }
    if (iso_in_future(ctx, bot->auto_resume_at)) return std::nullopt;
    const storage::AppSettings s = ctx.settings();
    if (ctx.kill().latched() || ctx.kill().is_active(s.kill_switch)) return std::nullopt;
    if (!ctx.profile().paper && !ctx.broker().is_healthy()) return std::nullopt;
    // P2-12: use _safe order queries so a corrupt order row never throws and freezes cooled-down bots.
    const auto open_s = ctx.db().list_open_orders_safe();
    const auto rev_s = ctx.db().list_needs_review_orders_safe();
    if (!open_s.corrupt.empty() || !rev_s.corrupt.empty()) return std::nullopt;
    for (const auto& o : open_s.valid) {
        if (o.bot_id.value_or("") == bot->id && is_unclear(o.status)) return std::nullopt;
    }
    for (const auto& o : rev_s.valid) {
        if (o.bot_id.value_or("") == bot->id && is_unclear(o.status)) return std::nullopt;
    }
    const auto q = safe_quote(ctx, bot->symbol);
    if (!q || !quote_tradable(ctx, *q, ctx.session(&s).is_rth)) return std::nullopt;
    bot->is_paused = false;
    bot->pause_reason.reset();
    const std::int64_t attempts = bot->auto_recovery_attempts + 1;
    clear_backoffs(*bot);
    bot->auto_recovery_attempts = attempts;
    bot_transition(*bot, derive_active_bot_status(*bot));
    reset_tier3_reprice_state(*bot, true, true);  // R1-P1-3: automated recovery preserves the anti-crash anchor
    reset_tier3_order_cap(ctx, *bot);
    ctx.db().save_bot(*bot, ctx.now_iso());
    ctx.touch();
    Json p = Json::object();
    p["bot_id"] = bot->id;
    p["bot_name"] = bot->name;
    p["symbol"] = bot->symbol;
    p["attempt"] = attempts;
    p["reason"] = std::string("冷卻期結束且") + (ctx.profile().paper ? "" : "券商連線、") + "即時報價（" + std::string(ctx.profile().cur()) +
                  fmt2(q->price) + "）與帳務無異常，已自動安全恢復運作（第 " + std::to_string(attempts) + " 次自癒）";
    EngineEvent ev = make_event("bot_auto_recovered", std::move(p));
    ctx.emit_and_notify(ev);
    return ev;
}

std::vector<EngineEvent> recover_bots_on_startup(EngineContext& ctx) {
    std::vector<EngineEvent> evs;
    std::int64_t expired = 0;
    try {
        expired = ctx.db().expire_legacy_pending_signals(ctx.now_iso());
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "legacy_signal_cleanup_failed", {{"error", std::string(e.what())}});
    }
    if (expired > 0) {
        for (const auto& b : ctx.db().list_bots_safe().valid) ctx.db().save_bot(b, ctx.now_iso());  // persist the healed legs
    }
    Json p = Json::object();
    p["expired_legacy_signals"] = expired;
    p["bots"] = ctx.db().list_bots_safe().valid.size();
    evs.push_back(make_event("bots_recovered", std::move(p)));
    ctx.emit(evs.back());
    return evs;
}

}  // namespace gt::engine
