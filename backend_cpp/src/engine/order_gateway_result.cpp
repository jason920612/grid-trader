// GridTrader route C - M4-A OrderGateway post-broker bookkeeping (strategy_engine.py _execute_buy / _execute_sell /
// place_spot_order result handling), see order_gateway.hpp.
#include "engine/sync_slices.hpp"
#include "engine/bot_legs.hpp"
#include "engine/cash_gate.hpp"
#include "engine/etf/fills_etf.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/fills.hpp"
#include "engine/intents.hpp"
#include "engine/order_gateway.hpp"
#include "engine/reject_backoff.hpp"
#include "engine/order_updates.hpp"
#include "engine/order_cancel.hpp"
#include "engine/tentative_price.hpp"
#include "engine/working_evidence.hpp"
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
        case SubmitKind::Cancelled:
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
    const auto& initial = res.initial_trade;
    const bool owns_initial = initial && !broker_id.empty() && initial->broker_order_id == broker_id &&
                              broker_trade_affirmatively_owns_order(ctx, o, *initial, !ctx.profile().paper);
    const bool unproven_fill = !ctx.profile().paper && res.status == broker::OrderOutcome::Filled &&
                               (!owns_initial || initial->status != broker::TradeStatus::Filled ||
                                initial->filled_qty != o.quantity || initial->has_fractional_fill || initial->unverified_cancel);
    const bool clean_refusal = initial && initial->status == broker::TradeStatus::Rejected &&
        (owns_initial || (broker_id.empty() && initial->broker_order_id.empty() &&
                          broker_trade_affirmatively_owns_order(ctx, o, *initial, false))) &&
        initial->filled_qty == Shares{} && !initial->has_fractional_fill && !initial->unverified_cancel &&
        !initial->price_conflict && !initial->cancel_evidence_conflict && !initial->deal_data_anomaly &&
        !incomplete_deal_coverage(*initial) && !initial->deals_qty.is_positive() && initial->deals.empty() &&
        initial->priced_filled_qty.is_zero() && initial->exact_filled_qty.value_or(Ratio{}).is_zero() &&
        initial->exact_cum_gross.value_or(Money{}).is_zero() && initial->exact_cum_value.value_or(Money{}).is_zero();
    const bool inconsistent_initial = !ctx.profile().paper && initial &&
        (initial->broker_order_id != broker_id || (res.status == broker::OrderOutcome::Rejected && !clean_refusal));
    const bool ambiguous = res.status == broker::OrderOutcome::Unknown || unpriced_fill ||
                           ((res.status == broker::OrderOutcome::Submitted || res.status == broker::OrderOutcome::Filled) &&
                            broker_id.empty());
    SubmitOutcome out;
    o.updated_at = ctx.now_iso();
    o.note = with_note(o.note, res.message);
    const bool bad_fill = res.status == broker::OrderOutcome::Filled &&
        (!within_limit(o, res.fill_price.value_or(Px{}), o.quantity) ||
         (initial && (initial->price_conflict || initial->cancel_evidence_conflict || initial->deal_conflict ||
                      !valid_execution_evidence(ctx, o, *initial))));
    const bool flagged_initial = initial && (initial->price_conflict || initial->deal_data_anomaly || initial->unpriced_deals_present) &&
        (res.status == broker::OrderOutcome::Unknown || initial->deal_conflict || initial->price_conflict || initial->deal_data_anomaly);
    bool matched_flag = false;
    if (initial && broker_id == initial->broker_order_id && (flagged_initial || ambiguous || incomplete_deal_coverage(*initial))) {
        auto identity = *initial;
        identity.deal_conflict = false; // The dispatch echo can raise the reservation floor, never prove a fill.
        matched_flag = broker_trade_affirmatively_owns_order(ctx, o, identity, false);
    }
    // Run in the same transaction as the first save of the result, even if settlement never starts.
    const auto retain_initial = [&] {
        if (!owns_initial && !matched_flag) return;
        const auto qty = observed_execution_quantity(*initial);
        const bool incomplete = incomplete_deal_coverage(*initial);
        if (incomplete && ((!initial->deal_data_anomaly && !initial->deal_conflict) || initial->unpriced_deals_present))
            o.pricing_requires_deals = true;
        remember_observed_qty(ctx, o, qty);
        if (initial->has_fractional_fill || qty.raw() % Ratio::kScale != 0) o.last_fractional_qty = qty;
        if (incomplete || qty.is_positive()) ctx.db().set_kv("deals_gross_pending:" + o.id, ctx.now_iso(), ctx.now_iso());
    };
    if (unproven_fill || inconsistent_initial || bad_fill || flagged_initial) {
        o.broker_order_id = broker_id;
        out.kind = SubmitKind::Unknown;
        out.message = "券商回覆無法核實委託與成交股數。未入帳，仍保留圈存。系統會繼續對帳，請至券商核對後再處理。";
        o.note = with_note(o.note, out.message);
        ctx.db().atomic([&] {
            set_status(o, core::OrderStatus::NeedsReview);
            Json evidence{{"broker_order_id", broker_id}, {"reported_qty", initial ? initial->filled_qty.count() : o.quantity.count()},
                          {"price_raw", res.fill_price.value_or(Px{}).raw()}};
            ctx.db().set_kv((matched_flag || (bad_fill && owns_initial && !unproven_fill && !inconsistent_initial)
                             ? "evidence_pending:" : "identity_conflict:") + o.id, evidence.dump(), ctx.now_iso());
            retain_initial();
            if (initial && initial->deal_data_anomaly) o.review_kind = "deal_anomaly";
            if (initial && (initial->price_conflict || initial->cancel_evidence_conflict))
                mark_price_lock(ctx, o, initial->price_conflict);
            ctx.db().save_order(o);
            if (bad_fill || flagged_initial || o.tentative_fill_price) ctx.db().set_kv("deals_gross_pending:" + o.id, ctx.now_iso(), ctx.now_iso());
            leg_after(ctx, o, SubmitKind::Unknown);
        });
        out.events.push_back(make_event("order_needs_review", Json{{"order", order_json(o)}, {"reason", out.message}}));
        ctx.emit_and_notify(out.events.back());
        out.events.back().payload["_notified"] = true;
    } else if (ambiguous) {
        // outcome unknown: the order MAY be at the exchange -> keep everything locked, never re-send
        ctx.db().atomic([&] {
            set_status(o, core::OrderStatus::Unknown);
            o.broker_order_id = broker_id;
            retain_initial();
            if (res.initial_trade && res.initial_trade->status == broker::TradeStatus::Unknown &&
                (res.initial_trade->status_detail == broker::kPendingSubmit ||
                 res.initial_trade->status_detail == broker::kInactivePending)) {
                ctx.db().set_kv("pending_ack:" + o.id, res.initial_trade->status_detail, o.created_at);
            }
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
        out.events.back().payload["_notified"] = true;
    } else if (res.status == broker::OrderOutcome::Rejected) {
        const core::RejectCategory cat =
            classify_order_rejection(res.message, broker::to_string(res.error_code));
        std::optional<EngineEvent> paused;
        ctx.db().atomic([&] {
            set_status(o, core::OrderStatus::Rejected);
            o.reject_category = cat;
            o.broker_order_id = broker_id.empty() ? new_id("REJ-", 6) : broker_id;
            ctx.db().save_order(o);
            leg_after(ctx, o, SubmitKind::Rejected);  // reservation released: terminal row + leg unlocked
            if (bot_leg(o)) {
                if (auto bot = ctx.db().get_bot(*o.bot_id); bot && !bot->custom_etf_id) {
                    paused = record_bot_rejection(*bot, res.message.empty() ? "券商拒單" : res.message, o.action, cat, ctx.now_ms(),
                                                  ctx.profile());
                    ctx.db().save_bot(*bot, ctx.now_iso());
                } else if (bot && etf::halt_rejected_leg(*bot, o)) {
                    // Persist the stop with the rejection. record_etf_send counts the attempt only once.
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
        if (should_push_rejection(o.bot_id.value_or(o.symbol), o.action, cat)) {
            ctx.notify({out.events.back()});
            out.events.back().payload["_notified"] = true;
        }
        if (paused) {
            out.events.push_back(*paused);
            ctx.emit_and_notify(*paused);
            out.events.back().payload["_notified"] = true;
        }
    } else if (res.status == broker::OrderOutcome::Submitted || (owns_initial && initial->status == broker::TradeStatus::Filled)) {
        ctx.db().atomic([&] {
            set_status(o, core::OrderStatus::Submitted);
            o.broker_order_id = broker_id;
            retain_initial();
            if (res.initial_trade && res.initial_trade->status == broker::TradeStatus::Unknown &&
                (res.initial_trade->status_detail == broker::kPendingSubmit ||
                 res.initial_trade->status_detail == broker::kInactivePending)) {
                ctx.db().set_kv("pending_ack:" + o.id, res.initial_trade->status_detail, o.created_at);
            }
            ctx.db().save_order(o);
            leg_after(ctx, o, SubmitKind::Submitted);
        });
        out.kind = SubmitKind::Submitted;
        out.message = res.message;
        Json p = Json::object();
        p["order"] = order_json(o);
        out.events.push_back(make_event("order_submitted", std::move(p)));
        ctx.emit(out.events.back());
        // H7: immediately settle synchronous fills / partial fills / IOC auto-cancels returned in place_order!
        if (res.initial_trade) {
            try {
                std::vector<EngineEvent> events;
                const bool settled = apply_sync_batch(ctx, {&*res.initial_trade}, events);
                for (const auto& ev : events) {
                    out.events.push_back(ev);
                    if (!ev.payload.value("_notified", false)) {
                        ctx.notify({ev});
                        out.events.back().payload["_notified"] = true;
                    }
                }
                if (!settled) throw EngineError("券商回報的成交明細尚未完成入帳");
                if (auto fresh = ctx.db().get_order_by_id(o.id)) {
                    o = *fresh;
                    using Status = core::OrderStatus;
                    if (owns_initial && is_affirmatively_working_trade(*initial) &&
                        (o.status == Status::Submitted || o.status == Status::PartiallyFilled) &&
                        initial->filled_qty == o.filled_quantity && !outstanding_evidence(ctx, o) &&
                        intent_seen_tracked(ctx, o)) stamp_intent_seen_working(ctx, o);
                    if (!initial->message.empty()) out.message = initial->message;
                    if (o.status == Status::Filled) out.kind = SubmitKind::Filled;
                    else if (o.status == Status::Cancelled || o.status == Status::Expired) out.kind = SubmitKind::Cancelled;
                    else if (o.status == Status::Rejected) {
                        out.kind = SubmitKind::Rejected;
                        out.reject_category = classify_order_rejection(out.message, broker::to_string(res.error_code));
                    } else if (o.status == Status::Unknown || o.status == Status::PendingSubmit ||
                               (o.status == Status::NeedsReview && (initial->status != broker::TradeStatus::Submitted ||
                                initial->filled_qty.is_positive() || initial->has_fractional_fill || initial->unverified_cancel ||
                                initial->identity_conflict || initial->deal_conflict))) out.kind = SubmitKind::Unknown;
                    // A non-economic working ACK still acknowledges dispatch. Its quarantined row
                    // remains authoritative for callers deciding whether to continue a basket.
                }
            } catch (const std::exception& e) {
                // Never let a stale submitted draft overwrite a committed fill if dispatch of its event failed.
                o = ctx.db().get_order_by_id(o.id).value();
                out.kind = SubmitKind::Unknown;
                out.message = "券商已回報，入帳結果待確認。請核對委託與成交紀錄，切勿重複送單。";
                log_event(core::LogLevel::Error, "initial_trade_settle_failed",
                          {{"order_id", o.id}, {"broker_order_id", broker_id}, {"error", std::string(e.what())}});
            }
        }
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
        fa.order_type = to_core_order_type(o.order_type, o.tif);
        fa.tif = to_core_tif(o.tif);
        if (ctx.profile().tw()) fa.actual_lot = tw_lot_for(o.quantity);
        FeeQuote exact;
        FillResult fr;
        const auto book = [&] {
            exact = ctx.calc_fees(o.action, o.quantity, fill_p, o.symbol, fa, &s);
            storage::OrderFill f;
            f.id = new_id("fill-", 10);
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
            const auto written = record_execution(ctx, f, &o);
            if (written != FillWrite::Inserted) throw written;
            ctx.db().set_kv("unverified_fill_time:" + o.id, "1", f.created_at);
            set_status(o, core::OrderStatus::Filled);
            o.broker_order_id = broker_id;
            o.filled_quantity = o.quantity;
            o.cum_filled_value_usd = notional_4dp(fill_p, o.quantity);
            o.fill_price = fill_p;
            o.notional_usd = exact.gross;
            o.fee_usd = exact.total_fees;
            o.booked_fee_usd = exact.total_fees;
            ctx.db().save_order(o);
            const FillDelta d{o.quantity, fill_p, exact.gross, exact.total_fees, true, f.id};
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
        };
        try {
            ctx.db().atomic(book);
        } catch (FillWrite written) {
            // A failed nested insert poisons its enclosing transaction. Quarantine only after rollback.
            const auto existing = ctx.db().get_order_by_id(o.id);
            if (written == FillWrite::Duplicate && existing && existing->status == core::OrderStatus::Filled &&
                existing->broker_order_id == broker_id && existing->filled_quantity == o.quantity &&
                existing->symbol == o.symbol && existing->action == o.action && existing->fill_price == fill_p &&
                existing->notional_usd == exact.gross && booked_fills_match(*existing, ctx.db().list_order_fills(o.id))) {
                out.order = *existing;
                out.kind = SubmitKind::Filled;
                return out;
            }
            out.kind = SubmitKind::Unknown;
            out.message = written == FillWrite::Duplicate ? "本機已有相同股數的成交明細，未重複入帳。請核對帳款。"
                                                         : "本機無法寫入成交明細，未入帳，仍保留圈存。請核對帳款。";
            ctx.db().atomic([&] {
                o.broker_order_id = broker_id;
                set_status(o, core::OrderStatus::NeedsReview);
                o.note = with_note(o.note, out.message);
                ctx.db().save_order(o);
                ctx.db().set_kv("deals_gross_pending:" + o.id, ctx.now_iso(), ctx.now_iso());
                leg_after(ctx, o, out.kind);
            });
            out.events.push_back(make_event("order_needs_review", Json{{"order", order_json(o)}, {"reason", out.message}}));
            ctx.emit_and_notify(out.events.back());
            out.events.back().payload["_notified"] = true;
        }
        if (out.kind != SubmitKind::Unknown) {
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
                    out.events.back().payload["_notified"] = true;
                }
            }
        }
    }
    // post-snapshot BUY tracking: the next broker balance may not reflect this order yet (eventual consistency)
    if (o.action == core::Action::Buy && out.kind != SubmitKind::Rejected) {
        auto& bc = ctx.balance();
        // CRO-P2-01 + AG-P1-02: post_snap models live US prefunded buying_power drop; TW T+2 never deducts acc_balance
        // on submit/fill. Handle synchronous initial_trade fills / partial+cancel / 0-fill cancel / partial fills accurately!
        if (!ctx.profile().paper && ctx.market() != core::Market::TW) {
            const bool term = core::is_terminal(o.status);
            if (term && !o.filled_quantity.is_positive()) {
                bc.erase(o.id);
                invalidate_live_balance_cache(ctx);
            } else {
                ++bc.gen;
                if (gate.broker_available) {
                    bc.last_observed_avail = gate.broker_available;
                    bc.last_observed_earmark = gate.broker_earmark;
                }
                bc.erase(o.id);
                if (term) {
                    const Money snap_gross = o.notional_usd.is_positive() ? r2(o.notional_usd) : est.gross;
                    const Money snap_net =
                        o.notional_usd.is_positive() ? r2(o.notional_usd + o.booked_fee_usd) : est.net_settlement;
                    bc.post_snap.emplace_back(
                        o.id, PostSnapBuy{snap_gross, snap_net, Shares{}, ctx.mono_ms(), gate.broker_available, true});
                    invalidate_live_balance_cache(ctx);
                } else {
                    bc.post_snap.emplace_back(o.id, PostSnapBuy{est.gross, est.net_settlement, remaining(o), ctx.mono_ms(),
                                                                gate.broker_available, false});
                }
            }
        } else if (out.kind == SubmitKind::Filled) {
            invalidate_live_balance_cache(ctx);
        } else {
            ++bc.gen;
        }
    }
    ctx.touch();
    out.order = std::move(o);
    return out;
}

}  // namespace gt::engine
