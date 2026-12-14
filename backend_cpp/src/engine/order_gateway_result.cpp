// GridTrader route C - M4-A OrderGateway post-broker bookkeeping (strategy_engine.py _execute_buy / _execute_sell /
// place_spot_order result handling), see order_gateway.hpp.
#include "engine/bot_legs.hpp"
#include "engine/cash_gate.hpp"
#include "engine/etf/fills_etf.hpp"
#include "engine/fills.hpp"
#include "engine/intents.hpp"
#include "engine/order_gateway.hpp"
#include "core/text.hpp"
#include "market/reject_classifier.hpp"

namespace gt::engine {
namespace {

using storage::LegType;
using storage::OrderRecord;

bool bot_leg(const OrderRecord& o) {
    return o.bot_id && !o.bot_id->empty() && o.leg_type && *o.leg_type != LegType::Spot && *o.leg_type != LegType::CustomEtf;
}

void leg_after(EngineContext& ctx, const OrderRecord& o, SubmitKind kind) {
    if (!bot_leg(o) || (*o.leg_type != LegType::Tranche && *o.leg_type != LegType::TpTier)) return;
    switch (kind) {
        case SubmitKind::Unknown: set_bot_leg_status(ctx, o, LegStatus::Unknown, o.id); return;
        case SubmitKind::Submitted: set_bot_leg_status(ctx, o, LegStatus::Submitted, o.broker_order_id); return;
        case SubmitKind::Rejected: revert_bot_leg_after_cancel(ctx, o); return;
        case SubmitKind::Blocked:
        case SubmitKind::Filled: return;
    }
}

std::string with_note(const std::string& note, const std::string& msg) { return msg.empty() ? note : note + " | " + msg; }

}  // namespace

SubmitOutcome OrderGateway::finish(SubmitIntent& in, const broker::BrokerOrderResult& res, const CashGateResult& gate,
                                   const FeeQuote& est) {
    EngineContext& ctx = ctx_;
    OrderRecord o = in.draft;
    const storage::AppSettings s = ctx.settings();
    const std::string broker_id = std::string(core::text::py_strip(res.broker_order_id));
    // M4-Fix-1 P0-1: a synchronous fill with no usable price (MKT, no reservation price) is never booked at 0
    const bool unpriced_fill = res.status == broker::OrderOutcome::Filled && !(res.fill_price && res.fill_price->is_positive()) &&
                               !o.limit_price.is_positive();
    const bool ambiguous = res.status == broker::OrderOutcome::Unknown || unpriced_fill ||
                           ((res.status == broker::OrderOutcome::Submitted || res.status == broker::OrderOutcome::Filled) &&
                            broker_id.empty());
    SubmitOutcome out;
    o.updated_at = ctx.now_iso();
    o.note = with_note(o.note, res.message);
    if (ambiguous) {
        // outcome unknown: the order MAY be at the exchange -> keep everything locked, never re-send
        ctx.db().atomic([&] {
            set_status(o, core::OrderStatus::Unknown);
            o.broker_order_id = broker_id;
            ctx.db().save_order(o);
            leg_after(ctx, o, SubmitKind::Unknown);
        });
        out.kind = SubmitKind::Unknown;
        out.message = res.message.empty() ? "下單結果不明，已鎖定批次待券商對帳確認" : res.message;
        Json p = Json::object();
        p["order"] = order_json(o);
        p["reason"] = out.message;
        out.events.push_back(make_event("order_unknown", std::move(p)));
        ctx.emit_and_notify(out.events.back());
    } else if (res.status == broker::OrderOutcome::Rejected) {
        const core::RejectCategory cat =
            market::classify_rejection(res.message, broker::to_string(res.error_code));
        std::optional<EngineEvent> paused;
        ctx.db().atomic([&] {
            set_status(o, core::OrderStatus::Rejected);
            o.broker_order_id = broker_id.empty() ? new_id("REJ-", 6) : broker_id;
            ctx.db().save_order(o);
            leg_after(ctx, o, SubmitKind::Rejected);  // reservation released: terminal row + leg unlocked
            if (bot_leg(o)) {
                if (auto bot = ctx.db().get_bot(*o.bot_id); bot && !bot->custom_etf_id) {
                    paused = record_bot_rejection(*bot, res.message.empty() ? "券商拒單" : res.message, o.action, cat, ctx.now_ms(),
                                                  ctx.profile());
                    ctx.db().save_bot(*bot, ctx.now_iso());
                }
            }
        });
        ctx.backoff().record(o.symbol, o.action, cat, res.message, ctx.mono_ms());
        out.kind = SubmitKind::Rejected;
        out.reject_category = cat;
        out.message = res.message;
        Json p = Json::object();
        p["order"] = order_json(o);
        p["message"] = res.message;
        p["reject_category"] = std::string(core::to_string(cat));
        out.events.push_back(make_event("order_rejected", std::move(p)));
        ctx.emit(out.events.back());
        if (should_push_rejection(o.bot_id.value_or(o.symbol), o.action, cat)) ctx.notify({out.events.back()});
        if (paused) {
            out.events.push_back(*paused);
            ctx.emit_and_notify(*paused);
        }
    } else if (res.status == broker::OrderOutcome::Submitted) {
        ctx.db().atomic([&] {
            set_status(o, core::OrderStatus::Submitted);
            o.broker_order_id = broker_id;
            ctx.db().save_order(o);
            leg_after(ctx, o, SubmitKind::Submitted);
        });
        // M5-Fix P1-C: alive at submission (its own tiny write, never able to roll the Submitted row back)
        if (intent_seen_tracked(ctx, o)) stamp_intent_seen_working(ctx, o);
        out.kind = SubmitKind::Submitted;
        out.message = res.message;
        Json p = Json::object();
        p["order"] = order_json(o);
        out.events.push_back(make_event("order_submitted", std::move(p)));
        ctx.emit(out.events.back());
    } else {
        // synchronous full fill (paper marketable order): fill row + settlement in ONE transaction
        const Px fill_p = res.fill_price && res.fill_price->is_positive() ? *res.fill_price : o.limit_price;
        o.tentative_fill_price = !(res.fill_price && res.fill_price->is_positive());  // a reference price is corrected later
        Px quote_px = fill_p;
        if (o.action == core::Action::Sell && bot_leg(o)) {
            try {
                // V-P1-06: only adopt live quote when fresh, tradable, non-halted, and non-Synthetic; else use actual fill_p.
                const feeds::Quote q = ctx.broker().get_quote(o.symbol);
                if (q.price.is_positive() && !q.is_halted &&
                    (ctx.profile().paper || (!q.is_stale && feeds::is_tradable_source(q.source) && q.origin != feeds::QuoteOrigin::Synthetic))) {
                    quote_px = q.price;
                }
            } catch (const std::exception&) {
                quote_px = fill_p;
            }
        }
        FeeArgs fa;
        fa.exclude_order_id = o.id;
        fa.order_type = to_core_order_type(o.order_type, o.tif);
        fa.tif = to_core_tif(o.tif);
        if (ctx.profile().tw()) fa.actual_lot = tw_lot_for(o.quantity);
        const FeeQuote exact = ctx.calc_fees(o.action, o.quantity, fill_p, o.symbol, fa, &s);
        FillResult fr;
        ctx.db().atomic([&] {
            set_status(o, core::OrderStatus::Filled);
            o.broker_order_id = broker_id;
            o.filled_quantity = o.quantity;
            o.cum_filled_value_usd = notional_4dp(fill_p, o.quantity);
            o.fill_price = fill_p;
            o.notional_usd = exact.gross;
            o.fee_usd = exact.total_fees;
            o.booked_fee_usd = exact.total_fees;
            ctx.db().save_order(o);
            storage::OrderFill f;
            f.order_id = o.id;
            f.broker_order_id = broker_id;
            f.symbol = o.symbol;
            f.action = std::string(core::to_string(o.action));
            f.delta_qty = o.quantity;
            f.cum_filled_qty = o.quantity;
            f.fill_price = fill_p;
            f.notional_usd = exact.gross;
            f.fee_usd = exact.total_fees;
            f.created_at = o.updated_at.value_or(ctx.now_iso());
            ctx.db().record_order_fill(f);
            const FillDelta d{o.quantity, fill_p, exact.gross, exact.total_fees, true};
            std::optional<storage::BotConfig> bot = bot_leg(o) ? ctx.db().get_bot(*o.bot_id) : std::nullopt;
            if (o.leg_type == LegType::CustomEtf) {
                fr = etf::apply_custom_etf_fill(ctx, o, d, s);  // M4-C1: the ETF's own constituent rows
            } else if (bot && o.action == core::Action::Buy) {
                fr = apply_buy_fill(ctx, *bot, o.leg_type == LegType::Tranche ? std::optional<std::int64_t>(o.leg_index) : std::nullopt,
                                    d, o, s);
            } else if (bot) {
                fr = apply_sell_fill(ctx, *bot, o.leg_type == LegType::TpTier ? std::optional<std::int64_t>(o.leg_index) : std::nullopt,
                                     d, o, quote_px, s);
            } else {
                fr = apply_spot_fill(ctx, o, d, s);
            }
        });
        ctx.backoff().clear(o.symbol, o.action);
        out.kind = SubmitKind::Filled;
        out.message = res.message;
        out.events.push_back(fr.event);
        ctx.emit(fr.event);
        for (const auto& a : fr.alerts) {
            out.events.push_back(a);
            if (etf::is_silent_fill_alert(a.type)) {
                ctx.emit(a);
            } else {
                ctx.emit_and_notify(a);
            }
        }
    }
    // post-snapshot BUY tracking: the next broker balance may not reflect this order yet (eventual consistency)
    if (o.action == core::Action::Buy && out.kind != SubmitKind::Rejected) {
        auto& bc = ctx.balance();
        if (out.kind == SubmitKind::Filled) {
            invalidate_live_balance_cache(ctx);
        } else {
            ++bc.gen;
            // CRO-P2-01: post_snap models US prefunded buying_power drop; TW T+2 never deducts acc_balance on submit/fill.
            if (ctx.market() != core::Market::TW) {
                if (gate.broker_available) {
                    bc.last_observed_avail = gate.broker_available;
                    bc.last_observed_earmark = gate.broker_earmark;
                }
                bc.erase(o.id);
                bc.post_snap.emplace_back(o.id, PostSnapBuy{est.gross, est.net_settlement, o.quantity, ctx.mono_ms(),
                                                            gate.broker_available, false});
            }
        }
    }
    ctx.touch();
    out.order = std::move(o);
    return out;
}

}  // namespace gt::engine
