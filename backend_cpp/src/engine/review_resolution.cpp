// GridTrader route C - M4-A operator review resolution (see review_resolution.hpp).
#include "engine/downstream_snapshot.hpp"
#include "storage/owner_ledger.hpp"
#include "engine/review_resolution.hpp"
#include "engine/reverse_snapshot.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/bot_legs.hpp"
#include "engine/close_out.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_updates.hpp"
#include "engine/working_evidence.hpp"
#include "engine/tentative_price.hpp"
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
Json execution_snapshot(const storage::OrderFill& f) {
    return Json{{"id", f.id}, {"order_id", f.order_id}, {"broker_order_id", f.broker_order_id},
                {"symbol", f.symbol}, {"action", f.action}, {"delta_qty", f.delta_qty.count()},
                {"cum_filled_qty", f.cum_filled_qty.count()}, {"fill_price", px_json(f.fill_price)},
                {"notional_usd", money_json(f.notional_usd)}, {"fee_usd", money_json(f.fee_usd)},
                {"owned_qty", f.owned_qty ? Json(f.owned_qty->count()) : Json(nullptr)},
                {"excess_qty", f.excess_qty.count()}, {"excess_cash_delta", money_json(f.excess_cash_delta)},
                {"created_at", f.created_at}, {"deal_seq", f.deal_seq ? Json(*f.deal_seq) : Json(nullptr)}};
}

Json order_snapshot(const storage::OrderRecord& o, bool full) {
    Json j = Json::object();
    j["filled_quantity"] = o.filled_quantity.count();
    j["cum_filled_value_usd"] = money_json(o.cum_filled_value_usd);
    j["booked_fee_usd"] = money_json(o.booked_fee_usd);
    j["booked_realized_profit_usd"] = money_json(o.booked_realized_profit_usd);
    j["booked_skimmed_profit_usd"] = money_json(o.booked_skimmed_profit_usd);
    // An unfilled buy may still carry the reservation estimate in notional_usd.
    j["booked_notional_usd"] = money_json(o.filled_quantity.is_positive() ? r2(o.notional_usd) : Money{});
    j["tentative_fill_price"] = o.tentative_fill_price;
    if (!full) return j;
    if (o.pricing_requires_deals) j["pricing_requires_deals"] = true;
    if (!o.review_kind.empty()) j["review_kind"] = o.review_kind;
    j["fee_manually_verified"] = o.fee_manually_verified;
    j["fill_price"] = o.fill_price ? px_json(*o.fill_price) : Json(nullptr);
    j["notional_usd"] = money_json(o.notional_usd);
    j["fee_usd"] = money_json(o.fee_usd);
    j["status"] = std::string(core::to_string(o.status));
    j["last_fractional_qty"] = ratio_num(o.last_fractional_qty);
    j["acknowledged_fractional_qty"] = ratio_num(o.acknowledged_fractional_qty);
    return j;
}

Money booked_delta(const storage::OrderRecord& pre, const storage::OrderRecord& post) {
    return r2(post.notional_usd) - (pre.filled_quantity.is_positive() ? r2(pre.notional_usd) : Money{});
}

Json affected_sells(EngineContext& ctx, const CorrectionCapture& capture) {
    std::map<std::string, Json> merged;
    for (const auto& [id, pre_r, pre_s, post_r, post_s] : capture.affected_sell_orders) {
        auto& row = merged[id];
        if (row.is_null()) row = Json{{"id", id}, {"pre_realized", money_json(pre_r)}, {"pre_skimmed", money_json(pre_s)}};
        row["post_realized"] = money_json(post_r);
        row["post_skimmed"] = money_json(post_s);
    }
    Json rows = Json::array();
    for (auto& [id, row] : merged) {
        const auto sale = ctx.db().get_order_by_id(id);
        if (!sale || sale->action != core::Action::Sell) throw EngineError("關聯賣出委託已變動，未更動帳款。");
        row["post_state"] = related_order_snapshot(ctx, *sale);
        rows.push_back(std::move(row));
    }
    return rows;
}

void acknowledge_fractional_closeout(EngineContext& ctx, storage::OrderRecord& fresh, const storage::OrderRecord& pre,
                                     Ratio pre_floor) {
    if (pre.last_fractional_qty || pre.acknowledged_fractional_qty) {
        fresh.acknowledged_fractional_qty = core::max_of(
            pre.acknowledged_fractional_qty.value_or(Ratio{}),
            core::max_of(pre.last_fractional_qty.value_or(Ratio{}), pre_floor));
        fresh.last_fractional_qty = pre.last_fractional_qty;
    }
    if (fresh.filled_quantity >= Shares::of(pre_floor.raw() / Ratio::kScale) &&
        (fresh.last_fractional_qty || fresh.acknowledged_fractional_qty)) {
        ctx.db().delete_kv("cancel_observed_qty:" + fresh.id);
        ctx.db().delete_kv("cancel_observed_qty_e8:" + fresh.id);
    }
}

void check_fill_sanity(EngineContext& ctx, const storage::OrderRecord& o, Px fp, Shares qty, const std::optional<Money>& fee,
                       bool fee_only = false) {
    const std::string cur(ctx.profile().cur());
    if (!fee_only) {
        if (o.order_type == storage::OrderKind::Lmt && o.limit_price.is_positive()) {
            const Px lmt = o.limit_price;
            if (o.action == core::Action::Buy) {
                if (fp > lmt) {
                    throw EngineError("限價買單成交均價 (" + cur + fmt2(fp) + ") 不得高於原委託限價 (" + cur + fmt2(lmt) + ")，請檢查是否輸入錯誤");
                }
                if (fp < pct_px(lmt, 50)) {
                    throw EngineError("補登成交均價 (" + cur + fmt2(fp) + ") 低於原限價 (" + cur + fmt2(lmt) + ") 逾 50%，疑似小數點輸入錯誤，已拒絕");
                }
            } else {
                if (fp < lmt) {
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
    auto order = ctx.db().get_order_by_id(req.order_id);
    if (!order) {
        const auto by_bid = ctx.db().list_orders_by_broker_id(req.order_id);
        if (by_bid.size() == 1U) order = by_bid.front();
        else if (by_bid.size() > 1U) {
            throw EngineError("券商單號「" + req.order_id + "」對應多筆跨日委託，為避免誤結案其他委託，請改以本機委託編號操作");
        }
    }
    if (!order) throw EngineError("找不到該筆委託單");
    const auto digest = review_request_digest(req);
    const auto target_revision = review_revision(*order);
    const auto remember = [&](Json result) {
        if (!key.empty()) ctx.db().atomic([&] {
            const auto current = ctx.db().get_order_by_id(order->id).value();
            Json payload{{"kind", "resolve_review"}, {"order_id", order->id}, {"request_sha256", digest},
                         {"target_revision", target_revision}, {"result_revision", review_revision(current)},
                         {"result", result}};
            storage::save_idempotency_result(ctx.db(), key, payload, ctx.now_iso());
            ctx.db().set_kv("review_idem_key:" + order->id, key, ctx.now_iso());
        });
        return result;
    };
    if (!key.empty()) {
        if (auto cached = storage::get_idempotency_result(ctx.db(), key)) {
            if (cached->contains("status") && cached->at("status") == "reversed") throw ConflictError(kReversedReview);
            if (cached->value("kind", "") != "resolve_review" || !cached->contains("result") ||
                !cached->at("result").is_object() || !cached->at("result").contains("order") ||
                cached->at("result").at("order").value("id", "") != order->id)
                throw ConflictError("此操作識別碼已用於其他委託，未變更本機帳務。請重新整理後再核對。");
            if (cached->value("request_sha256", "") != digest || !cached->contains("target_revision") ||
                !cached->contains("result_revision") || cached->at("result_revision") != target_revision)
                throw ConflictError("本機帳務核對內容或委託狀態已變更，本次未更動帳款。請重新整理並核對成交後再操作。");
            Json r = cached->at("result");
            r["idempotent_replay"] = true;
            return r;
        }
    }
    if ((req.expected_revision && nlohmann::json(*req.expected_revision) != nlohmann::json(target_revision)) ||
        (order->manual_fill_reversed && req.action == ReviewAction::MarkFilled && (key.empty() || !req.expected_revision)))
        throw ConflictError("本機補登需要最新委託狀態與新的操作識別碼。請重新整理並確認帳款後再操作。");
    if (req.fee_only && (req.fill_price || !req.fee || req.action != ReviewAction::MarkFilled))
        throw EngineError("單獨修正手續費時請只填入費用，勿同時修改成交價。");
    const OrderStatus st = order->status;
    const bool confirm_tentative = st == OrderStatus::Filled && order->tentative_fill_price &&
        req.action == ReviewAction::MarkFilled && req.filled_quantity.value_or(order->quantity) == order->quantity;
    if (!confirm_tentative && st != OrderStatus::NeedsReview && st != OrderStatus::Unknown &&
        st != OrderStatus::PendingSubmit && st != OrderStatus::CancelPending) {
        throw EngineError("委託單狀態為「" + core::text::order_status_zh(core::to_string(st)) + "」，無需人工結案");
    }
    const bool had_empty_id = std::string(core::text::py_strip(order->broker_order_id)).empty();
    const std::string suffix = req.note.empty() ? "" : "：" + req.note;
    // P1-04 + R12-05: inspect broker status with hint before operator closeout; distinguish unavailable lookup from
    // verified unfilled terminal state, and reconcile any unreported broker fills BEFORE rejecting MarkCancelled!
    std::string override_notice;
    if (req.action == ReviewAction::MarkCancelled || req.action == ReviewAction::MarkFilled)
        override_notice = verify_review_at_broker(ctx, *order, req);
    const auto disclose = [&](Json& result) {
        if (override_notice.empty()) return;
        result["broker_verified"] = false;
        result["warning"] = override_notice;
    };
    switch (req.action) {
        case ReviewAction::MarkCancelled: {
            const bool broker_verified = override_notice.empty() && !ctx.profile().paper && !had_empty_id;
            const Ratio pre_floor = cancel_fill_floor(ctx, *order);
            Json result;
            ctx.db().atomic([&] {
                set_status(*order, OrderStatus::Cancelled);
                ctx.db().delete_kv("evidence_pending:" + order->id);
                ctx.db().delete_kv("unverified_cancel:" + order->id);
                ctx.db().delete_kv("identity_conflict:" + order->id);
                acknowledge_fractional_closeout(ctx, *order, *order, pre_floor);
                order->user_cancel_requested = true;  // M4-Fix-1 P1-7: an operator close-out ends the intent (never re-queued)
                order->updated_at = ctx.now_iso();
                order->note += " | 人工核對結案，保留已入帳成交並解除剩餘圈存。" + override_notice + suffix;
                ctx.db().save_order(*order);
                revert_bot_leg_after_cancel(ctx, *order);
                if (had_empty_id) record_manual_unknown_freeze_key(ctx, *order);
                result = Json::object();
                result["ok"] = true;
                const bool verified_zero = broker_verified && order->filled_quantity == Shares{};
                result["broker_verified_unfilled"] = verified_zero;
                if (verified_zero)
                    ctx.db().set_kv("broker_verified_unfilled_cancel:" + order->id, order->broker_order_id, ctx.now_iso());
                disclose(result);
                if (verified_zero) etf::stop_failed_rebalance(ctx, *order);
                result["order"] = order_json(*order);
                ctx.db().set_kv("review_closed:" + order->id, "1", ctx.now_iso());
                result["order"]["review_revision"] = review_revision(*order);
                result["order"]["fee_manually_verified"] = order->fee_manually_verified;
                remember(result);
            });
            ctx.touch();
            (void)reconcile_unknown_comps(ctx);
            ctx.emit(make_event("order_resolved", order_json(*order)));
            return result;
        }
        case ReviewAction::MarkFilled: {
            const Shares qty = req.filled_quantity.value_or(order->quantity);
            // P2-11 + R11-08 + R12-12 + NEW-R12-P1-1 + R12-14: full-quantity price/fee confirmation (including fee-only),
            // resetting manual_fill_reversed=false, syncing fractional qty, and saving Filled BEFORE basket refresh!
            if (order->filled_quantity.is_positive() && !booked_fills_match(*order, ctx.db().list_order_fills(order->id)))
                throw EngineError("本機成交明細與帳本不符，未執行補登。請核對帳務。");
            const bool frac_closeout = qty == order->filled_quantity && order->last_fractional_qty.has_value();
            if ((order->filled_quantity >= order->quantity && qty == order->quantity) || frac_closeout) {
                const Ratio pre_floor = cancel_fill_floor(ctx, *order);
                const OrderStatus close_status = qty >= order->quantity ? OrderStatus::Filled : OrderStatus::Cancelled;
                if (req.fill_price && !req.fill_price->is_positive()) throw EngineError("成交均價必須大於零，請核對輸入。");
                const bool has_price_in = req.fill_price.has_value();
                const bool fee_only = !has_price_in && req.fee.has_value();
                const bool has_fee_change = req.fee && r2(*req.fee) != r2(order->booked_fee_usd);
                const bool deals_pend = ctx.db().get_kv("deals_gross_pending:" + order->id).has_value();
                const bool needs_price_corr =
                    (has_price_in && (order->tentative_fill_price || deals_pend || *req.fill_price != order->fill_price.value_or(Px{}) ||
                                      has_fee_change || ctx.db().get_kv("confirmed_fill_prefix:" + order->id))) ||
                    fee_only;
                if (ctx.db().get_kv("price_conflict:" + order->id) && !has_price_in && !fee_only)
                    throw EngineError("成交價仍有衝突，請先核對正式成交價，再確認本機帳務。");
                if (needs_price_corr) {
                    const Px eff_px = has_price_in ? *req.fill_price : order->fill_price.value_or(order->limit_price);
                    if (!eff_px.is_positive()) throw EngineError("人工確價缺少有效成交價格，請填入大於 0 的成交均價");
                    check_fill_sanity(ctx, *order, eff_px, qty, req.fee, fee_only);
                    if (!fee_only && req.fee && !order->tentative_fill_price && r2(*req.fee) < r2(order->booked_fee_usd)) {
                        throw EngineError("累計手續費不得低於先前已入帳手續費，請核對輸入");
                    }
                    const storage::AppSettings s_now = ctx.settings();
                    Json result = Json::object();
                    storage::OrderRecord fresh = *order;
                    std::optional<EngineEvent> corr_ev;
                    const auto correct = [&] {
                        const bool is_etf = order->leg_type == storage::LegType::CustomEtf && order->bot_id;
                        const bool is_bot = order->bot_id && order->leg_type != storage::LegType::Spot && !is_etf;
                        const auto pre_etf = is_etf ? ctx.db().get_custom_etf(*order->bot_id) : std::nullopt;
                        const auto pre_bot = is_bot ? ctx.db().get_bot(*order->bot_id) : std::nullopt;
                        const auto pre_pos = (is_bot || is_etf) ? std::nullopt : ctx.db().get_manual_position(order->symbol);
                        const auto pre_pools = ctx.pools();
                        const Money pre_mpnl = (!is_bot && !is_etf) ? ctx.db().total_manual_realized_pnl() : Money{};
                        const std::int64_t pre_lr = ctx.db().max_ledger_rowid();
                        Json pre_kv = Json::object(), pre_kv_ts = Json::object();
                        const auto skv = [&](const std::string& k) {
                            if (const auto v = ctx.db().get_kv_with_updated_at(k)) { pre_kv[k] = v->first; pre_kv_ts[k] = v->second; }
                            else pre_kv[k] = nullptr;
                        };
                        if (!ctx.profile().tw()) skv("order_us_fee_settings:" + order->id);
                        skv("evidence_pending:" + order->id);
                        skv("identity_conflict:" + order->id);
                        skv("cancel_observed_qty:" + order->id);
                        skv("cancel_observed_qty_e8:" + order->id);
                        skv("price_conflict:" + order->id);
                        skv("deals_gross_pending:" + order->id); skv("confirmed_fill_prefix:" + order->id); skv("confirmed_fill_prefix_cum:" + order->id);
                        skv("cg_init_alloc:" + order->id); skv("cg_init_fills:" + order->id);
                        skv("cg_sell_alloc:" + order->id); skv("cg_sell_fills:" + order->id);
                        if (pre_bot && pre_bot->strategy_type == storage::StrategyType::ClassicGrid) skv("cg_lv_basis:" + pre_bot->id);
                        if (!materialize_legacy_execution(ctx, *order)) throw EngineError("歷史成交明細無法核實，未更動帳款。");
                        Json pre_fills = Json::array();
                        for (const auto& f : ctx.db().list_order_fills(order->id)) {
                            pre_fills.push_back(execution_snapshot(f));
                        }
                        const storage::OrderRecord pre = *order;
                        CorrectionCapture ccap;
                        ccap.defer_cascade = true;
                        bool unrecon = false;
                        corr_ev = apply_tentative_price_correction(ctx, *order, eff_px, &s_now, false, req.fee, false,
                                                                   {}, {}, nullptr, &ccap, &unrecon, fee_only);
                        if (unrecon) throw UnreconstructiblePriceCorrRollback{};
                        fresh = ctx.db().get_order_by_id(order->id).value_or(*order);
                        set_status(fresh, close_status);
                        fresh.fee_manually_verified = pre.fee_manually_verified || req.fee.has_value();
                        fresh.tentative_fill_price = fee_only && pre.tentative_fill_price;
                        if (!fee_only) fresh.pricing_requires_deals = false;
                        fresh.manually_filled = true;
                        fresh.manual_fill_reversed = false;  // NEW-R12-P1-1: fresh reversible snapshot clears prior reversal latch!
                        acknowledge_fractional_closeout(ctx, fresh, pre, pre_floor);
                        fresh.updated_at = ctx.now_iso();
                        fresh.note += (fee_only && fresh.tentative_fill_price
                                           ? " | 已補登手續費，成交價仍為暫估，將自動同步券商正式成交價。"
                                           : " | 已人工核對成交與費用。") + override_notice + suffix;
                        ctx.db().delete_kv("evidence_pending:" + fresh.id);
                        ctx.db().delete_kv("unverified_cancel:" + fresh.id);
                        ctx.db().delete_kv("identity_conflict:" + fresh.id);
                        if (!fee_only) {
                            ctx.db().delete_kv("price_conflict:" + fresh.id);
                            ctx.db().delete_kv("deals_gross_pending:" + fresh.id);
                            ctx.db().delete_kv("confirmed_fill_prefix:" + fresh.id);
                            ctx.db().delete_kv("confirmed_fill_prefix_cum:" + fresh.id);
                        }
                        // R12-14: persist terminal status BEFORE bot leg sync so ETF basket refresh sees terminal state!
                        ctx.db().save_order(fresh);
                        if (close_status == OrderStatus::Filled) set_bot_leg_status(ctx, fresh, LegStatus::Filled);
                        else revert_bot_leg_after_cancel(ctx, fresh);
                        Json rec_cfs = Json::array(), corr_cfs = Json::array();
                        for (const auto& cf : ccap.cashflows) corr_cfs.push_back(storage::codec::encode_cashflow(cf));
                        for (const auto& cf : ctx.db().list_ledger_after_rowid(pre_lr)) rec_cfs.push_back(storage::codec::encode_cashflow(cf));
                        const auto post_pools = ctx.pools();
                        Json snap{{"version", 3}, {"price_only_manual", true}, {"fee_only_manual", fee_only}, {"marked_at", ctx.now_iso()},
                                  {"manual_fill_price", px_json(eff_px)}, {"pre_order", order_snapshot(pre, true)},
                                  {"pre_kv", std::move(pre_kv)}, {"pre_kv_updated_at", std::move(pre_kv_ts)},
                                  {"pre_order_fills", std::move(pre_fills)}, {"post_order", order_snapshot(fresh, false)},
                                  {"delta_qty", 0}, {"delta_gross_usd", money_json(booked_delta(pre, fresh))},
                                  {"delta_fee_usd", money_json(r2(fresh.booked_fee_usd - pre.booked_fee_usd))},
                                  {"delta_realized_profit_usd", money_json(r2(fresh.booked_realized_profit_usd - pre.booked_realized_profit_usd))},
                                  {"delta_skimmed_profit_usd", money_json(r2(fresh.booked_skimmed_profit_usd - pre.booked_skimmed_profit_usd))},
                                  {"delta_broker_cash_usd", money_json(r2(post_pools.broker_cash_usd - pre_pools.broker_cash_usd))},
                                  {"delta_skimmed_pool_usd", money_json(r2(post_pools.skimmed_cash_pool_usd - pre_pools.skimmed_cash_pool_usd))},
                                  {"delta_manual_realized_pnl_usd", (!is_bot && !is_etf) ? money_json(r2(ctx.db().total_manual_realized_pnl() - pre_mpnl)) : money_json(Money{})},
                                  {"restated_sales", ccap.restated_sales},
                                  {"affected_sell_orders", affected_sells(ctx, ccap)}, {"correction_cashflows", std::move(corr_cfs)},
                                  {"recorded_cashflows", std::move(rec_cfs)}};
                        if (pre.tentative_fill_price) snap["pre_tentative_fill_price"] = true;
                        if (deals_pend) snap["pre_deals_gross_pending"] = true;
                        if (pre_etf) {
                            snap["pre_etf_json"] = storage::codec::owner_ledger_json(*pre_etf);
                            const auto pe = ctx.db().get_custom_etf(*order->bot_id);
                            snap["post_etf_json"] = pe ? storage::codec::owner_ledger_json(*pe) : Json(nullptr);
                            snap["pre_bot_json"] = nullptr; snap["post_bot_json"] = nullptr;
                            snap["pre_manual_pos_json"] = nullptr; snap["post_manual_pos_json"] = nullptr;
                            snap["pre_manual_avg_cost"] = px_json(Px{});
                        } else if (pre_bot) {
                            snap["pre_etf_json"] = nullptr; snap["post_etf_json"] = nullptr;
                            snap["pre_bot_json"] = storage::codec::owner_ledger_json(*pre_bot);
                            const auto pb = ctx.db().get_bot(*order->bot_id);
                            snap["post_bot_json"] = pb ? storage::codec::owner_ledger_json(*pb) : Json(nullptr);
                            snap["pre_manual_pos_json"] = nullptr; snap["post_manual_pos_json"] = nullptr;
                            snap["pre_manual_avg_cost"] = px_json(Px{});
                            if (pre_bot->strategy_type == storage::StrategyType::ClassicGrid) {
                                if (const auto bkv = ctx.db().get_kv("cg_lv_basis:" + pre_bot->id)) snap["post_cg_lv_basis"] = *bkv;
                                else snap["post_cg_lv_basis"] = nullptr;
                            }
                        } else {
                            snap["pre_etf_json"] = nullptr; snap["post_etf_json"] = nullptr;
                            snap["pre_bot_json"] = nullptr; snap["post_bot_json"] = nullptr;
                            snap["pre_manual_pos_json"] = pre_pos ? storage::codec::owner_ledger_json(*pre_pos) : Json(nullptr);
                            const auto pp = ctx.db().get_manual_position(order->symbol);
                            snap["post_manual_pos_json"] = pp ? storage::codec::owner_ledger_json(*pp) : Json(nullptr);
                            snap["pre_manual_avg_cost"] = px_json(pre_pos ? pre_pos->avg_cost : Px{});
                        }
                        snap["revision_id"] = new_id("rev-", 24);
                        capture_reversal_principal(fresh, snap, ccap.held_gross_delta);
                        snapshot_fee_cascade(ctx, fresh.id, ccap.fee_history, s_now, snap);
                        fresh.manual_fill_snapshot_json = storage::codec::python_json_dumps(snap);
                        ctx.db().save_order(fresh);
                        result["ok"] = true; result["order"] = order_json(fresh);
                        disclose(result);
                        remember(result);
                    };
                    try {
                        ctx.db().atomic(correct);
                    } catch (const UnreconstructiblePriceCorrRollback&) {
                        // Commit only the quarantine, after the correction transaction has rolled back.
                        const std::string why = "成交明細與原限價或持倉成本不符，帳款未變更。暫停結案，請核對逐筆成交與費用。";
                        ctx.db().atomic([&] {
                            auto held = ctx.db().get_order_by_id(order->id).value();
                            set_status(held, OrderStatus::NeedsReview);
                            const auto now = ctx.now_iso();
                            held.updated_at = now;
                            ctx.db().save_order(held);
                            ctx.db().set_kv("evidence_pending:" + held.id, now, now);
                            set_bot_leg_status(ctx, held, LegStatus::Unknown);
                        });
                        ctx.touch();
                        throw EngineError(why);
                    }
                    ctx.touch();
                    if (corr_ev) ctx.emit(*corr_ev);
                    (void)reconcile_unknown_comps(ctx);
                    ctx.emit(make_event("order_resolved", order_json(fresh)));
                    return result;
                }
                Json result = Json::object();
                ctx.db().atomic([&] {
                    set_status(*order, close_status);
                    ctx.db().delete_kv("evidence_pending:" + order->id);
                    ctx.db().delete_kv("unverified_cancel:" + order->id);
                    ctx.db().delete_kv("identity_conflict:" + order->id);
                    acknowledge_fractional_closeout(ctx, *order, *order, pre_floor);
                    order->updated_at = ctx.now_iso();
                    order->note += (close_status == OrderStatus::Filled ? " | 人工核對確認已全數成交結案"
                                                                        : " | 人工核對確認碎股零頭並保留已入帳成交結案") +
                                   override_notice + suffix;
                    ctx.db().save_order(*order);
                    if (close_status == OrderStatus::Filled) set_bot_leg_status(ctx, *order, LegStatus::Filled);
                    else revert_bot_leg_after_cancel(ctx, *order);
                    result["ok"] = true;
                    result["order"] = order_json(*order);
                    ctx.db().set_kv("review_closed:" + order->id, "1", ctx.now_iso());
                    result["order"]["review_revision"] = review_revision(*order);
                    result["order"]["fee_manually_verified"] = order->fee_manually_verified;
                    disclose(result);
                    remember(result);
                });
                ctx.touch();
                (void)reconcile_unknown_comps(ctx);
                ctx.emit(make_event("order_resolved", order_json(*order)));
                return result;
            }
            if (!req.fill_price || !req.fill_price->is_positive()) throw EngineError("人工補登成交必須填入大於 0 的有效成交均價");
            const Px fp = *req.fill_price;
            if (qty <= order->filled_quantity || qty > order->quantity) {
                throw EngineError("人工補登累計成交股數必須介於 " + std::to_string(order->filled_quantity.count() + 1) + " 與 " +
                                  std::to_string(order->quantity.count()) + " 之間");
            }
            check_fill_sanity(ctx, *order, fp, qty, req.fee);
            // C3: cumulative fee override below previously booked fee is rejected unless tentative correction can refund it
            if (req.fee && !order->tentative_fill_price && r2(*req.fee) < r2(order->booked_fee_usd)) {
                throw EngineError("累計手續費（" + std::string(ctx.profile().cur()) + fmt2(r2(*req.fee)) +
                                  "）不得低於先前已入帳手續費（" + std::string(ctx.profile().cur()) +
                                  fmt2(r2(order->booked_fee_usd)) + "），請核對輸入");
            }
            const std::string bid(core::text::py_strip(req.broker_order_id));
            const auto order_date_str = [&]() -> std::string {
                if (order->effective_et_date && order->effective_et_date->size() >= 10) return order->effective_et_date->substr(0, 10);
                if (order->submitted_et_date && order->submitted_et_date->size() >= 10) return order->submitted_et_date->substr(0, 10);
                if (const auto d = order_session_date(ctx, *order)) return core::to_iso(*d);
                return {};
            };
            if (!bid.empty()) {
                std::string conflict_id;
                if (has_conflicting_broker_id_owner(ctx, bid, order->id, order_date_str(), &conflict_id)) {
                    throw EngineError("券商委託單號 " + bid + " 已被另一筆同日或未結案委託 (" + conflict_id + ") 使用，禁止重複綁定");
                }
            }
            // H23 + R7-02 + R7-30 + R7-33: pre-fetch quote OUTSIDE LedgerDb::atomic() so zero external RPCs run under
            // DB mutex; capture exact pre_order_fills, correction cashflows, manual PnL, and affected sell orders in ONE tx!
            CaptureDeltas cap;
            cap.defer_side_effects = true;
            const bool is_etf_pre = order->leg_type == storage::LegType::CustomEtf && order->bot_id;
            const bool is_bot_pre = order->bot_id && order->leg_type != storage::LegType::Spot && !is_etf_pre;
            if (order->action == core::Action::Sell && is_bot_pre) {
                Px q_px = fp;
                try {
                    const feeds::Quote q = ctx.broker().get_quote(order->symbol);
                    if (q.price.is_positive() && !q.is_halted &&
                        (ctx.profile().paper ||
                         (!q.is_stale && feeds::is_tradable_source(q.source) && q.origin != feeds::QuoteOrigin::Synthetic))) {
                        q_px = q.price;
                    }
                } catch (const std::exception&) {
                    q_px = fp;
                }
                cap.pre_fetched_quote_px = q_px;
            }
            storage::OrderRecord fresh = *order;
            Json result = Json::object();
            ctx.db().atomic([&] {
                if (!bid.empty()) {
                    order->broker_order_id = bid;
                    ctx.db().save_order(*order);
                } else if (had_empty_id) {
                    order->broker_order_id = "MANUAL-" + order->id;
                    ctx.db().save_order(*order);
                }
                if (had_empty_id) record_manual_unknown_freeze_key(ctx, *order);
                // AG-R8-P1-4: block concurrent non-terminal duplicate broker_order_id, but pin target_order_id so
                // cross-day recycled IDs whose past sibling is terminal can resolve cleanly without Catch-22!
                if (!order->broker_order_id.empty()) {
                    for (const auto& sib : ctx.db().list_orders_by_broker_id(order->broker_order_id)) {
                        if (sib.id != order->id && !core::is_terminal(sib.status)) {
                            throw EngineError("券商委託單號 " + order->broker_order_id + " 同時對應另一筆未結案委託（" + sib.id +
                                              "），請先結案重複委託後再補登成交");
                        }
                    }
                }
                cap.target_order_id = order->id;
                const bool is_etf = order->leg_type == storage::LegType::CustomEtf && order->bot_id;
                const bool is_bot = order->bot_id && order->leg_type != storage::LegType::Spot && !is_etf;
                const auto pre_etf = is_etf ? ctx.db().get_custom_etf(*order->bot_id) : std::nullopt;
                const auto pre_bot = is_bot ? ctx.db().get_bot(*order->bot_id) : std::nullopt;
                const auto pre_pos = (is_bot || is_etf) ? std::nullopt : ctx.db().get_manual_position(order->symbol);
                const bool pre_deals_pending = ctx.db().get_kv("deals_gross_pending:" + order->id).has_value();
                // R8-04 + R8-22 + R8-23 + R9-21: snapshot pre-fill KV value + updated_at & ledger rowid watermark!
                const std::int64_t pre_ledger_rowid = ctx.db().max_ledger_rowid();
                Json pre_kv = Json::object();
                Json pre_kv_updated_at = Json::object();
                const auto snap_kv = [&](const std::string& k) {
                    if (const auto v = ctx.db().get_kv_with_updated_at(k)) {
                        pre_kv[k] = v->first;
                        pre_kv_updated_at[k] = v->second;
                    } else {
                        pre_kv[k] = nullptr;
                    }
                };
                if (!ctx.profile().tw()) snap_kv("order_us_fee_settings:" + order->id);
                snap_kv("evidence_pending:" + order->id);
                snap_kv("identity_conflict:" + order->id);
                snap_kv("cancel_observed_qty:" + order->id);
                snap_kv("cancel_observed_qty_e8:" + order->id);
                snap_kv("price_conflict:" + order->id);
                snap_kv("deals_gross_pending:" + order->id);
                snap_kv("confirmed_fill_prefix:" + order->id);
                snap_kv("confirmed_fill_prefix_cum:" + order->id);
                snap_kv("cg_init_alloc:" + order->id);
                snap_kv("cg_init_fills:" + order->id);
                snap_kv("cg_sell_alloc:" + order->id);
                snap_kv("cg_sell_fills:" + order->id);
                if (pre_bot && pre_bot->strategy_type == storage::StrategyType::ClassicGrid) {
                    snap_kv("cg_lv_basis:" + pre_bot->id);
                }
                if (!materialize_legacy_execution(ctx, *order)) throw EngineError("歷史成交明細無法核實，未更動帳款。");
                Json pre_order_fills = Json::array();
                for (const auto& f : ctx.db().list_order_fills(order->id)) {
                    pre_order_fills.push_back(execution_snapshot(f));
                }
                const storage::OrderRecord pre = *order;
                const Ratio pre_floor = cancel_fill_floor(ctx, pre);
                broker::BrokerTradeStatus upd;
                upd.broker_order_id = order->broker_order_id;
                upd.symbol = order->symbol;
                upd.action = order->action;
                upd.has_action = true;
                upd.status = qty >= order->quantity ? broker::TradeStatus::Filled : broker::TradeStatus::Cancelled;
                upd.order_qty = order->quantity;
                upd.filled_qty = qty;
                upd.avg_fill_price = fp;
                upd.limit_price = order->limit_price;
                upd.deals_qty = qty;
                upd.message = "人工核對補登成交" + override_notice + suffix;
                cap.correction.defer_cascade = true;
                const auto ev = process_single_order_update(ctx, upd, req.fee, &cap);
                fresh = ctx.db().get_order_by_id(order->id).value_or(*order);
                if (fresh.filled_quantity != qty || fresh.filled_quantity <= pre.filled_quantity ||
                    !booked_fills_match(fresh, ctx.db().list_order_fills(order->id))) {
                    throw EngineError("人工補登入帳失敗：未產生新的成交增量，請檢查委託單狀態");
                }
                if (is_etf && (!cap.post_etf_json || cap.post_etf_json->is_null())) {
                    const auto e = ctx.db().get_custom_etf(*order->bot_id);
                    cap.post_etf_json = e ? storage::codec::owner_ledger_json(*e) : Json(nullptr);
                }
                if (is_bot && (!cap.post_bot_json || cap.post_bot_json->is_null())) {
                    const auto b = ctx.db().get_bot(*order->bot_id);
                    cap.post_bot_json = b ? storage::codec::owner_ledger_json(*b) : Json(nullptr);
                }
                if (!is_bot && !is_etf && !cap.post_manual_pos_json) {
                    const auto p = ctx.db().get_manual_position(order->symbol);
                    cap.post_manual_pos_json = p ? storage::codec::owner_ledger_json(*p) : Json(nullptr);
                }
                // R7-02: merge affected sell orders directly captured during price correction replay (zero 10,000-row cap!).
                Json corr_cfs = Json::array();
                for (const auto& cf : cap.correction.cashflows) corr_cfs.push_back(storage::codec::encode_cashflow(cf));
                Json rec_cfs = Json::array();
                for (const auto& cf : ctx.db().list_ledger_after_rowid(pre_ledger_rowid)) {
                    rec_cfs.push_back(storage::codec::encode_cashflow(cf));
                }
                Json snap = Json::object();  // Python snapshot v3, key order and json.dumps layout kept
                snap["version"] = 3;
                snap["revision_id"] = new_id("rev-", 24);
                snap["marked_at"] = ctx.now_iso();
                snap["manual_fill_price"] = px_json(fp);
                snap["pre_order"] = order_snapshot(pre, true);
                if (pre.tentative_fill_price) snap["pre_tentative_fill_price"] = true;
                if (pre_deals_pending) snap["pre_deals_gross_pending"] = true;
                snap["pre_kv"] = std::move(pre_kv);
                snap["pre_kv_updated_at"] = std::move(pre_kv_updated_at);
                if (pre_bot && pre_bot->strategy_type == storage::StrategyType::ClassicGrid) {
                    // R9-05: snapshot post-fill cg_lv_basis so later basis corrections from sibling orders block blind overwrite!
                    if (const auto pb = ctx.db().get_kv("cg_lv_basis:" + pre_bot->id)) snap["post_cg_lv_basis"] = *pb;
                    else snap["post_cg_lv_basis"] = nullptr;
                }
                snap["pre_order_fills"] = std::move(pre_order_fills);
                snap["post_order"] = order_snapshot(fresh, false);
                snap["delta_qty"] = (fresh.filled_quantity - pre.filled_quantity).count();
                const auto executions = ctx.db().list_order_fills(fresh.id);
                if (executions.empty() || executions.back().delta_qty != fresh.filled_quantity - pre.filled_quantity)
                    throw EngineError("本機補登缺少成交明細，未變更帳款。");
                snap["execution_gross"] = money_json(executions.back().notional_usd);
                snap["execution_fee"] = money_json(executions.back().fee_usd);
                snap["execution_symbol"] = executions.back().symbol;
                snap["owned_qty"] = executions.back().owned_qty.value_or(executions.back().delta_qty).count();
                snap["excess_qty"] = executions.back().excess_qty.count();
                snap["excess_cash_delta"] = money_json(executions.back().excess_cash_delta);
                snap["delta_gross_usd"] = money_json(booked_delta(pre, fresh));
                snap["delta_fee_usd"] = money_json(r2(fresh.booked_fee_usd - pre.booked_fee_usd));
                snap["delta_realized_profit_usd"] = money_json(r2(fresh.booked_realized_profit_usd - pre.booked_realized_profit_usd));
                snap["delta_skimmed_profit_usd"] = money_json(r2(fresh.booked_skimmed_profit_usd - pre.booked_skimmed_profit_usd));
                snap["delta_broker_cash_usd"] = money_json(cap.broker_cash);
                snap["delta_skimmed_pool_usd"] = money_json(cap.skimmed_pool);
                snap["delta_manual_realized_pnl_usd"] = money_json(cap.manual_realized_pnl);
                snap["pre_etf_json"] = pre_etf ? storage::codec::owner_ledger_json(*pre_etf) : Json(nullptr);
                snap["post_etf_json"] = cap.post_etf_json.value_or(Json(nullptr));
                snap["pre_bot_json"] = pre_bot ? storage::codec::owner_ledger_json(*pre_bot) : Json(nullptr);
                snap["post_bot_json"] = cap.post_bot_json.value_or(Json(nullptr));
                snap["pre_manual_pos_json"] = pre_pos ? storage::codec::owner_ledger_json(*pre_pos) : Json(nullptr);
                snap["post_manual_pos_json"] = cap.post_manual_pos_json.value_or(Json(nullptr));
                snap["pre_manual_avg_cost"] = px_json(pre_pos ? pre_pos->avg_cost : Px{});
                snap["restated_sales"] = cap.correction.restated_sales;
                snap["affected_sell_orders"] = affected_sells(ctx, cap.correction);
                snap["correction_cashflows"] = std::move(corr_cfs);
                snap["recorded_cashflows"] = std::move(rec_cfs);
                fresh.manually_filled = true;
                fresh.fee_manually_verified = order->fee_manually_verified || req.fee.has_value();
                fresh.manual_fill_reversed = false;
                acknowledge_fractional_closeout(ctx, fresh, pre, pre_floor);
                capture_reversal_principal(fresh, snap, cap.correction.held_gross_delta);
                snapshot_fee_cascade(ctx, fresh.id, cap.correction.fee_history, ctx.settings(), snap);
                fresh.manual_fill_snapshot_json = storage::codec::python_json_dumps(snap);
                if (!override_notice.empty()) fresh.note += " | " + override_notice;
                ctx.db().save_order(fresh);
                ctx.db().delete_kv("evidence_pending:" + fresh.id);
                ctx.db().delete_kv("unverified_cancel:" + fresh.id);
                ctx.db().delete_kv("identity_conflict:" + fresh.id);
                result["ok"] = true;
                result["order"] = order_json(fresh);
                result["event"] = ev ? ev->payload : Json();
                disclose(result);
                remember(result);
            });
            for (auto& fn : cap.post_commit) {
                if (fn) fn();
            }
            ctx.touch();
            (void)reconcile_unknown_comps(ctx);
            ctx.emit(make_event("order_resolved", order_json(fresh)));
            return result;
        }
        case ReviewAction::RetryCancel: {
            if (had_empty_id) throw EngineError("此委託尚無券商單號，無法向券商撤單；請改以人工核對結案或綁定券商單號");
            // V-P1-03: operator-initiated cancel retry ends the intent permanently (never auto-rolled on closeout).
            ctx.db().atomic([&] {
                order->user_cancel_requested = true;
                order->updated_at = ctx.now_iso();
                ctx.db().save_order(*order);
                hold_bot_leg_after_user_cancel(ctx, *order);
            });
            CancelResult c = request_cancel_order(ctx, order->id, "人工核對：重新送出撤單" + suffix,
                                                  /*force_through_price_conflict=*/st == OrderStatus::NeedsReview);
            ctx.notify(c.events);
            const auto fresh = ctx.db().get_order_by_id(order->id).value_or(*order);
            Json result = Json::object();
            result["ok"] = !c.failed;
            result["order"] = order_json(fresh);
            add_cancel_dispatch(result, c.dispatch);
            result["cancelled_confirmed"] = c.confirmed;
            result["cancel_pending"] = c.pending;
            result["cancel_failed"] = c.failed;
            return remember(result);
        }
        case ReviewAction::AdoptBrokerOrder: {
            const std::string bid(core::text::py_strip(req.broker_order_id));
            if (bid.empty()) throw EngineError("請提供券商委託單號");
            if (!had_empty_id && order->broker_order_id != bid) throw EngineError("此委託已綁定其他券商單號，禁止覆寫");
            std::optional<broker::BrokerTradeStatus> live;
            try {
                broker::IBroker::CancelTargetHint h;
                h.symbol = order->symbol;
                h.action = std::string(core::to_shioaji_string(order->action));
                h.quantity = order->quantity.count();
                h.order_date = order->effective_et_date.value_or(order->submitted_et_date.value_or(""));
                if (order->submitted_et_date && *order->submitted_et_date != h.order_date) h.alt_order_date = *order->submitted_et_date;
                live = ctx.broker().get_order_status_with_hint(bid, h);
            } catch (const std::exception&) {
                live.reset();
            }
            if (!live) throw EngineError("券商查無委託單號 " + bid + "，請確認後再綁定");
            if (live->symbol != order->symbol || live->action != order->action || live->order_qty != order->quantity) {
                throw EngineError("券商委託 " + bid + " 的標的／方向／股數與本筆委託不符，禁止綁定");
            }
            const bool tw = ctx.profile().tw();
            std::string live_date;
            if (live->order_datetime_ms) {
                const auto civil = tw ? core::to_taipei(*live->order_datetime_ms).local.date
                                      : core::to_new_york(*live->order_datetime_ms).local.date;
                live_date = core::to_iso(civil);
            } else if (live->trade_date_ymd.size() == 10) {
                live_date = live->trade_date_ymd;
            }
            if (!live_date.empty()) {
                const std::string eff = order->effective_et_date.value_or("");
                const std::string sub = order->submitted_et_date.value_or("");
                const bool has_ord_d = eff.size() >= 10 || sub.size() >= 10;
                const bool matches_d = (eff.size() >= 10 && eff.substr(0, 10) == live_date) ||
                                       (sub.size() >= 10 && sub.substr(0, 10) == live_date);
                if (has_ord_d && !matches_d) {
                    throw EngineError("券商委託 " + bid + " 之交易日期（" + live_date + "）與本筆委託不符，禁止綁定");
                }
            }
            std::string conflict_id;
            if (has_conflicting_broker_id_owner(ctx, bid, order->id, live_date, &conflict_id)) {
                throw EngineError("券商委託單號 " + bid + " 已被另一筆同日、日期不明或未結案委託 (" + conflict_id +
                                  ") 使用，禁止重複綁定");
            }
            ctx.db().atomic([&] {
                if (has_conflicting_broker_id_owner(ctx, bid, order->id, live_date, &conflict_id)) {
                    throw EngineError("券商委託單號 " + bid + " 已被另一筆委託 (" + conflict_id + ") 使用，禁止重複綁定");
                }
                order->broker_order_id = bid;
                order->updated_at = ctx.now_iso();
                order->note += " | 人工核對綁定券商單號 " + bid + suffix;
                ctx.db().save_order(*order);
                set_bot_leg_status(ctx, *order, LegStatus::Unknown, bid);
                if (had_empty_id) record_manual_unknown_freeze_key(ctx, *order);
            });
            ctx.touch();
            CaptureDeltas adopt_cap;
            adopt_cap.target_order_id = order->id;
            const auto ev = process_single_order_update(ctx, *live, std::nullopt, &adopt_cap);
            (void)reconcile_unknown_comps(ctx);
            auto fresh = ctx.db().get_order_by_id(order->id).value_or(*order);
            // R9-07 + R10-08: immediately re-check Kill Switch / user cancel intent after binding AND report cancel status!
            CancelResult cancel;
            std::string cancel_error;
            if (!core::is_terminal(fresh.status) && !fresh.broker_order_id.empty()) {
                bool kill_active = ctx.kill().latched();
                if (!kill_active) {
                    try { kill_active = ctx.kill().is_active(); } catch (const std::exception&) { kill_active = true; }
                }
                if (kill_active || fresh.user_cancel_requested) {
                    const std::string why = kill_active ? "人工綁定後觸發急停自動補撤在途委託"
                                                        : "人工綁定後自動補撤使用者先前已請求之撤單";
                    try {
                        if (!fresh.user_cancel_requested) {
                            fresh.user_cancel_requested = true;
                            fresh.updated_at = ctx.now_iso();
                            ctx.db().save_order(fresh);
                        }
                        cancel = request_cancel_order(ctx, fresh.id, why);
                        ctx.notify(cancel.events);
                        fresh = ctx.db().get_order_by_id(order->id).value_or(fresh);
                    } catch (const std::exception& ce) {
                        log_event(core::LogLevel::Error, "adopt_cancel_failed", {{"order_id", fresh.id}, {"error", std::string(ce.what())}});
                        cancel.failed = cancel.pending = true;
                    }
                    if (cancel.failed) cancel_error = cancel_dispatch_message(cancel.dispatch) +
                        "，尚未確認撤銷。請至券商確認掛單、成交及餘額。";
                }
            }
            Json result = Json::object();
            result["ok"] = true;
            result["order"] = order_json(fresh);
            result["event"] = ev ? ev->payload : Json();
            add_cancel_dispatch(result, cancel.dispatch);
            result["cancel_confirmed"] = cancel.confirmed;
            result["cancel_pending"] = cancel.pending;
            result["cancel_failed"] = cancel.failed;
            if (!cancel_error.empty()) result["cancel_error"] = cancel_error;
            ctx.emit(make_event("order_resolved", order_json(fresh)));
            return remember(result);
        }
    }
    throw EngineError("請選擇結案、補登成交、重新查詢並撤單或綁定券商委託。");
}

}  // namespace gt::engine
