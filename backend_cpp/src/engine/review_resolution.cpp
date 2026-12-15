// GridTrader route C - M4-A operator review resolution (see review_resolution.hpp).
#include "engine/review_resolution.hpp"

#include "core/text.hpp"
#include "engine/bot_legs.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_updates.hpp"
#include "engine/unknown_orders.hpp"
#include "storage/codec_etf.hpp"
#include "storage/codec_order.hpp"
#include "storage/idempotency.hpp"

namespace gt::engine {
namespace {

using core::OrderStatus;

Px pct_px(Px p, std::int64_t pct) { return Px::from_raw(core::mul_div_or_throw(p.raw(), pct, 100, core::Round::HalfEven)); }

Json ratio_num(const std::optional<Ratio>& r) { return r ? storage::codec::raw_to_json(r->raw(), Ratio::kDecimals) : Json(nullptr); }

// Python pre_order_snap / post_order_snap (the cumulative fields a reversal restores / compares).
Json order_snapshot(const storage::OrderRecord& o, bool full) {
    Json j = Json::object();
    j["filled_quantity"] = o.filled_quantity.count();
    j["cum_filled_value_usd"] = money_json(o.cum_filled_value_usd);
    j["booked_fee_usd"] = money_json(o.booked_fee_usd);
    j["booked_realized_profit_usd"] = money_json(o.booked_realized_profit_usd);
    j["booked_skimmed_profit_usd"] = money_json(o.booked_skimmed_profit_usd);
    if (!full) return j;
    j["fill_price"] = o.fill_price ? px_json(*o.fill_price) : Json(nullptr);
    j["notional_usd"] = money_json(o.notional_usd);
    j["fee_usd"] = money_json(o.fee_usd);
    j["status"] = std::string(core::to_string(o.status));
    j["last_fractional_qty"] = ratio_num(o.last_fractional_qty);
    j["acknowledged_fractional_qty"] = ratio_num(o.acknowledged_fractional_qty);
    return j;
}

Json remember(EngineContext& ctx, const std::string& key, Json result) {
    if (!key.empty()) {
        Json payload = Json::object();
        payload["kind"] = "resolve_review";
        payload["result"] = result;
        storage::save_idempotency_result(ctx.db(), key, payload, ctx.now_iso());
    }
    return result;
}

void check_fill_sanity(EngineContext& ctx, const storage::OrderRecord& o, Px fp, Shares qty, const std::optional<Money>& fee) {
    const std::string cur(ctx.profile().cur());
    const Px tick4 = Px::from_raw(1);
    if (o.order_type == storage::OrderKind::Lmt && o.limit_price.is_positive()) {
        const Px lmt = o.limit_price;
        if (o.action == core::Action::Buy) {
            if (fp > lmt + tick4) {
                throw EngineError("限價買單成交均價 (" + cur + fmt2(fp) + ") 不得高於原委託限價 (" + cur + fmt2(lmt) + ")，請檢查是否輸入錯誤");
            }
            if (fp < pct_px(lmt, 50)) {
                throw EngineError("補登成交均價 (" + cur + fmt2(fp) + ") 低於原限價 (" + cur + fmt2(lmt) + ") 逾 50%，疑似小數點輸入錯誤，已拒絕");
            }
        } else {
            if (fp < lmt - tick4) {
                throw EngineError("限價賣單成交均價 (" + cur + fmt2(fp) + ") 不得低於原委託限價 (" + cur + fmt2(lmt) + ")，請檢查是否輸入錯誤");
            }
            if (fp > pct_px(lmt, 150)) {
                throw EngineError("補登成交均價 (" + cur + fmt2(fp) + ") 高於原限價 (" + cur + fmt2(lmt) + ") 逾 50%，疑似小數點輸入錯誤，已拒絕");
            }
        }
    } else {
        Px ref = o.limit_price;
        if (!ref.is_positive()) {
            try {
                ref = ctx.broker().get_quote(o.symbol).price;
            } catch (const std::exception&) {
                ref = Px{};
            }
        }
        if (ref.is_positive() && (fp < pct_px(ref, 50) || fp > pct_px(ref, 150))) {
            throw EngineError("市價補登成交均價 (" + cur + fmt2(fp) + ") 偏離參考價 (" + cur + fmt2(ref) + ") 逾 50%，請核對後再試");
        }
    }
    if (fee) {
        if (fee->is_negative()) throw EngineError("手續費必須為有限且大於等於 0 的數字");
        const Money max_sane = max_money(mul_frac_2dp(core::notional(fp, qty), 10, 100), Money::from_units(50));
        if (*fee > max_sane) {
            throw EngineError("手續費 (" + cur + fmt2(*fee) + ") 明顯過高（上限 " + cur + fmt2(max_sane) + "），請核對輸入");
        }
    }
}

}  // namespace

Json resolve_review_order(EngineContext& ctx, const ReviewRequest& req) {
    const std::string key(core::text::py_strip(req.idempotency_key));
    if (!key.empty()) {
        if (auto cached = storage::get_idempotency_result(ctx.db(), key);
            cached && cached->value("kind", "") == "resolve_review" && (*cached)["result"].is_object()) {
            Json r = (*cached)["result"];
            r["idempotent_replay"] = true;
            return r;
        }
    }
    auto order = ctx.db().get_order_by_id(req.order_id);
    if (!order) order = ctx.db().get_order_by_broker_id(req.order_id);
    if (!order) throw EngineError("找不到該筆委託單");
    const OrderStatus st = order->status;
    if (st != OrderStatus::NeedsReview && st != OrderStatus::Unknown && st != OrderStatus::PendingSubmit && st != OrderStatus::CancelPending) {
        throw EngineError("委託單狀態為「" + core::text::order_status_zh(core::to_string(st)) + "」，無需人工結案");
    }
    const bool had_empty_id = std::string(core::text::py_strip(order->broker_order_id)).empty();
    const std::string suffix = req.note.empty() ? "" : "：" + req.note;
    switch (req.action) {
        case ReviewAction::MarkCancelled: {
            Json result;
            ctx.db().atomic([&] {
                if (order->last_fractional_qty) {
                    order->acknowledged_fractional_qty = core::max_of(order->acknowledged_fractional_qty.value_or(Ratio{}), *order->last_fractional_qty);
                }
                set_status(*order, OrderStatus::Cancelled);
                order->user_cancel_requested = true;  // M4-Fix-1 P1-7: an operator close-out ends the intent (never re-queued)
                order->updated_at = ctx.now_iso();
                order->note += " | 人工核對結案(未成交)" + suffix;
                ctx.db().save_order(*order);
                revert_bot_leg_after_cancel(ctx, *order);
                if (had_empty_id) record_manual_unknown_freeze_key(ctx, *order);
                result = Json::object();
                result["ok"] = true;
                result["order"] = order_json(*order);
                remember(ctx, key, result);
            });
            ctx.touch();
            (void)reconcile_unknown_comps(ctx);
            ctx.emit(make_event("order_resolved", order_json(*order)));
            return result;
        }
        case ReviewAction::MarkFilled: {
            if (!req.fill_price || !req.fill_price->is_positive()) throw EngineError("人工補登成交必須填入大於 0 的有效成交均價");
            const Px fp = *req.fill_price;
            const Shares qty = req.filled_quantity.value_or(order->quantity);
            if (qty <= order->filled_quantity || qty > order->quantity) {
                throw EngineError("人工補登累計成交股數必須介於 " + std::to_string(order->filled_quantity.count() + 1) + " 與 " +
                                  std::to_string(order->quantity.count()) + " 之間");
            }
            check_fill_sanity(ctx, *order, fp, qty, req.fee);
            const std::string bid(core::text::py_strip(req.broker_order_id));
            if (!bid.empty()) {
                if (auto owner = ctx.db().get_order_by_broker_id(bid); owner && owner->id != order->id) {
                    throw EngineError("券商委託單號 " + bid + " 已被另一筆委託 (" + owner->id + ") 使用，禁止重複綁定");
                }
                order->broker_order_id = bid;
                ctx.db().save_order(*order);
            } else if (had_empty_id) {
                order->broker_order_id = "MANUAL-" + order->id;
                ctx.db().save_order(*order);
            }
            if (had_empty_id) record_manual_unknown_freeze_key(ctx, *order);
            // P1-1 / P1-2 / P1-3: the EXACT pre-fill owner state (the reversal restores it; reverse_fill.cpp)
            const bool is_etf = order->leg_type == storage::LegType::CustomEtf && order->bot_id;
            const bool is_bot = order->bot_id && order->leg_type != storage::LegType::Spot && !is_etf;
            const auto pre_etf = is_etf ? ctx.db().get_custom_etf(*order->bot_id) : std::nullopt;
            const auto pre_bot = is_bot ? ctx.db().get_bot(*order->bot_id) : std::nullopt;
            const auto pre_pos = (is_bot || is_etf) ? std::nullopt : ctx.db().get_manual_position(order->symbol);
            const storage::OrderRecord pre = *order;
            broker::BrokerTradeStatus upd;
            upd.broker_order_id = order->broker_order_id;
            upd.symbol = order->symbol;
            upd.action = order->action;
            upd.status = qty >= order->quantity ? broker::TradeStatus::Filled : broker::TradeStatus::Cancelled;
            upd.order_qty = order->quantity;
            upd.filled_qty = qty;
            upd.avg_fill_price = fp;
            upd.limit_price = order->limit_price;
            upd.deals_qty = qty;
            upd.message = "人工核對補登成交" + suffix;
            CaptureDeltas cap;
            const auto ev = process_single_order_update(ctx, upd, req.fee, &cap);
            auto fresh = ctx.db().get_order_by_id(order->id).value_or(*order);
            if (fresh.filled_quantity <= pre.filled_quantity) throw EngineError("人工補登入帳失敗：未產生新的成交增量，請檢查委託單狀態");
            if (is_etf && (!cap.post_etf_json || cap.post_etf_json->is_null())) {
                const auto e = ctx.db().get_custom_etf(*order->bot_id);
                cap.post_etf_json = e ? storage::codec::encode_custom_etf(*e) : Json(nullptr);
            }
            if (is_bot && (!cap.post_bot_json || cap.post_bot_json->is_null())) {
                const auto b = ctx.db().get_bot(*order->bot_id);
                cap.post_bot_json = b ? bot_json(*b) : Json(nullptr);
            }
            if (!is_bot && !is_etf && !cap.post_manual_pos_json) {
                const auto p = ctx.db().get_manual_position(order->symbol);
                cap.post_manual_pos_json = p ? storage::codec::encode_manual_position(*p) : Json(nullptr);
            }
            Json snap = Json::object();  // Python snapshot v3, key order and json.dumps layout kept
            snap["version"] = 3;
            snap["marked_at"] = ctx.now_iso();
            snap["manual_fill_price"] = px_json(fp);
            snap["pre_order"] = order_snapshot(pre, true);
            if (pre.tentative_fill_price) snap["pre_tentative_fill_price"] = true;
            snap["post_order"] = order_snapshot(fresh, false);
            snap["delta_qty"] = (fresh.filled_quantity - pre.filled_quantity).count();
            snap["delta_gross_usd"] = money_json(r2(fresh.cum_filled_value_usd - pre.cum_filled_value_usd));
            snap["delta_fee_usd"] = money_json(r2(fresh.booked_fee_usd - pre.booked_fee_usd));
            snap["delta_realized_profit_usd"] = money_json(r2(fresh.booked_realized_profit_usd - pre.booked_realized_profit_usd));
            snap["delta_skimmed_profit_usd"] = money_json(r2(fresh.booked_skimmed_profit_usd - pre.booked_skimmed_profit_usd));
            snap["delta_broker_cash_usd"] = money_json(cap.broker_cash);
            snap["delta_skimmed_pool_usd"] = money_json(cap.skimmed_pool);
            snap["delta_manual_realized_pnl_usd"] = money_json(cap.manual_realized_pnl);
            snap["pre_etf_json"] = pre_etf ? storage::codec::encode_custom_etf(*pre_etf) : Json(nullptr);
            snap["post_etf_json"] = cap.post_etf_json.value_or(Json(nullptr));
            snap["pre_bot_json"] = pre_bot ? bot_json(*pre_bot) : Json(nullptr);
            snap["post_bot_json"] = cap.post_bot_json.value_or(Json(nullptr));
            snap["pre_manual_pos_json"] = pre_pos ? storage::codec::encode_manual_position(*pre_pos) : Json(nullptr);
            snap["post_manual_pos_json"] = cap.post_manual_pos_json.value_or(Json(nullptr));
            snap["pre_manual_avg_cost"] = px_json(pre_pos ? pre_pos->avg_cost : Px{});
            fresh.manually_filled = true;
            fresh.manual_fill_reversed = false;
            if (pre.last_fractional_qty || pre.acknowledged_fractional_qty) {
                fresh.acknowledged_fractional_qty = core::max_of(pre.acknowledged_fractional_qty.value_or(Ratio{}),
                                                                 pre.last_fractional_qty.value_or(Ratio{}));
                fresh.last_fractional_qty = pre.last_fractional_qty;
            }
            fresh.manual_fill_snapshot_json = storage::codec::python_json_dumps(snap);
            Json result = Json::object();
            ctx.db().atomic([&] {
                ctx.db().save_order(fresh);
                result["ok"] = true;
                result["order"] = order_json(fresh);
                result["event"] = ev ? ev->payload : Json();
                remember(ctx, key, result);
            });
            ctx.touch();
            (void)reconcile_unknown_comps(ctx);
            ctx.emit(make_event("order_resolved", order_json(fresh)));
            return result;
        }
        case ReviewAction::RetryCancel: {
            if (had_empty_id) throw EngineError("此委託尚無券商單號，無法向券商撤單；請改以人工核對結案或綁定券商單號");
            // V-P1-03: operator-initiated cancel retry ends the intent permanently (never auto-rolled on closeout).
            if (!order->user_cancel_requested) {
                order->user_cancel_requested = true;
                order->updated_at = ctx.now_iso();
                ctx.db().save_order(*order);
            }
            CancelResult c = request_cancel_order(ctx, order->id, "人工核對：重新送出撤單" + suffix);
            ctx.notify(c.events);
            const auto fresh = ctx.db().get_order_by_id(order->id).value_or(*order);
            Json result = Json::object();
            result["ok"] = !c.failed;
            result["order"] = order_json(fresh);
            result["cancelled_confirmed"] = c.confirmed;
            result["cancel_pending"] = c.pending;
            result["cancel_failed"] = c.failed;
            return remember(ctx, key, result);
        }
        case ReviewAction::AdoptBrokerOrder: {
            const std::string bid(core::text::py_strip(req.broker_order_id));
            if (bid.empty()) throw EngineError("請提供券商委託單號");
            if (!had_empty_id && order->broker_order_id != bid) throw EngineError("此委託已綁定其他券商單號，禁止覆寫");
            if (auto owner = ctx.db().get_order_by_broker_id(bid); owner && owner->id != order->id) {
                throw EngineError("券商委託單號 " + bid + " 已被另一筆委託 (" + owner->id + ") 使用，禁止重複綁定");
            }
            std::optional<broker::BrokerTradeStatus> live;
            try {
                live = ctx.broker().get_order_status(bid);
            } catch (const std::exception&) {
                live.reset();
            }
            if (!live) throw EngineError("券商查無委託單號 " + bid + "，請確認後再綁定");
            if (live->symbol != order->symbol || live->action != order->action || live->order_qty != order->quantity) {
                throw EngineError("券商委託 " + bid + " 的標的／方向／股數與本筆委託不符，禁止綁定");
            }
            ctx.db().atomic([&] {
                order->broker_order_id = bid;
                set_status(*order, OrderStatus::Submitted);
                order->updated_at = ctx.now_iso();
                order->note += " | 人工核對綁定券商單號 " + bid + suffix;
                ctx.db().save_order(*order);
                set_bot_leg_status(ctx, *order, LegStatus::Submitted, bid);
                if (had_empty_id) record_manual_unknown_freeze_key(ctx, *order);
            });
            ctx.touch();
            const auto ev = process_single_order_update(ctx, *live);
            (void)reconcile_unknown_comps(ctx);
            const auto fresh = ctx.db().get_order_by_id(order->id).value_or(*order);
            Json result = Json::object();
            result["ok"] = true;
            result["order"] = order_json(fresh);
            result["event"] = ev ? ev->payload : Json();
            ctx.emit(make_event("order_resolved", order_json(fresh)));
            return remember(ctx, key, result);
        }
    }
    throw EngineError("僅支援 mark_cancelled / mark_filled / retry_cancel / adopt_broker_order");
}

}  // namespace gt::engine
