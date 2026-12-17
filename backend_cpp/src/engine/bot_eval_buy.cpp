// GridTrader route C - M4-B grid-bot BUY side (see bot_eval_buy.hpp).
#include "engine/bot_eval_buy.hpp"

#include "engine/bot_legs.hpp"
#include "engine/bot_rules.hpp"
#include "engine/comp_dispatch.hpp"
#include "engine/disposition.hpp"
#include "engine/order_guards.hpp"

namespace gt::engine {
namespace {

std::string event_for(const SubmitOutcome& out) {
    switch (out.kind) {
        case SubmitKind::Blocked: {
            const BlockCode c = out.block_code.value_or(BlockCode::InvalidOrder);
            if (c == BlockCode::KillSwitch) return "blocked_kill_switch";
            if (out.order.action == core::Action::Buy &&
                (c == BlockCode::InsufficientCash || c == BlockCode::BalanceUnavailable || c == BlockCode::CashMismatch)) {
                return "buy_blocked_insufficient_cash";
            }
            return "order_blocked";
        }
        case SubmitKind::Cancelled: return "order_cancelled";
        case SubmitKind::Rejected: return "order_rejected";
        case SubmitKind::Unknown: return "order_unknown";
        case SubmitKind::Submitted: return out.order.filled_quantity.is_positive() ? "order_partial_filled" : "order_submitted";
        case SubmitKind::Filled:
            return out.order.filled_quantity < out.order.quantity ? "order_partial_filled" : "order_filled";
    }
    return "order_blocked";
}

SubmitOutcome blocked_outcome(const storage::OrderRecord& draft, BlockCode code, std::string msg) {
    SubmitOutcome out;
    out.kind = SubmitKind::Blocked;
    out.order = draft;
    out.block_code = code;
    out.message = std::move(msg);
    return out;
}

SubmitOutcome submit_buy_leg(EngineContext& ctx, OrderGateway& gw, const storage::BotConfig& bot, const BuyExec& args, Shares leg_qty,
                             const std::string& note, const std::string& key) {
    storage::OrderRecord d;
    d.bot_id = bot.id;
    d.bot_name = bot.name;
    d.leg_type = args.tranche_index ? storage::LegType::Tranche : storage::LegType::ManualBot;
    d.leg_index = args.tranche_index.value_or(0);
    d.cycle_count = bot.cycle_count;
    if (!args.comp_id.empty()) d.comp_id = args.comp_id;
    if (!key.empty()) d.idempotency_key = key;
    d.symbol = bot.symbol;
    d.action = core::Action::Buy;
    d.order_type = storage::OrderKind::Lmt;
    d.tif = default_tif(ctx);
    d.note = note;
    if (args.tranche_index) {
        // P1-3: a queued compensation BUY of the same tranche would double-buy at the open
        ctx.db().cancel_compensation_orders_for_bot(bot.id, "第 " + std::to_string(*args.tranche_index) + " 批已觸發送單，自動取消同批排隊補償單",
                                                    ctx.now_iso(), core::Action::Buy, storage::LegType::Tranche, *args.tranche_index);
    }
    Px limit = round_market_price(ctx, args.limit, bot.symbol, core::Round::Floor, true, core::Action::Buy);
    const Shares qty = first_leg_qty(ctx, leg_qty);
    d.quantity = qty;
    d.limit_price = limit;
    if (!qty.is_positive()) return blocked_outcome(d, BlockCode::InvalidOrder, "買進股數必須大於 0");
    if (!limit.is_positive()) return blocked_outcome(d, BlockCode::InvalidOrder, "買進限價必須大於 0");
    if (ctx.market() == core::Market::TW && qty.count() < Shares::kTwLot && !args.resting) {
        // P0-6: an odd-lot leg is priced from the separate odd-lot book (a common price may never fill)
        if (const auto q = safe_quote(ctx, bot.symbol); q && q->price.is_positive()) {
            limit = tw_odd_lot_adjusted_limit(ctx, core::Action::Buy, qty, bot.symbol, limit, q->price);
            if (args.price_cap && args.price_cap->is_positive()) limit = core::min_of(limit, *args.price_cap);
            d.limit_price = limit;
        }
    }
    SubmitIntent in;
    in.draft = std::move(d);
    in.origin = !args.comp_id.empty() ? OrderOrigin::Compensation : (args.tranche_index ? OrderOrigin::BotTranche : OrderOrigin::ManualBot);
    in.ex.comp_ids = args.exclude_comp_ids;
    if (!args.comp_id.empty()) in.ex.comp_ids.insert(args.comp_id);
    in.exclude_comp_id = args.comp_id;
    in.lock_leg = args.tranche_index.has_value();
    // M5-Fix P1-A: neither an engine trigger (cash_backoff) nor a compensation = the manual one-tap buy: a user action
    // for the cash gate (its forced refresh is never throttled) even when it locks a waiting tranche (BotTranche)
    in.user_action = !args.cash_backoff && args.comp_id.empty();
    return gw.submit(std::move(in));
}

}  // namespace

Json LegRun::to_json() const {
    Json j = Json::object();
    j["event"] = event;
    j["kind"] = std::string(to_string(kind));
    j["block_code"] = block_code ? Json(std::string(to_string(*block_code))) : Json();
    j["reject_category"] = reject_category ? Json(std::string(core::to_string(*reject_category))) : Json();
    j["message"] = message;
    j["requested_quantity"] = requested.count();
    j["sent_quantity"] = sent.count();
    j["filled_quantity"] = filled.count();
    j["unknown"] = unknown;
    Json legs = Json::array();
    for (const auto& o : orders) legs.push_back(order_json(o));
    j["split_orders"] = std::move(legs);
    return j;
}

void absorb_leg(LegRun& run, SubmitOutcome&& out, bool first) {
    const bool unknown_leg = out.kind == SubmitKind::Unknown;
    if (out.kind == SubmitKind::Cancelled && out.order.reject_category) {
        out.kind = SubmitKind::Rejected;
        out.reject_category = out.order.reject_category;
    }
    if (first || unknown_leg || (out.kind == SubmitKind::Rejected && out.order.comp_id)) {
        run.kind = out.kind;
        run.block_code = out.block_code;
        run.reject_category = out.reject_category;
        run.message = out.message;
        run.event = event_for(out);
    }
    if (unknown_leg) run.unknown = true;
    if (out.kind == SubmitKind::Cancelled || out.kind == SubmitKind::Rejected)
        run.sent = run.sent + dispatched_quantity(out.order);
    if (out.kind == SubmitKind::Submitted || out.kind == SubmitKind::Filled) run.sent = run.sent + out.order.quantity;
    run.filled = run.filled + out.order.filled_quantity;
    for (auto& e : out.events) run.events.push_back(std::move(e));
    if (out.kind != SubmitKind::Blocked) run.orders.push_back(std::move(out.order));
}

LegRun execute_buy_all_legs(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, const BuyExec& args) {
    LegRun run;
    run.requested = args.quantity;
    const auto bot0 = ctx.db().get_bot(bot_id);
    if (!bot0) {
        run.event = "order_blocked";
        run.block_code = BlockCode::InvalidOrder;
        run.message = "找不到機器人";
        return run;
    }
    if (bot0->custom_etf_id) {
        run.event = "order_blocked";
        run.block_code = BlockCode::InvalidOrder;
        run.message = "自組 ETF 機器人禁止進入單股買進執行路徑";
        return run;
    }
    if (disposition_blocks_buy(ctx, bot0->symbol, args.quantity)) {
        const auto disp = disposition_info(ctx, bot0->symbol);
        if (disp && disp->status_unknown) {
            // P2-23: transient unknown skips buy without latching bot.disposition_buy_hold or sending a bogus 0-level alert!
            run.event = "order_blocked";
            run.block_code = BlockCode::BrokerUnhealthy;
            run.message = bot0->symbol + " 處置狀態暫時無法確認，為保安全先略過本輪買進（待連線恢復後自動恢復）";
            return run;
        }
        // Wave 2 (A4): the intent is kept; reserve_earmarking is NEVER called
        storage::BotConfig b = *bot0;
        if (auto ev = sync_bot_disposition_hold(ctx, b, true)) run.events.push_back(*ev);
        run.event = "buy_held_disposition";
        run.block_code = BlockCode::InvalidOrder;
        run.message = bot0->symbol + " 為需預收款之處置股，暫停買進（意圖保留，解除處置後自動恢復）";
        return run;
    }
    const auto legs = tw_legs(ctx, args.quantity, args.allow_odd);
    for (std::size_t i = 0; i < legs.size(); ++i) {
        auto bot = ctx.db().get_bot(bot_id);
        if (!bot || (i > 0 && bot_paused(*bot))) break;
        if (args.tranche_index && find_tranche(*bot, *args.tranche_index) == nullptr) break;
        const std::string note = i == 0 ? args.note
                                        : args.note + "（整股＋零股一次送齊 " + std::to_string(i + 1) + "/" + std::to_string(legs.size()) + "）";
        const std::string key = args.idempotency_key.empty() ? std::string()
                                : (i == 0 ? args.idempotency_key : args.idempotency_key + "|twleg|" + std::to_string(i));
        SubmitOutcome out = submit_buy_leg(ctx, gw, *bot, args, legs[i], note, key);
        const bool ok = out.kind == SubmitKind::Submitted || out.kind == SubmitKind::Filled;
        if (args.cash_backoff && args.tranche_index && args.comp_id.empty() && out.kind == SubmitKind::Blocked && out.block_code &&
            is_cash_block(*out.block_code)) {
            note_cash_block_backoff(ctx, bot_id, *args.tranche_index);  // M5-Fix P1-A: any leg (whole lot or odd remainder)
        }
        absorb_leg(run, std::move(out), i == 0);
        if (!ok) break;
    }
    return run;
}

Px immediate_cap(EngineContext& ctx, const storage::BotConfig& bot, const storage::TrancheState& tr,
                 const std::optional<feeds::Quote>& quote, const market::MarketSessionInfo& session) {
    const storage::AppSettings s = ctx.settings();
    const Ratio pct = (tr.immediate_cap_pct && tr.immediate_cap_pct->is_positive()) ? *tr.immediate_cap_pct : s.max_buy_gap_chase_pct;
    std::string today = market::target_trading_date_for_session(session, ctx.market());
    if (today.empty()) today = session.et_date_str;
    Px ref;
    if (tr.immediate_anchor_date && *tr.immediate_anchor_date == today && tr.immediate_anchor_price) ref = *tr.immediate_anchor_price;
    if (!ref.is_positive()) {
        try {
            ref = ctx.broker().get_reference_price(bot.symbol).value_or(Px{});
        } catch (const std::exception&) {
            ref = Px{};
        }
    }
    if (!ref.is_positive() && quote) ref = quote->prev_close.is_positive() ? quote->prev_close : quote->price;
    if (!ref.is_positive()) ref = tr.immediate_anchor_price.value_or(tr.trigger_price);
    if (!ref.is_positive()) return Px{};
    return round_market_price(ctx, scale_pct(ref, pct, true, core::Round::Floor), bot.symbol, core::Round::Floor, false, std::nullopt);
}

LegRun handle_buy_trigger(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id, std::int64_t tranche_index,
                          const feeds::Quote& quote, const std::string& reason) {
    LegRun run;
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) return run;
    const storage::AppSettings s = ctx.settings();
    if (ctx.kill().latched() || ctx.kill().is_active(s.kill_switch) || bot_paused(*bot) || bot->buy_paused) return run;
    if (in_buy_backoff(ctx, *bot) || bot_exit_active(*bot)) return run;
    // M5-Fix P1-A: the cash gate refused this tranche < 10 s ago -> nothing is sent now (no gateway call, no event)
    if (cash_block_backoff_active(ctx, bot->id, tranche_index)) return run;
    storage::TrancheState* tr = find_tranche(*bot, tranche_index);
    if (tr == nullptr) return run;
    const market::MarketSessionInfo session = ctx.session(&s);
    // Wave 2 (A1/A5): off-hours nothing fires - the TW tranche rests as a real ROD from 08:30, the US one waits for a
    // regular-session print, an immediate first tranche re-places itself every trading day at its own daily cap.
    if (ctx.must_queue_for_rth(session, s)) return run;
    const bool buy_quote_ok =
        quote_tradable(ctx, quote, session.is_rth) ||
        (ctx.market() == core::Market::US && session.is_rth && us_buy_trigger_ok(ctx, quote, session));
    if (!buy_quote_ok || !us_buy_trigger_grade(ctx, quote, session)) return run;
    if (has_queued_comp_for_leg(ctx, bot->id, core::Action::Buy, storage::LegType::Tranche, tranche_index)) return run;
    const Shares rem = remaining_tranche_shares(ctx, *bot, *tr);
    if (!rem.is_positive()) return run;
    Px limit = round_market_price(ctx, scale_pct(quote.price, bot->slippage_limit_pct, true, core::Round::Ceil), bot->symbol,
                                  core::Round::Ceil, true, core::Action::Buy);
    if (tr->immediate_cap_pct && tr->immediate_cap_pct->is_positive()) {
        const Px cap = immediate_cap(ctx, *bot, *tr, quote, session);
        if (cap.is_positive()) limit = core::min_of(limit, cap);  // never above today's reference x (1 + cap %)
    }
    BuyExec args;
    args.tranche_index = tranche_index;
    args.quantity = rem;
    args.limit = limit;
    args.note = reason;
    args.cash_backoff = true;  // M5-Fix P1-A: an engine trigger (a cash block backs the tranche off for 10 s)
    return execute_buy_all_legs(ctx, gw, bot_id, args);
}

}  // namespace gt::engine
