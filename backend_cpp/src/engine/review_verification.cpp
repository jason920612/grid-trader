#include "engine/review_resolution.hpp"
#include "engine/working_evidence.hpp"

#include "core/crypto.hpp"
#include "core/text.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_updates.hpp"
#include "engine/tentative_price.hpp"
#include "engine/unknown_orders.hpp"

namespace gt::engine {

std::string review_request_digest(const ReviewRequest& req) {
    // Normalized fixed-point values distinguish omitted fields from an explicit zero.
    Json canonical{{"action", static_cast<int>(req.action)}, {"target", req.order_id},
                   {"fill_price", req.fill_price ? Json(req.fill_price->raw()) : Json(nullptr)},
                   {"filled_quantity", req.filled_quantity ? Json(req.filled_quantity->count()) : Json(nullptr)},
                   {"fee", req.fee ? Json(req.fee->raw()) : Json(nullptr)},
                   {"broker_order_id", std::string(core::text::py_strip(req.broker_order_id))},
                   {"fee_only", req.fee_only}, {"note", req.note}};
    const auto bytes = canonical.dump();
    const auto hash = core::crypto::sha256(core::crypto::bytes_of(bytes));
    return core::crypto::hex_encode(core::crypto::ByteView(hash.data(), hash.size()));
}

Json review_revision(const storage::OrderRecord& row) {
    Json revision{{"order_id", row.id}, {"updated_at", row.updated_at.value_or("")},
                {"status", std::string(core::to_string(row.status))}, {"filled_qty", row.filled_quantity.count()},
                {"gross", row.notional_usd.raw()}, {"fee", row.booked_fee_usd.raw()},
                {"cumulative", row.cum_filled_value_usd.raw()}, {"fee_verified", row.fee_manually_verified},
                {"tentative", row.tentative_fill_price}, {"reversed", row.manual_fill_reversed}};
    if (row.manually_filled && row.manual_fill_snapshot_json) {
        const auto hash = core::crypto::sha256(core::crypto::bytes_of(*row.manual_fill_snapshot_json));
        revision["snapshot"] = core::crypto::hex_encode(core::crypto::ByteView(hash.data(), hash.size()));
    }
    return revision;
}

namespace {

bool only_fractional_identity_conflict(EngineContext& ctx, const storage::OrderRecord& o) {
    const auto raw = ctx.db().get_kv("identity_conflict:" + o.id);
    if (!raw) return false;
    const auto j = Json::parse(*raw, nullptr, false);
    return j.is_object() && j.value("lookup_conflict", false) && j.value("fractional_fill", false) &&
           !j.value("deal_conflict", false) && j.value("broker_order_id", std::string()) == o.broker_order_id;
}

}  // namespace

// A broker fill commits independently of a stale or invalid operator form.
std::string verify_review_at_broker(EngineContext& ctx, const storage::OrderRecord& o, const ReviewRequest& req) {
    using Reason = broker::OrderLookupReason;
    const bool cancel = req.action == ReviewAction::MarkCancelled;
    const auto floor = cancel_fill_floor(ctx, o);
    const auto integer_floor = Ratio::from_units(floor.raw() / Ratio::kScale);
    const auto pending = ctx.db().get_kv("evidence_pending:" + o.id);
    const bool id_conflict = ctx.db().get_kv("identity_conflict:" + o.id).has_value() && !only_fractional_identity_conflict(ctx, o);
    const bool unacked_frac = o.last_fractional_qty && (!o.acknowledged_fractional_qty ||
                                                        *o.last_fractional_qty > *o.acknowledged_fractional_qty);
    const bool floor_above_booked = floor > Ratio::from_units(o.filled_quantity.count());
    const bool int_above_booked = integer_floor > Ratio::from_units(o.filled_quantity.count());
    const bool unresolved = pending.has_value() || id_conflict || ctx.db().get_kv("unverified_cancel:" + o.id).has_value() ||
                            (cancel ? (int_above_booked || (!unacked_frac && floor_above_booked))
                                    : (int_above_booked &&
                                       (!req.filled_quantity || Ratio::from_units(req.filled_quantity->count()) < integer_floor)));
    const auto refuse_conflict = [] {
        throw EngineError("券商紀錄與委託不符，或仍有身分、成交明細或碎股衝突。未結案，仍保留圈存。"
                          "系統不會自動忽略差異，請至券商核對交易日、單號和成交明細後再處理。");
    };
    if (ctx.profile().paper) {
        if (cancel && unresolved) refuse_conflict();
        return {};
    }
    const std::string input_id(core::text::py_strip(req.broker_order_id));
    const std::string id = o.broker_order_id.empty() && !cancel ? input_id : o.broker_order_id;
    broker::OrderLookupResult lookup;
    const bool local_only = id.empty() || id.rfind("MANUAL-", 0) == 0 || id.rfind("REJ-", 0) == 0;
    if (!local_only) {
        broker::IBroker::CancelTargetHint hint;
        hint.symbol = o.symbol;
        hint.action = std::string(core::to_shioaji_string(o.action));
        hint.quantity = o.quantity.count();
        hint.order_date = o.effective_et_date.value_or(o.submitted_et_date.value_or(""));
        if (o.submitted_et_date && *o.submitted_et_date != hint.order_date) hint.alt_order_date = *o.submitted_et_date;
        try {
            lookup = ctx.broker().lookup_order_status_with_hint(id, hint);
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Warn, "review_lookup_failed", {{"order_id", o.id}, {"error", std::string(e.what())}});
            throw EngineError("券商查詢異常，尚未結案或解除圈存。請重新查詢，並向券商核對成交紀錄。");
        }
    }
    const auto& live = lookup.trade;
    // Retain newly observed conflicts, so losing connectivity on a retry cannot unlock a closeout.
    const auto remember_conflict = [&] {
        const auto key = "identity_conflict:" + o.id;
        if (!ctx.db().get_kv(key)) {
            Json evidence{{"broker_order_id", id}, {"lookup_conflict", true}};
            if (live) {
                evidence["filled_qty"] = live->filled_qty.count();
                evidence["exact_qty_raw"] = live->exact_filled_qty.value_or(Ratio{}).raw();
                evidence["fractional_fill"] = live->has_fractional_fill;
                evidence["deal_conflict"] = live->deal_conflict;
            }
            ctx.db().set_kv(key, evidence.dump(), ctx.now_iso());
            ctx.touch();
        }
        refuse_conflict();
    };
    if (live && live->broker_order_id == id && broker_trade_affirmatively_owns_order(ctx, o, *live)) {
        if (!live->deal_data_anomaly && !live->deal_conflict)
            remember_observed_qty(ctx, o, live->exact_filled_qty.value_or(Ratio::from_units(live->filled_qty.count())));
        if (live->price_conflict || live->cancel_evidence_conflict) {
            CaptureDeltas rec;
            rec.target_order_id = o.id;
            (void)process_single_order_update(ctx, *live, std::nullopt, &rec);
        }
    }
    if (live && (live->identity_conflict || live->deal_conflict || live->cancel_evidence_conflict || live->price_conflict))
        remember_conflict();
    switch (lookup.reason) {
        case Reason::HintMismatch:
        case Reason::IdentityConflict: remember_conflict(); break;
        case Reason::NotFoundOnline:
        case Reason::OfflineUnavailable: {
            if (unresolved || live) refuse_conflict();
            const std::string why = local_only ? "沒有可查詢的券商單號" :
                (lookup.reason == Reason::NotFoundOnline ? "券商連線正常，但查無此委託" : "暫時無法連線查詢券商");
            return why + "。本次為離線人工覆寫，僅更新本機帳本，未向券商撤單。請立即核對券商掛單、成交及餘額。";
        }
        case Reason::Found: break;
    }
    if (!live || live->broker_order_id != id || !broker_trade_affirmatively_owns_order(ctx, o, *live)) remember_conflict();
    const bool working = is_affirmatively_working_trade(*live);
    const bool increased = live->filled_qty > o.filled_quantity;
    if (live->exact_filled_qty.value_or(Ratio::from_units(live->filled_qty.count())) < integer_floor ||
        !valid_execution_evidence(ctx, o, *live)) remember_conflict();
    if (cancel && !live->filled_qty.is_positive() && !live->has_fractional_fill &&
        (live->filled_qty != Shares{} || live->unpriced_deals_present || !live->deals.empty() ||
         observed_execution_quantity(*live).is_positive() || !live->exact_cum_gross.value_or(Money{}).is_zero() ||
         !live->exact_cum_value.value_or(Money{}).is_zero() || !ctx.db().list_order_fills(o.id).empty())) remember_conflict();
    if (live->has_fractional_fill) {
        if (working || live->unverified_cancel || !broker::is_terminal(live->status)) {
            throw EngineError("券商仍有掛單或尚未確認撤單，剩餘股數仍圈存。系統會繼續對帳，請按「重新查詢並撤單」或至券商確認。");
        }
        if (!input_id.empty() && input_id != id) refuse_conflict();
        const Ratio exact = live->exact_filled_qty.value_or(Ratio::from_units(live->filled_qty.count()));
        if (cancel) {
            if (live->filled_qty > o.filled_quantity) {
                throw EngineError("券商尚有整數成交 " + std::to_string(live->filled_qty.count()) + " 股（含碎股共 " +
                                  fmt_g(exact) + " 股）未入帳，請改選「補登成交」確認股數與均價後結案。");
            }
            if (live->status == broker::TradeStatus::Filled && live->filled_qty >= o.quantity) {
                throw EngineError("券商回報已全數成交，本次人工操作未套用，請重新整理並核對券商成交紀錄。");
            }
            if (unresolved) refuse_conflict();
            return {};
        }
        const Shares ceil_q = min_shares(
            o.quantity, Shares::of(core::div_round_or_throw(exact.raw(), Ratio::kScale, core::Round::Ceil)));
        const Shares req_q = req.filled_quantity.value_or(o.quantity);
        const Shares min_ok = max_shares(live->filled_qty, o.filled_quantity);
        if (req_q < min_ok || (req_q != live->filled_qty && req_q != ceil_q)) {
            throw EngineError("碎股委託人工入帳股數必須為券商整數成交股數 " + std::to_string(live->filled_qty.count()) +
                              " 股或進位整數 " + std::to_string(ceil_q.count()) + " 股，請核對後再試。");
        }
        if (unresolved) refuse_conflict();
        return {};
    }
    const auto gross = exact_direct_gross(*live, live->filled_qty);
    const bool official = proven_fill_price(*live, o.pricing_requires_deals) ||
        (ctx.profile().paper && !live->price_is_tentative && !live->avg_price_is_fallback &&
         !live->unpriced_deals_present && live->avg_fill_price.value_or(Px{}).is_positive());
    const bool price_sync = !increased && live->filled_qty.is_positive() && official &&
        (o.tentative_fill_price || conflicting_booked_price(o, *live) ||
         (gross && *gross != o.notional_usd));
    if (increased || price_sync) {
        if (o.broker_order_id.empty()) {
            if (has_conflicting_broker_id_owner(ctx, id, o.id, o.effective_et_date.value_or(o.submitted_et_date.value_or(""))))
                refuse_conflict();
            auto bound = o;
            bound.broker_order_id = id;
            ctx.db().save_order(bound);
        }
        CaptureDeltas rec;
        rec.target_order_id = o.id;
        auto evidence = *live;
        if (gross && !evidence.avg_fill_price.value_or(Px{}).is_positive())
            evidence.avg_fill_price = per_share_4dp(evidence.exact_cum_value.value_or(*gross), evidence.filled_qty.count());
        (void)process_single_order_update(ctx, evidence, std::nullopt, &rec);
        const auto fresh = ctx.db().get_order_by_id(o.id);
        if (!fresh || fresh->filled_quantity != live->filled_qty || (price_sync && fresh->tentative_fill_price))
            throw EngineError("券商有新增成交，但無法安全入帳。已保留圈存，請核對成交價、股數和費用後再處理。");
    }
    const std::string synced = price_sync ? "已依券商明細更新成交價。" : increased ? "已依券商紀錄同步累計成交 " + fmt_qty(live->filled_qty) + " 股。" : "";
    if (working || live->unverified_cancel || !broker::is_terminal(live->status))
        throw EngineError(synced + "券商仍有掛單或尚未確認撤單，剩餘股數仍圈存。系統會繼續對帳，請按「重新查詢並撤單」或至券商確認。");
    if (increased || price_sync || live->filled_qty < o.filled_quantity ||
        (cancel && live->status == broker::TradeStatus::Filled) ||
        (!cancel && req.filled_quantity.value_or(o.quantity) != live->filled_qty))
        throw EngineError(synced + "本次人工操作未套用，已入帳成交不會自動沖銷。請重新整理並核對券商成交紀錄。");
    if ((cancel && unresolved) || (!input_id.empty() && input_id != id)) refuse_conflict();
    return {};
}

}  // namespace gt::engine
