// GridTrader route C - M4-B compensation queue management (see comp_queue.hpp).
#include "engine/us_fee_timeline.hpp"
#include "engine/tw_schedule.hpp"
#include "engine/comp_queue.hpp"

#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/intents.hpp"
#include "engine/order_gateway.hpp"
#include "engine/order_guards.hpp"
#include "engine/spot_orders.hpp"
#include "storage/codec_comp.hpp"
#include <algorithm>

namespace gt::engine {

std::vector<storage::QueuedCompensationOrder> queued_stock_comps(EngineContext& ctx, const std::string& symbol) {
    auto queued = ctx.db().list_compensation_orders(std::string("queued"));
    std::erase_if(queued, [&](const auto& c) {
        return c.custom_etf_id || c.source == storage::CompSource::CustomEtf || (!symbol.empty() && c.symbol != symbol);
    });
    std::sort(queued.begin(), queued.end(),
              [](const auto& a, const auto& b) { return a.created_at != b.created_at ? a.created_at < b.created_at : a.id < b.id; });
    return queued;
}

std::optional<Px> stock_comp_open_price(EngineContext& ctx, const storage::QueuedCompensationOrder& item,
                                        const feeds::Quote& quote, const market::MarketSessionInfo& session) {
    if (ctx.profile().tw() && session.is_preopen_auction) {
        Px ref;
        try {
            ref = ctx.broker().get_reference_price(item.symbol).value_or(Px{});
        } catch (const std::exception&) {
            ref = Px{};
        }
        if (!ref.is_positive() && !ctx.profile().paper) return std::nullopt;
        const auto price = ref.is_positive() ? ref : (quote.prev_close.is_positive() ? quote.prev_close : quote.price);
        if (!price.is_positive() || quote.is_halted) return std::nullopt;
        return price;
    }
    // Exits accept exit-grade quotes. Thin US prints only qualify for select RTH buys.
    const bool buy_thin = item.source == storage::CompSource::Spot || item.cap_mode == storage::CapMode::BestOpen ||
                          !item.rolled_order_ids.empty();
    const bool tradable = item.action == core::Action::Sell
        ? (quote_exit_tradable(ctx, quote, session) && us_exit_trigger_grade(ctx, quote, session))
        : ((quote_tradable(ctx, quote, true) && us_trigger_grade(ctx, quote, session)) ||
           (buy_thin && session.is_rth && us_thin_rth_tradable(ctx, quote, session)));
    if (tradable) return quote.price;
    // D12-F2 (P1-4): queued RTH LMT orders use live BBO / TW fresh contract+open proof (no 09:00 cliff / 20m disp lockout).
    if (item.order_type == storage::OrderKind::Lmt && session.is_rth) {
        if (const auto fb = rth_lmt_fallback_reference(ctx, item.symbol, quote, session)) return *fb;
    }
    return std::nullopt;
}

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
        UsBuyBook us_book;
        const BuyReservations pre_res = buy_reservations(ctx, s, {}, true, &us_book);
        fa.extra_monthly_volume = pre_res.open_buy_gross;
        reserve_net = buy_cash_reserve_net(ctx, req.quantity, unit, sym, fa, s);
        CashGateOptions go;
        go.symbol = sym;
        go.notify_on_block = true;
        go.read_only = true;
        go.precomputed_reservations = pre_res;
        const Money required = ctx.profile().tw() ? reserve_net : us_book.incremental(notional_2dp(unit, req.quantity), s);
        const CashGateResult g = evaluate_buy_cash_gate(ctx, required, go);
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
    c.scheduled_open_tw = scheduled_open(c, ctx.profile().tw(), ctx.now_ms(), sess.next_rth_exec_tw);
    c.reason = req.reason.empty() ? std::string(manual ? "手動" : "機器人") + (req.action == core::Action::Buy ? "買進" : "賣出") +
                                        (ctx.profile().tw() ? "預約委託" : "預約開盤補償") + "（" + c.scheduled_open_tw + "）"
                                  : "[" + sess.label_zh + "] " + req.reason;
    c.note = req.note;
    c.queued_session = std::string(core::to_string(sess.session));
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
