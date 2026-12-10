// GridTrader route C - M4-B compensation queue management (see comp_queue.hpp).
#include "engine/comp_queue.hpp"

#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/intents.hpp"
#include "engine/order_gateway.hpp"
#include "engine/order_guards.hpp"
#include "engine/spot_orders.hpp"
#include "storage/codec_comp.hpp"

namespace gt::engine {

storage::QueuedCompensationOrder enqueue_compensation(EngineContext& ctx, const CompRequest& req) {
    if (!req.quantity.is_positive()) throw EngineError("委託股數必須為大於 0 的整數");
    const std::string sym = validate_symbol_for_market(ctx.market(), req.symbol);
    const storage::AppSettings s = ctx.settings();
    const market::MarketSessionInfo sess = ctx.session(&s);
    if (ctx.kill().latched() || ctx.kill().is_active(s.kill_switch)) throw GateBlocked(BlockCode::KillSwitch, "全域急停（Kill Switch）已開啟，禁止排隊委託");
    const bool lmt = req.order_type == storage::OrderKind::Lmt;
    if (lmt && (!req.limit_price || !req.limit_price->is_positive())) throw EngineError("限價單（LMT）必須填入大於 0 的限價，不可留空送出");
    std::optional<storage::BotConfig> bot;
    if (req.source == storage::CompSource::Bot) {
        bot = ctx.db().get_bot(req.bot_id);
        if (!bot) throw EngineError("找不到機器人");
        if (bot->custom_etf_id) throw EngineError("自組 ETF 機器人委託禁止排入單股補償佇列");
        if (bot->symbol != sym) throw EngineError("排隊委託標的與機器人標的不符");
    }
    Px ref;
    if (const auto q = safe_quote(ctx, sym)) ref = q->price;
    const Px unit = lmt ? round_market_price(ctx, *req.limit_price, sym, req.action == core::Action::Buy ? core::Round::Floor : core::Round::Ceil,
                                             false, std::nullopt)
                        : ref;
    if (!unit.is_positive()) throw EngineError("無法取得 " + sym + " 有效參考價，" + std::string(ctx.profile().strict_acct_zh()) + "禁止預約下單");
    const storage::TifType tif = normalize_tif_for_market(ctx.market(), req.tif);
    FeeArgs fa;
    fa.order_type = to_core_order_type(req.order_type, tif);
    fa.tif = to_core_tif(tif);
    Money reserve_net;
    if (req.action == core::Action::Buy) {
        const BuyReservations pre_res = buy_reservations(ctx, s, {}, true);
        fa.extra_monthly_volume = pre_res.open_buy_gross;
        reserve_net = buy_cash_reserve_net(ctx, req.quantity, unit, sym, fa, s);
        CashGateOptions go;
        go.symbol = sym;
        go.notify_on_block = true;
        go.read_only = true;
        go.precomputed_reservations = pre_res;
        const CashGateResult g = evaluate_buy_cash_gate(ctx, reserve_net, go);
        if (!g.allowed) throw GateBlocked(g.block_code.value_or(BlockCode::InsufficientCash), g.reason);
    }
    const bool manual = req.source == storage::CompSource::Spot || req.leg_type == storage::LegType::ManualBot;
    storage::QueuedCompensationOrder c;
    c.id = new_id("comp-", 8);
    c.source = req.source;
    if (bot) {
        c.bot_id = bot->id;
        c.bot_name = bot->name;
        c.cycle_count = bot->cycle_count;
    } else {
        c.bot_name = "手動現股交易";
    }
    c.symbol = sym;
    c.action = req.action;
    c.order_type = req.order_type;
    c.leg_type = req.leg_type;
    c.leg_index = req.leg_index;
    c.quantity = req.quantity;
    c.target_et_date = market::target_trading_date_for_session(sess, ctx.market());
    if (manual) {
        c.intent_id = c.id;
        c.intent_max_days = kManualIntentMaxDays;
        c.intent_origin_date = c.target_et_date;
    }
    c.cap_mode = (req.action == core::Action::Buy && !lmt) ? storage::CapMode::RefPlusPct : storage::CapMode::Fixed;
    c.wait_code = req.wait_code;
    c.is_trailing_stop = req.is_trailing_stop;
    c.budget_cap_usd = req.action == core::Action::Buy ? (req.budget_cap.is_positive() ? req.budget_cap : reserve_net) : Money{};
    c.original_trigger_price = lmt ? unit : r2(ref);
    c.max_chase_pct = s.max_buy_gap_chase_pct;
    c.max_drop_pct = s.max_sell_gap_drop_pct;
    if (lmt && req.action == core::Action::Buy) c.max_buy_limit_price = unit;
    if (lmt && req.action == core::Action::Sell) c.min_sell_floor_price = unit;
    if (bot) c.slippage_limit_pct = bot->slippage_limit_pct;
    c.tif = tif;
    c.reason = req.reason.empty() ? std::string(manual ? "手動" : "機器人") + (req.action == core::Action::Buy ? "買進" : "賣出") +
                                        (ctx.profile().tw() ? "預約委託" : "預約開盤補償") + "（" + sess.next_rth_exec_tw + "）"
                                  : "[" + sess.label_zh + "] " + req.reason;
    c.note = req.note;
    c.queued_session = std::string(core::to_string(sess.session));
    c.scheduled_open_tw = sess.next_rth_exec_tw;
    c.created_at = ctx.now_iso();
    c = ctx.db().save_compensation_order(c, ctx.now_iso());
    ctx.touch();
    Json qp = Json::object();
    qp["compensation"] = storage::codec::encode_comp(c);
    ctx.emit(make_event("compensation_queued", std::move(qp)));
    return c;
}

storage::QueuedCompensationOrder cancel_queued_compensation(EngineContext& ctx, const std::string& comp_id) {
    return cancel_compensation_order(ctx, comp_id);  // M4-A spot_orders: queued / processing / resting -> cancelled_user
}

std::vector<storage::QueuedCompensationOrder> list_compensation_queue(EngineContext& ctx, const std::optional<std::string>& status) {
    return ctx.db().list_compensation_orders_safe(status, 100).valid;
}

std::vector<EngineEvent> queue_housekeeping(EngineContext& ctx, const market::MarketSessionInfo& session) {
    std::vector<EngineEvent> evs;
    flush_unsent_rollbacks(ctx);
    for (auto& e : recover_stuck_processing(ctx)) evs.push_back(std::move(e));
    for (auto& e : migrate_legacy_resting(ctx)) evs.push_back(std::move(e));
    for (auto& e : roll_queued_intents(ctx, session)) evs.push_back(std::move(e));
    return evs;
}

Json queue_summary(EngineContext& ctx) {
    Json j = Json::object();
    std::int64_t queued = 0, processing = 0, resting = 0, cash_deferred = 0;
    for (const auto& c : ctx.db().list_compensation_orders_safe(std::nullopt, 100).valid) {
        switch (c.status) {
            case core::CompStatus::Queued:
                ++queued;
                cash_deferred += c.cash_deferred ? 1 : 0;
                break;
            case core::CompStatus::Processing: ++processing; break;
            case core::CompStatus::RestingLimit: ++resting; break;
            case core::CompStatus::Executed:
            case core::CompStatus::ConvertedToSignal:
            case core::CompStatus::CancelledGapChase:
            case core::CompStatus::CancelledGapDrop:
            case core::CompStatus::ExpiredUnfilled:
            case core::CompStatus::CancelledUser:
            case core::CompStatus::Failed: break;
        }
    }
    j["queued"] = queued;
    j["processing"] = processing;
    j["resting_limit"] = resting;
    j["cash_deferred"] = cash_deferred;
    return j;
}

}  // namespace gt::engine
