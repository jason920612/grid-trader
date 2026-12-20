#include "engine/owner_replay.hpp"
#include "engine/us_fee_timeline.hpp"
#include "engine/reservations.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_updates.hpp"
#include "engine/bot_legs.hpp"
#include "engine/cash_gate.hpp"
#include "engine/position_protections.hpp"
#include "engine/working_evidence.hpp"
#include "storage/fill_attribution.hpp"
#include "engine/tentative_price.hpp"

#include <algorithm>
#include <limits>

namespace gt::engine {
using core::OrderStatus;

bool record_cancel_evidence(EngineContext& ctx, storage::OrderRecord& rec, const broker::BrokerCancelOutcome& co,
                            std::vector<EngineEvent>& events) {
    const auto* trade = co.observed_trade ? &*co.observed_trade : nullptr;
    const Shares observed = trade ? max_shares(co.observed_deal_qty, trade->filled_qty)
                                  : co.observed_deal_qty;
    const bool owns = trade && trade->broker_order_id == rec.broker_order_id &&
        broker_trade_affirmatively_owns_order(ctx, rec, *trade, !ctx.profile().paper);
    auto exact = core::max_of(Ratio::from_units(observed.count()), co.observed_exact_qty.value_or(Ratio{}));
    if (trade && trade->exact_filled_qty) exact = core::max_of(exact, *trade->exact_filled_qty);
    if (trade && (trade->deal_data_anomaly || trade->deal_conflict)) exact = observed_execution_quantity(*trade);
    const bool fractional = co.has_fractional_observed || exact.raw() % Ratio::kScale != 0 || (trade && trade->has_fractional_fill);
    const bool price_conflict = co.price_conflict || (trade && (trade->price_conflict || conflicting_booked_price(rec, *trade))) ||
        (observed.is_positive() && observed == rec.filled_quantity && rec.fill_price &&
         ((co.observed_avg_price && co.observed_avg_price != rec.fill_price) ||
          (trade && trade->avg_fill_price && trade->avg_fill_price != rec.fill_price)));
    const bool other_conflict = (trade && partial_without_fill(*trade)) || fractional || co.evidence_conflict ||
        (trade && (trade->deal_conflict || trade->deal_data_anomaly || trade->identity_conflict || trade->cancel_evidence_conflict)) ||
        exact > Ratio::from_units(rec.quantity.count()) || (exact.is_positive() &&
        (!owns || Ratio::from_units(trade->filled_qty.count()) != exact || exact < cancel_fill_floor(ctx, rec)));
    // A dispatch acknowledgement alone is not a terminal report. A clean cancellation
    // can retire the remainder while the execution price still needs another poll.
    // Taking the maximum above preserves exposure, but can hide a smaller, inconsistent quantity.
    const bool price_only_ack = co.ok && price_conflict && !other_conflict &&
        (!co.observed_deal_qty.is_positive() || co.observed_deal_qty == observed) &&
        (!co.observed_exact_qty || *co.observed_exact_qty == exact) &&
        (!trade || !trade->exact_filled_qty || *trade->exact_filled_qty == exact) &&
        (!trade || (owns && !trade->unverified_cancel && exact >= cancel_fill_floor(ctx, rec)));
    const bool cancelled = price_only_ack && trade && trade->status == broker::TradeStatus::Cancelled &&
        observed < rec.quantity && !rec.last_fractional_qty && !rec.manual_fill_reversed;
    const bool conflict = other_conflict || (price_conflict && !price_only_ack);
    const bool preflight_only = price_conflict && !other_conflict &&
        co.dispatch == broker::CancelDispatchState::Unsent && owns && !trade->unverified_cancel &&
        !incomplete_deal_coverage(*trade) && !trade->price_corroborated &&
        exact == Ratio::from_units(rec.filled_quantity.count()) && observed == trade->filled_qty &&
        exact >= cancel_fill_floor(ctx, rec) && !ctx.db().get_kv("unverified_cancel:" + rec.id) &&
        !ctx.db().get_kv("cancel_rpc_attempted:" + rec.id);
    ctx.db().atomic([&] {
        if (co.sent_or_unknown()) ctx.db().set_kv("cancel_rpc_attempted:" + rec.id, "1", ctx.now_iso());
        if (exact <= Ratio::from_units(rec.quantity.count())) remember_observed_qty(ctx, rec, exact);
        if (fractional) rec.last_fractional_qty = core::max_of(exact, rec.last_fractional_qty.value_or(Ratio{}));
        if (price_conflict || ((co.evidence_conflict || (trade && trade->cancel_evidence_conflict)) &&
                               (rec.filled_quantity.is_positive() || observed.is_positive())))
            mark_price_lock(ctx, rec, price_conflict);
        if (cancelled) {
            set_status(rec, OrderStatus::Cancelled);
            rec.next_cancel_retry_at.reset();
            rec.last_cancel_error.reset();
            rec.note += " | 券商已確認撤銷剩餘委託，先前成交價仍待核對。";
            ctx.db().delete_kv("unverified_cancel:" + rec.id);
            ctx.db().delete_kv("cancel_rpc_attempted:" + rec.id);
        } else if (conflict) {
            set_status(rec, OrderStatus::NeedsReview);
            if (preflight_only) {
                // No dispatch took place. The price latch alone blocks retries until corroboration.
                ctx.db().set_kv("evidence_pending:" + rec.id, ctx.now_iso(), ctx.now_iso());
                rec.next_cancel_retry_at = ctx.now_iso();
                rec.note += " | 撤單尚未送出，待券商確認成交價後自動補撤。";
            } else {
                rec.note += " | 券商撤單與成交數量待核對，仍保留剩餘圈存。";
                if (rec.review_kind.empty()) rec.review_kind = "cancel_unverified";
                ctx.db().set_kv("unverified_cancel:" + rec.id, "cancel_evidence_conflict", ctx.now_iso());
            }
            set_bot_leg_status(ctx, rec, LegStatus::Unknown);
        }
        ctx.db().save_order(rec);
        if (cancelled) revert_bot_leg_after_cancel(ctx, rec);
    });
    if (cancelled) {
        ctx.touch();
        update_buy_post_snap_on_terminal(ctx, rec);
        invalidate_live_balance_cache(ctx);
        events.push_back(make_event("order_cancelled", Json{{"order", order_json(rec)},
            {"reason", "券商已確認撤銷剩餘委託，先前成交價仍待核對。"}}));
        ctx.emit(events.back());
        if (rec.leg_type == storage::LegType::Spot || !rec.bot_id) (void)reconcile_position_protections(ctx, rec.symbol);
    } else if (owns && !fractional && !price_conflict && (observed.is_positive() || broker::is_terminal(trade->status))) {
        auto evidence = *trade;
        if (!evidence.avg_fill_price && evidence.filled_qty == observed) evidence.avg_fill_price = co.observed_avg_price;
        if (conflict) evidence.cancel_evidence_conflict = evidence.unverified_cancel = true;
        if (auto ev = process_single_order_update(ctx, evidence)) events.push_back(*ev);
    }
    return conflict;
}

void mark_price_lock(EngineContext& ctx, storage::OrderRecord& o, bool price_conflict) {
    const auto key = "price_conflict:" + o.id;
    const auto now = ctx.now_iso();
    ctx.db().atomic([&] {
        const auto previous = ctx.db().get_kv(key);
        const bool price = price_conflict || (previous && *previous != "cancel_evidence");
        o.tentative_fill_price = true;
        o.review_kind = price ? "price_conflict" : "cancel_unverified";
        ctx.db().set_kv(key, price ? "corroboration" : "cancel_evidence", now);
        ctx.db().set_kv("deals_gross_pending:" + o.id, now, now);
        ctx.db().save_order(o);
    });
}

std::optional<EngineEvent> quarantine_identity_conflict(EngineContext& ctx, storage::OrderRecord& order,
                                                       const broker::BrokerTradeStatus& upd, const std::string& now,
                                                       bool has_id_conflict_kv, CaptureDeltas* capture) {
    const auto key = "identity_conflict:" + order.id;
    const auto evidence = Json{{"broker_order_id", upd.broker_order_id}, {"status", std::string(broker::to_string(upd.status))},
                               {"symbol", upd.symbol}, {"action", upd.has_action ? std::string(core::to_string(upd.action)) : ""},
                               {"order_qty", upd.order_qty.count()}, {"filled_qty", upd.filled_qty.count()},
                               {"date", upd.trade_date_ymd}, {"time_ms", upd.order_datetime_ms.value_or(0)},
                               {"exact_qty_raw", upd.exact_filled_qty.value_or(Ratio{}).raw()},
                               {"avg_raw", upd.avg_fill_price.value_or(Px{}).raw()}}.dump();
    if (order.status == OrderStatus::NeedsReview) {
        if (!has_id_conflict_kv || upd.filled_qty.is_positive()) ctx.db().set_kv(key, evidence, now);
        return std::nullopt;
    }
    const std::string reason = "券商回報與本機委託不符或缺少交易日、標的、方向或股數。未變更帳款，請核對券商成交明細。";
    return quarantine_to_review(ctx, order, now, reason, reason, key, evidence, capture);
}

std::optional<EngineEvent> quarantine_to_review(EngineContext& ctx, storage::OrderRecord& order, const std::string& now,
                                                const std::string& note_reason, const std::string& ev_reason,
                                                const std::string& kv_key, const std::string& kv_val,
                                                CaptureDeltas* capture) {
    if (const auto lock = ctx.db().get_kv("price_conflict:" + order.id))
        order.review_kind = *lock == "cancel_evidence" ? "cancel_unverified" : "price_conflict";
    else if (kv_key.starts_with("unverified_cancel:") || ctx.db().get_kv("unverified_cancel:" + order.id))
        order.review_kind = "cancel_unverified";
    const bool already = order.status == OrderStatus::NeedsReview;
    ctx.db().atomic([&] {
        if (!kv_key.empty()) ctx.db().set_kv(kv_key, kv_val, now);
        if (already) { ctx.db().save_order(order); return; }
        set_status(order, OrderStatus::NeedsReview);
        order.updated_at = now;
        order.note += " | " + note_reason;
        ctx.db().save_order(order);
        set_bot_leg_status(ctx, order, LegStatus::Unknown);
    });
    if (already) return std::nullopt;
    ctx.touch();
    EngineEvent ev = make_event("order_needs_review", Json{{"order", order_json(order)}, {"reason", ev_reason}});
    if (capture && capture->defer_side_effects) capture->post_commit.push_back([&ctx, ev] { ctx.emit_and_notify(ev); });
    else { ctx.emit_and_notify(ev); ev.payload["_notified"] = true; }
    return ev;
}

static Shares owned_before_sale(EngineContext& ctx, const storage::OrderRecord& o) {
    const auto component = [&](const auto& rows) {
        for (const auto& c : rows) if (c.symbol == o.symbol) return c.shares;
        return Shares{};
    };
    if (o.bot_id && o.leg_type == storage::LegType::CustomEtf) {
        if (auto e = ctx.db().get_custom_etf(*o.bot_id)) return component(e->constituents);
    } else if (o.bot_id && o.leg_type != storage::LegType::Spot) {
        if (auto b = ctx.db().get_bot(*o.bot_id))
            return b->custom_etf_id ? component(b->etf_constituents) : b->total_shares;
    }
    const auto pos = ctx.db().get_manual_position(o.symbol);
    return pos ? pos->shares : Shares{};
}

FillWrite record_execution(EngineContext& ctx, storage::OrderFill fill, const storage::OrderRecord* order) {
    if (order) remember_opening_position(ctx, *order);
    if (order && order->action == core::Action::Sell) {
        fill.owned_qty = min_shares(fill.delta_qty, owned_before_sale(ctx, *order));
        fill.excess_qty = fill.delta_qty - *fill.owned_qty;
        fill.excess_cash_delta = storage::excess_net(fill);
    }
    try {
        if (!ctx.db().record_order_fill(fill)) return FillWrite::Duplicate;
        if (order && !ctx.profile().tw()) save_us_fee_settings(ctx, fill, ctx.settings());
        return FillWrite::Inserted;
    } catch (const storage::SqliteError&) {
        return FillWrite::Failed;
    }
}

Ratio cancel_fill_floor(EngineContext& ctx, const storage::OrderRecord& order) {
    const bool frac_acked = order.last_fractional_qty && order.acknowledged_fractional_qty &&
                            *order.acknowledged_fractional_qty >= *order.last_fractional_qty;
    auto floor = core::max_of(Ratio::from_units(order.filled_quantity.count()),
                              frac_acked ? Ratio{} : order.last_fractional_qty.value_or(Ratio{}));
    try {
        for (const bool exact : {true, false}) {
            const auto raw = ctx.db().get_kv((exact ? "cancel_observed_qty_e8:" : "cancel_observed_qty:") + order.id);
            if (!raw) continue;
            std::size_t end = 0;
            const auto q = std::stoll(*raw, &end);
            if (end != raw->size() || raw->find_first_not_of("0123456789") != std::string::npos) return Ratio::from_raw(std::numeric_limits<std::int64_t>::max());
            floor = core::max_of(floor, exact ? Ratio::from_raw(q) : Ratio::from_units(q));
        }
    } catch (const std::exception&) { return Ratio::from_raw(std::numeric_limits<std::int64_t>::max()); }
    return floor;
}

Shares reserved_quantity(EngineContext& ctx, const storage::OrderRecord& o) {
    if (!core::is_terminal(o.status)) return remaining(o);
    const auto observed = core::div_round_or_throw(cancel_fill_floor(ctx, o).raw(), Ratio::kScale, core::Round::Ceil);
    return max_shares(min_shares(o.quantity, Shares::of(observed)) - o.filled_quantity, Shares{});
}

void remember_observed_qty(EngineContext& ctx, const storage::OrderRecord& order, Ratio qty) {
    if (!qty.is_positive()) return;
    if (order.acknowledged_fractional_qty && qty <= *order.acknowledged_fractional_qty) return;
    ctx.db().atomic([&] {
        const auto high = core::max_of(qty, cancel_fill_floor(ctx, order));
        const auto raw = std::to_string(high.raw());
        const auto key = "cancel_observed_qty_e8:" + order.id;
        if (ctx.db().get_kv(key) == raw) return;
        ctx.db().set_kv(key, raw, ctx.now_iso());
        ctx.db().set_kv("cancel_observed_qty:" + order.id, std::to_string(high.raw() / Ratio::kScale), ctx.now_iso());
    });
}

// Called inside the same transaction as the correction/top-up. Never infer legacy provenance from an empty table.
bool materialize_legacy_execution(EngineContext& ctx, storage::OrderRecord& o) {
    if (!o.legacy_without_fills || !o.filled_quantity.is_positive()) return true;
    if (ctx.db().list_order_fills(o.id).empty()) {
        const storage::OrderFill opening{"", o.id, o.broker_order_id, o.symbol, std::string(core::to_string(o.action)),
            o.filled_quantity, o.filled_quantity, o.fill_price.value_or(Px{}), o.notional_usd, o.booked_fee_usd, o.created_at};
        const auto quantity = opening.delta_qty.count();
        const auto implied = Money::from_raw(core::checked_mul(opening.fill_price.raw(), quantity));
        if (o.cum_filled_value_usd.is_zero()) o.cum_filled_value_usd = implied;
        if (abs_money(o.cum_filled_value_usd - implied).raw() > quantity / 2 + quantity % 2 ||
            abs_money(o.cum_filled_value_usd - opening.notional_usd).raw() > 50) return false;
        if (!opening.fill_price.is_positive() || !opening.notional_usd.is_positive() || opening.fee_usd.is_negative() ||
            record_execution(ctx, opening) != FillWrite::Inserted) return false;
    }
    o.legacy_without_fills = false;
    if (!booked_fills_match(o, ctx.db().list_order_fills(o.id))) return false;
    ctx.db().save_order(o);
    return true;
}

bool outstanding_evidence(EngineContext& ctx, const storage::OrderRecord& o) {
    const bool unack_frac = o.last_fractional_qty &&
        (!o.acknowledged_fractional_qty || *o.acknowledged_fractional_qty < *o.last_fractional_qty);
    return ctx.db().get_kv("evidence_pending:" + o.id) || unack_frac || o.manual_fill_reversed || ctx.db().get_kv("price_conflict:" + o.id) ||
           ctx.db().get_kv("identity_conflict:" + o.id) || ctx.db().get_kv("unverified_cancel:" + o.id) ||
           cancel_fill_floor(ctx, o) > Ratio::from_units(o.filled_quantity.count());
}

Ratio observed_execution_quantity(const broker::BrokerTradeStatus& u) {
    try {
        if (u.deal_data_anomaly || u.deal_conflict) {
            // Only the stated cumulative quantity survives a corrupt execution vector.
            const auto whole = Ratio::from_units(u.filled_qty.count());
            const auto exact = u.exact_filled_qty.value_or(whole);
            return exact.raw() / Ratio::kScale == u.filled_qty.count() ? exact : core::min_of(whole, exact);
        }
        auto high = core::max_of(Ratio::from_units(max_shares(u.filled_qty, u.deals_qty).count()),
                                 core::max_of(u.exact_filled_qty.value_or(Ratio{}), u.priced_filled_qty));
        Ratio total;
        for (const auto& d : u.deals) {
            const auto q = d.exact_qty.is_zero() ? Ratio::from_units(d.qty.count()) : d.exact_qty;
            if (q.is_positive()) total += q;
        }
        return core::max_of(high, total);
    } catch (const std::overflow_error&) {
        // An unrepresentable report cannot release a reservation or abort the initial ledger write.
        return Ratio::from_raw(std::numeric_limits<std::int64_t>::max());
    }
}

bool complete_deal_vector(const broker::BrokerTradeStatus& u) {
    if (u.deals.empty()) return true;
    try {
        Ratio total;
        for (const auto& deal : u.deals) {
            const auto qty = deal.exact_qty.is_zero() ? Ratio::from_units(deal.qty.count()) : deal.exact_qty;
            if (!qty.is_positive() || !deal.exact_price.is_positive() ||
                qty.raw() / Ratio::kScale != deal.qty.count()) return false;
            total += qty;
        }
        if (total != Ratio::from_units(u.filled_qty.count())) return false;
        const auto cost = prefix_deals_cost(u.deals, u.filled_qty);
        return cost && u.exact_cum_gross == cost->exact_gross &&
               (!u.exact_cum_value || *u.exact_cum_value == cost->exact_cum);
    } catch (const std::exception&) {
        return false;
    }
}

bool proven_fill_price(const broker::BrokerTradeStatus& u, bool require_deals) {
    if (!u.filled_qty.is_positive() || u.unpriced_deals_present || u.avg_price_is_fallback || u.price_is_tentative ||
        u.deal_data_anomaly || u.deal_conflict || u.price_conflict || u.cancel_evidence_conflict) return false;
    const auto qty = Ratio::from_units(u.filled_qty.count());
    if (u.exact_filled_qty && *u.exact_filled_qty != qty) return false;
    if (incomplete_deal_coverage(u)) return false;
    if (!u.exact_avg_fill_price || !u.exact_avg_fill_price->is_positive()) {
        if (u.priced_filled_qty != Ratio{} || !u.deals_qty.is_positive() || u.deals_qty != u.filled_qty) return false;
        if (u.exact_cum_gross && u.exact_cum_gross->is_positive()) {
            if (u.avg_fill_price && u.avg_fill_price->is_positive()) {
                const Money implied = r2(core::notional(*u.avg_fill_price, u.filled_qty));
                const Money tol = Money::from_raw(core::checked_add(u.filled_qty.count(), Money::kScale / 100));
                if (abs_money(implied - *u.exact_cum_gross) > tol) return false;
            }
            return !u.exact_cum_value || abs_money(r2(*u.exact_cum_value) - *u.exact_cum_gross) <= Money::from_raw(100);
        }
        return false;  // An SDK deal count without a proven value cannot authenticate an average.
    }
    if (u.price_corroborated && u.raw_avg_fill_price && u.raw_avg_fill_price != u.exact_avg_fill_price) return false;
    // Allow for independent rounding of the 8-place weighted mean, cumulative value and settlement cents.
    const auto agrees = [&](Money value, std::int64_t scale) {
        if (!value.is_positive()) return false;
        const auto divisor = Ratio::kScale / scale;
        const auto implied = core::mul_div_or_throw(u.exact_avg_fill_price->raw(), u.filled_qty.count(),
                                                   divisor, core::Round::HalfEven);
        const auto observed = core::div_round_or_throw(value.raw(), Money::kScale / scale, core::Round::HalfEven);
        const auto tolerance = scale == 100 ? (1 + u.filled_qty.count() / (2 * divisor))
                                            : std::max<std::int64_t>(2, 1 + (u.filled_qty.count() + divisor - 1) / divisor);
        return (observed > implied ? observed - implied : implied - observed) <= tolerance;
    };
    if (u.exact_cum_value && !agrees(*u.exact_cum_value, Money::kScale)) return false;
    if (u.exact_cum_gross && !agrees(*u.exact_cum_gross, 100)) return false;
    // The adapter also supplies an exact order average when there are no deals.
    // That observation cannot replace a previously observed unpriced execution.
    if (require_deals && u.priced_filled_qty != qty && !(u.deals_qty == u.filled_qty && u.exact_cum_gross)) return false;
    const auto ratio_per_px = Ratio::kScale / Px::kScale;
    const auto rem = u.exact_avg_fill_price->raw() % ratio_per_px;
    const auto floor_px = Px::from_raw(u.exact_avg_fill_price->raw() / ratio_per_px);
    const auto px = Px::from_raw(core::div_round_or_throw(u.exact_avg_fill_price->raw(), ratio_per_px, core::Round::HalfEven));
    if (!px.is_positive()) return false;
    return !u.avg_fill_price || *u.avg_fill_price == px ||
           (rem != 0 && (*u.avg_fill_price == floor_px || u.avg_fill_price->raw() == floor_px.raw() + 1));
}

void normalize_fill_price(broker::BrokerTradeStatus& u, storage::OrderRecord& o, bool trusted_local) {
    if (!u.filled_qty.is_positive()) return;
    const bool incomplete = incomplete_deal_coverage(u);
    if (incomplete) o.pricing_requires_deals = true;
    if (proven_fill_price(u, o.pricing_requires_deals)) {
        if (u.priced_filled_qty == Ratio::from_units(u.filled_qty.count())) u.deals_qty = u.filled_qty;
        if (!u.avg_fill_price && u.exact_avg_fill_price) {
            u.avg_fill_price = Px::from_raw(core::div_round_or_throw(
                u.exact_avg_fill_price->raw(), Ratio::kScale / Px::kScale, core::Round::HalfEven));
        }
        return;
    }
    if ((trusted_local || (!o.pricing_requires_deals && plain_direct_avg(u))) && !incomplete && !u.avg_price_is_fallback && !u.price_is_tentative) return;
    // Do not let any of the exact-gross or prefix correction paths consume a
    // stale aggregate. Reserve only the new shares at the protective limit.
    if (o.pricing_requires_deals || u.raw_avg_fill_price || u.avg_price_is_fallback) {
        u.avg_price_is_fallback = true;
        if (o.limit_price.is_positive()) u.avg_fill_price = o.limit_price;
    }
    u.price_is_tentative = true;
    u.exact_avg_fill_price.reset();
    u.exact_cum_value.reset();
    u.exact_cum_gross.reset();
    u.deals.clear();
}
std::optional<Money> exact_direct_gross(const broker::BrokerTradeStatus& upd, Shares qty) {
    if (upd.filled_qty != qty || !qty.is_positive()) return std::nullopt;
    if (upd.exact_cum_gross && upd.exact_cum_gross->is_positive() && upd.deals_qty == qty) {
        return r2(*upd.exact_cum_gross);
    }
    // Aggregate averages have eight decimal places on both markets. Round once directly to cents.
    if (upd.exact_avg_fill_price && upd.exact_avg_fill_price->is_positive()) {
        const auto cents = core::mul_div_or_throw(upd.exact_avg_fill_price->raw(), qty.count(),
                                                    Ratio::kScale / 100, core::Round::HalfEven);
        return Money::from_raw(core::checked_mul(cents, Money::kScale / 100));
    }
    return std::nullopt;
}

bool divergent_booked_average(const storage::OrderRecord& o, const broker::BrokerTradeStatus& u) {
    if (!o.fill_price) return false;
    const auto differs = [&](const std::optional<Ratio>& price) {
        if (!price || !price->is_positive()) return false;
        const auto raw = core::div_round_or_throw(price->raw(), Ratio::kScale / Px::kScale, core::Round::HalfEven);
        return Px::from_raw(raw) != o.fill_price;
    };
    return differs(u.raw_avg_fill_price) || differs(u.exact_avg_fill_price) ||
           (u.avg_fill_price && u.avg_fill_price->is_positive() && u.avg_fill_price != o.fill_price);
}

bool conflicting_booked_price(const storage::OrderRecord& o, const broker::BrokerTradeStatus& u) {
    if (!o.filled_quantity.is_positive() || o.filled_quantity != u.filled_qty ||
        u.unpriced_deals_present || u.deal_data_anomaly || u.avg_price_is_fallback || u.price_is_tentative) return false;
    if (divergent_booked_average(o, u)) return true;
    const auto gross = exact_direct_gross(u, o.filled_quantity);
    if (gross && *gross != o.notional_usd) return true;
    if (!u.exact_avg_fill_price && !u.exact_cum_value) return false;
    return exact_cum_value(u, o.fill_price.value_or(Px{}), o.filled_quantity, true) != o.cum_filled_value_usd;
}

}  // namespace gt::engine
