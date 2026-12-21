// GridTrader route C - M4-A spot (manual 現股) orders (see spot_orders.hpp).
#include "engine/us_fee_timeline.hpp"
#include "engine/spot_orders.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/comp_exec.hpp"
#include "engine/manual_orders.hpp"
#include "engine/spot_receipt.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/disposition.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "storage/ledger_db_engine.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_gateway.hpp"
#include "engine/order_guards.hpp"
#include "engine/previews.hpp"
#include "engine/reservations.hpp"
#include "market/reject_classifier.hpp"
#include "market/session_info.hpp"
#include "engine/tw_schedule.hpp"
#include "storage/codec_comp.hpp"
#include "storage/idempotency.hpp"

namespace gt::engine {
namespace {

using storage::OrderKind;
using storage::TifType;

void set_comp_status(storage::QueuedCompensationOrder& c, core::CompStatus to) {
    if (!core::can_transition(c.status, to)) {
        throw IllegalTransition("compensation " + c.id + ": illegal " + std::string(core::to_string(c.status)) + " -> " +
                                std::string(core::to_string(to)));
    }
    c.status = to;
}

Px scaled(Px p, Ratio pct, bool up) {
    constexpr std::int64_t k100 = 100 * Ratio::kScale;
    const std::int64_t num = up ? core::checked_add(k100, pct.raw()) : core::checked_sub(k100, pct.raw());
    return Px::from_raw(core::mul_div_or_throw(p.raw(), num, k100, up ? core::Round::Floor : core::Round::Ceil));
}

void save_idem(EngineContext& ctx, const std::string& key, const Json& result) {
    if (key.empty()) return;
    Json payload = Json::object();
    payload["kind"] = "spot";
    payload["result"] = result;
    storage::save_idempotency_result(ctx.db(), key, payload, ctx.now_iso());
}

}  // namespace

namespace {

// place_spot_order note_full of a single-leg order that reached the broker:
// "手動買進 | 手續費 $0.11[ + 證交稅 NT$3][ + TAF $0.01][ + SEC $0.01] | 實扣 $138.61[ | user note]".
void annotate_single_spot_note(EngineContext& ctx, Json& result, const std::string& user_note) {
    if (!result.is_object() || !result.contains("order") || !result["order"].is_object()) return;
    const std::string id = result["order"].value("id", std::string());
    auto o = ctx.db().get_order_by_id(id);
    if (!o || (o->status != core::OrderStatus::Filled && o->status != core::OrderStatus::Submitted &&
               o->status != core::OrderStatus::PartiallyFilled)) {
        return;
    }
    const Px px = o->fill_price && o->fill_price->is_positive() ? *o->fill_price : o->limit_price;
    FeeArgs fa;
    fa.exclude_order_id = o->id;
    const bool buy = o->action == core::Action::Buy;
    const std::string cur(ctx.profile().cur());
    const auto fmt2_plain = [](Money m) {  // f"{x:.2f}" (no thousands separator)
        return core::format_scaled_fixed(m.raw(), Money::kDecimals, 2, core::Round::HalfEven);
    };
    std::string note;
    if (!px.is_positive()) {
        note = "手動市價委託 | 尚無成交價，交割款待確認";
    } else if (o->status == core::OrderStatus::PartiallyFilled) {
        const Shares left = remaining(*o);
        const Money estimate = estimated_remaining_settlement(ctx, *o);
        note = std::string("手動") + (buy ? "買進" : "賣出") + " | 已成交 " + fmt_qty(o->filled_quantity) +
               " 股，" + (o->tentative_fill_price ? "暫估成交金額 " : "成交金額 ") + cur + fmt2(o->notional_usd) +
               "，已入帳費用 " + cur + fmt2(o->booked_fee_usd) + " | 剩餘 " + fmt_qty(left) +
               " 股預估交割" + (buy || estimate.is_negative() ? "應付 " : "應收 ") + cur + fmt2(abs_money(estimate));
    } else {
        const FeeQuote f = ctx.calc_fees(o->action, o->quantity, px, o->symbol, fa);
        note = std::string("手動") + (buy ? "買進" : "賣出") + " | 手續費 " + cur + fmt2_plain(f.commission);
        if (ctx.profile().tw() && f.tax.is_positive()) {
            note += " + 證交稅 " + cur + std::to_string(core::round_to(f.tax, 0, core::Round::HalfEven).raw() / Money::kScale);
        }
        if (!ctx.profile().tw() && f.taf.is_positive()) note += " + TAF " + cur + fmt2_plain(f.taf);
        if (!ctx.profile().tw() && f.sec.is_positive()) note += " + SEC " + cur + fmt2_plain(f.sec);
        note += std::string(" | ") + (buy || f.net_settlement.is_negative() ? "實扣" : "實拿") + " " + cur + fmt2(abs_money(f.net_settlement));
    }
    if (!user_note.empty()) note += " | " + user_note;
    o->note = note;
    ctx.db().save_order(*o);
    result["order"]["note"] = note;
}

}  // namespace

Json place_spot_order(EngineContext& ctx, OrderGateway& gw, const ManualOrderRequest& req) {
    if (auto saved = saved_spot_receipt(ctx.db(), req.idempotency_key, req.quantity, &ctx)) return *saved;
    const storage::AppSettings s = ctx.settings();
    const AccountProfile& prof = ctx.profile();
    const std::string cur(prof.cur());
    if (ctx.kill().is_active(s.kill_switch)) throw GateBlocked(BlockCode::KillSwitch, "全域急停（Kill Switch）已開啟，請先解除急停再下單");
    if (!req.quantity.is_positive()) throw EngineError("委託股數必須為大於 0 的整數");
    const market::MarketSessionInfo sess = ctx.session(&s);
    check_tw_immediate_tif(ctx, req, sess);
    const TifType tif = normalize_tif_for_market(ctx.market(), req.tif);
    const bool whole = req.quantity.count() % Shares::kTwLot == 0;
    if (!prof.tw() && prof.shioaji) {
        if (tif == TifType::Atc && req.order_type == OrderKind::Mkt) throw EngineError("永豐美股收盤價委託（ATC）僅支援限價單 LMT");
    }
    if (req.order_type == OrderKind::Lmt && (!req.limit_price || !req.limit_price->is_positive())) {
        throw EngineError("限價單（LMT）必須填入大於 0 的限價，不可留空送出");
    }
    const std::string sym = validate_symbol_for_market(ctx.market(), req.symbol);
    const bool preopen_spot = prof.tw() && sess.is_preopen_auction;
    bool will_queue = req.queue_for_open || ctx.must_queue_for_rth(sess, s) || (preopen_spot && req.order_type == OrderKind::Mkt);
    // Off-hours US Shioaji BUY MKT is allowed: queued with CapMode::BestOpen and executed at open as a marketable
    // protective LMT (never raw MKT BUY on SinoPac US API). In-session BUY MKT stays rejected even with queue_for_open.
    if (!prof.tw() && prof.shioaji && req.action == core::Action::Buy && req.order_type == OrderKind::Mkt &&
        (!will_queue || sess.can_execute_rth_now)) {
        throw EngineError("永豐美股複委託不支援買進市價單（MKT 僅限賣出），請改用限價單 LMT");
    }
    std::string wait_code = (preopen_spot && req.order_type == OrderKind::Mkt && will_queue) ? "preopen_wait" : "";
    feeds::Quote quote;
    try {
        quote = ctx.broker().get_quote(sym);
    } catch (const std::exception&) {
        quote = feeds::Quote{};
    }
    // P1-04 + CRO-P1-02 + CRO-P1-03 + D12-F2 (P1-4): intraday live/sim orders enforce freshness, while TW 08:30-09:00
    // pre-open LMT+ROD uses today's fresh contract reference, RTH LMT allows live BBO / fresh TW contract+open proof,
    // and TW disposition stocks honor match_interval_min + 5m when broker liveness confirms channel health.
    const auto preopen_ref = (preopen_spot && req.order_type == OrderKind::Lmt && !will_queue)
                                 ? tw_preopen_lmt_reference(ctx, sym, quote, sess)
                                 : std::nullopt;
    const auto rth_lmt_ref = (!preopen_ref && req.order_type == OrderKind::Lmt && !will_queue && sess.is_rth &&
                              !quote_tradable(ctx, quote, true))
                                 ? rth_lmt_fallback_reference(ctx, sym, quote, sess)
                                 : std::nullopt;
    const auto lmt_ref = preopen_ref ? preopen_ref : rth_lmt_ref;
    const bool us_thin_ok = !prof.tw() && !will_queue && sess.is_rth && us_thin_rth_tradable(ctx, quote, sess);
    const bool tw_disp_ok = prof.tw() && !will_queue && sess.is_rth && quote.is_stale && quote_exit_tradable(ctx, quote, sess);
    const bool yahoo_rth_ok =
        will_queue || quote.source != feeds::QuoteSource::Yahoo || !sess.is_rth ||
        (quote.rth_session_ready && quote.ts_utc_ms > 0 &&
         (sess.et_date_str.empty() || quote_market_date(ctx, quote.ts_utc_ms) == sess.et_date_str));
    const bool quote_fresh_ok =
        will_queue ? (!quote.is_stale || !sess.is_rth)
                   : ((!quote.is_stale && quote.ts_utc_ms > 0 && yahoo_rth_ok) || lmt_ref.has_value() || us_thin_ok || tw_disp_ok);
    const bool quote_ok = lmt_ref.has_value() ||
                          (quote.price.is_positive() && !quote.is_halted && !quote.display_only && !quote.is_simtrade &&
                           (prof.paper || (feeds::is_tradable_source(quote.source) && quote_fresh_ok)));
    if (!quote_ok && (req.order_type == OrderKind::Mkt || !prof.paper)) {
        if (!prof.paper && !ctx.broker().is_healthy())
            throw GateBlocked(BlockCode::BrokerUnhealthy, "券商連線異常，未取得有效報價，委託尚未送出。");
        throw EngineError(will_queue ? "無法取得有效真實報價或標的暫停交易，" + std::string(prof.strict_acct_zh()) + "禁止預約下單"
                                     : "即時報價暫時無法取得、尚未開盤成交或標的暫停交易，" + std::string(prof.strict_acct_zh()) + "禁止送單");
    }
    const bool offhours_spot_queue = will_queue && !sess.is_rth;
    const Px collar_ref =
        lmt_ref.has_value()
            ? *lmt_ref
            : ((offhours_spot_queue && !quote.is_override && quote.extended_price && quote.extended_price->is_positive())
                   ? *quote.extended_price
                   : quote.price);
    // M4-Fix-2 P1-21 (strategy_engine place_spot_order Wave 2 A4): a TW disposition stock needing prepayment -> the
    // manual buy intent waits in the queue (never reserve_earmarking); the queue resumes it once the hold clears.
    if (prof.tw() && req.action == core::Action::Buy && disposition_blocks_buy(ctx, sym, req.quantity)) {
        will_queue = true;
        wait_code = "disposition_buy_hold";
    }
    // Price protective TW legs before requiring a contract limit. Keep the market anchor so
    // the gateway can still block them during the closing auction, including a late session change.
    const bool tw_protective_mkt =
        prof.tw() && !will_queue && req.order_type == OrderKind::Mkt && (!whole || sess.is_closing_auction);
    Px unit;
    if (req.order_type == OrderKind::Lmt) {
        const Px raw = *req.limit_price;
        const bool real_offhours_quote = offhours_spot_queue && feeds::is_tradable_source(quote.source) && !quote.is_override && !quote.is_halted;
        if (collar_ref.is_positive() && (!quote.is_stale || real_offhours_quote || lmt_ref.has_value() || us_thin_ok || tw_disp_ok)) {
            const Px diff = raw > collar_ref ? raw - collar_ref : collar_ref - raw;
            if (core::checked_mul(diff.raw(), 4) > collar_ref.raw()) {  // |raw - ref| / ref > 25 %
                const std::int64_t tenths = core::mul_div_or_throw(diff.raw(), 1000, collar_ref.raw(), core::Round::HalfEven);
                throw EngineError("限價 " + cur + fmt2(raw) + " 偏離 " + sym + " 目前市價 " + cur + fmt2(collar_ref) + " 達 " +
                                  std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + "%（逾 25% 防胖手指上限），請確認標的與價格是否輸入正確");
            }
        }
        unit = round_market_price(ctx, raw, sym, req.action == core::Action::Buy ? core::Round::Floor : core::Round::Ceil, false, std::nullopt);
        if (prof.tw() && !will_queue) {
            const auto [ld, lu] = tw_price_limits(ctx, sym);
            if ((ld && ld->is_positive() && unit < *ld) || (lu && lu->is_positive() && unit > *lu)) {
                will_queue = true;  // Wave 2 (A9): outside today's band -> queued, placed the first day it is inside
                wait_code = "band_wait";
            }
        }
    } else if (tw_protective_mkt) {
        unit = best_open_marketable_price(ctx, sym, req.action, req.quantity, quote.price, 0, quote.price);
        if (!unit.is_positive()) {
            throw EngineError("無法計算台股零股／收盤集合競價之保護限價，請改用限價 ROD（未送出）");
        }
    } else if (req.action == core::Action::Buy && (prof.tw() || will_queue)) {
        // P1-5 / P0-7 (M4-Fix-1 P0-1) / off-hours best_open MKT: reserve today's CONTRACT limit-up in TW session,
        // or the queued order's gap-chase reserve bound off-hours (both TW & US)
        unit = will_queue ? queued_mkt_buy_reserve_price(ctx, sym, collar_ref, s) : tw_mkt_buy_reserve_price(ctx, sym);
        if (!unit.is_positive()) {
            if (prof.tw()) {
                throw EngineError("無法取得 " + sym + " 今日合約漲停價（無漲跌幅限制或合約尚未更新），台股市價買單無法安全圈存資金，請改用限價單");
            }
            unit = quote.price;
        }
    } else {
        unit = quote.price;
    }
    SpotSellPlan sell;
    if (req.action == core::Action::Sell) {
        sell = plan_spot_sell(ctx, req, sym, will_queue, tif);
        check_confirmed_split(req, sell);
        if (!sell.sufficient()) throw EngineError(sell.reason);
    }
    const bool deferred = sell.deferred.is_positive();
    const auto immediate = deferred ? sell.immediate : req.quantity;
    OrderKind submit_kind = req.order_type;
    Px submit_limit = req.order_type == OrderKind::Lmt ? unit : Px{};
    const bool odd_immediate = deferred && req.order_type == OrderKind::Mkt && immediate.count() % Shares::kTwLot != 0;
    if (odd_immediate) {
        unit = best_open_marketable_price(ctx, sym, req.action, immediate, quote.price, 0, quote.price);
        if (!unit.is_positive()) throw EngineError("無法計算台股零股保護限價，未送出本日委託。");
    }
    if (tw_protective_mkt || odd_immediate) {
        submit_kind = OrderKind::Lmt;
        if (immediate_tif(req.tif)) throw EngineError("IOC／FOK 不可改掛 ROD 保護限價，未送出委託。");
        submit_limit = unit;
    }
    if (prof.tw() && req.action == core::Action::Sell && !will_queue && immediate.is_positive()) {
        const ReserveResult rr = ensure_disposition_sell_reserve(ctx, sym, immediate);
        if (!rr.ok) throw EngineError(disposition_reserve_failed_text(sym, rr.message));
    }
    // Complete price/lot planning (which can fetch an odd-lot book) before committing either child.
    const auto legs = will_queue || !immediate.is_positive() ? std::vector<LegPlan>{}
        : plan_legs(ctx, req.action, immediate, sym, submit_limit, quote.price, tw_protective_mkt || odd_immediate);
    const auto split_window_changed = [&] {
        const auto current = ctx.session(&s);
        return !current.can_execute_rth_now || current.et_date_str != sess.et_date_str ||
               (current.is_preopen_auction && req.order_type == OrderKind::Mkt) ||
               closing_auction_block(ctx, req.order_type, tif, current).has_value();
    };
    if (deferred && split_window_changed())
        throw SplitPlanChanged("市場時段已變更，尚未建立委託。請重新整理並確認最新的拆單計畫。");
    Json scheduled;
    if (will_queue || deferred) {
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
            go.reserve_active_bots = true;
            const Money required = ctx.profile().tw() ? reserve_net : us_book.incremental(notional_2dp(unit, req.quantity), s);
            const CashGateResult g = evaluate_buy_cash_gate(ctx, required, go);
            if (!g.allowed) throw GateBlocked(g.block_code.value_or(BlockCode::InsufficientCash), g.reason);
        }
        storage::QueuedCompensationOrder c;
        c.id = new_id("comp-", 8);
        c.intent_id = c.id;
        c.intent_max_days = kManualIntentMaxDays;
        c.target_et_date = deferred ? sell.target_date : market::target_trading_date_for_session(sess, ctx.market());
        c.intent_origin_date = c.target_et_date;
        const bool is_best_open_mkt = req.order_type == OrderKind::Mkt;
        c.cap_mode = is_best_open_mkt ? storage::CapMode::BestOpen : storage::CapMode::Fixed;
        c.wait_code = deferred ? "t1_locked" : wait_code;
        c.source = storage::CompSource::Spot;
        c.bot_name = "手動現股交易";
        c.symbol = sym;
        c.action = req.action;
        c.order_type = req.order_type;
        c.leg_type = storage::LegType::Spot;
        c.quantity = deferred ? sell.deferred : req.quantity;
        c.budget_cap_usd = req.action == core::Action::Buy ? reserve_net : Money{};
        c.original_trigger_price = is_best_open_mkt ? r2(collar_ref.is_positive() ? collar_ref : quote.price) : unit;
        c.max_chase_pct = s.max_buy_gap_chase_pct;
        c.max_drop_pct = s.max_sell_gap_drop_pct;
        c.slippage_limit_pct = is_best_open_mkt ? Ratio::from_raw(25'000'000) : Ratio::from_raw(30'000'000);
        if (req.order_type == OrderKind::Lmt && req.action == core::Action::Buy) c.max_buy_limit_price = unit;
        if (req.order_type == OrderKind::Lmt && req.action == core::Action::Sell) c.min_sell_floor_price = unit;
        c.tif = tif;
        // A new T+1 split receipt retains the explicit ISO date that was confirmed in the preview.
        const auto sched_spot = scheduled_open(c, prof.tw(), ctx.now_ms(), sess.next_rth_exec_tw,
                                               deferred ? TwOpenDate::Iso : TwOpenDate::Relative);
        c.reason = is_best_open_mkt
                       ? (std::string("手動") + (req.action == core::Action::Buy ? "買進" : "賣出") + "預約市價單（" + sched_spot +
                          "，開盤後自動以當時最佳價成交）")
                       : (std::string("手動") + (req.action == core::Action::Buy ? "買進" : "賣出") + (prof.tw() ? "預約委託" : "預約開盤補償") +
                          "（" + sched_spot + "）");
        c.note = req.note;
        c.queued_session = std::string(core::to_string(sess.session));
        c.scheduled_open_tw = sched_spot;
        c.created_at = ctx.now_iso();
        Json result = Json::object();
        ctx.db().atomic([&] {
            ctx.db().save_compensation_order(c, ctx.now_iso());
            result["queued"] = true;
            result["wait_code"] = c.wait_code;
            if (deferred) {
                result["immediate_quantity"] = immediate.count();
                result["requested_quantity"] = req.quantity.count();
                result["t1_deferred_quantity"] = c.quantity.count();
                result["filled"] = false;
                result["execution_summary"] = execution_receipt(&ctx, {}, immediate, Json::array(), true).at("execution_summary");
            }
            result["intent_max_days"] = kManualIntentMaxDays;
            result["compensation"] = storage::codec::encode_comp(c);
            save_idem(ctx, req.idempotency_key, result);
        });
        ctx.touch();
        ctx.emit(make_event("compensation_queued", result["compensation"]));
        if (!deferred || !immediate.is_positive()) return result;
        if (split_window_changed()) {
            const auto blocked = Json::array({Json{{"quantity", immediate.count()}, {"block_code", "market_closed"},
                {"reason", "市場時段已變更，本日委託未送出。"}}});
            auto receipt = execution_receipt(&ctx, {}, immediate, blocked, true);
            receipt["blocked"] = blocked;
            receipt["definitely_unsent"] = true;
            include_deferred(receipt, result);
            save_idem(ctx, req.idempotency_key, receipt);
            return receipt;
        }
        scheduled = std::move(result);
    }
    storage::OrderRecord base;
    base.leg_type = storage::LegType::Spot;
    base.bot_name = "手動現股交易";
    base.symbol = sym;
    base.action = req.action;
    if (deferred) base.submitted_et_date = sess.et_date_str;
    base.order_type = submit_kind;
    base.tif = tif;
    if (tw_protective_mkt || odd_immediate) {
        base.mkt_reprice_anchor_price = quote.price;
        base.reprice_attempts = 0;
    }
    base.note = std::string(core::text::py_strip(req.note));
    Json result = submit_split_order(ctx, gw, base, legs, OrderOrigin::Spot, req.idempotency_key, {}, deferred);
    if (deferred) include_deferred(result, scheduled);
    // The deferred reservation and its replay record were committed together. Optional note/cache updates
    // must not replace the receipt of an order that already reached the ledger.
    try {
        if (legs.size() == 1) annotate_single_spot_note(ctx, result, base.note);
        if (deferred || (result.value("partial_failure", false) && !result.at("blocked").empty()))
            save_idem(ctx, req.idempotency_key, result);
    } catch (const std::exception&) {
        result["message"] = "委託已記錄，附註或回執更新未完成。請核對委託紀錄，切勿重複送單。";
    }
    return result;
}

Json execute_queued_spot(EngineContext& ctx, OrderGateway& gw, const std::string& comp_id) {
    const storage::AppSettings s = ctx.settings();
    if (ctx.kill().latched() || ctx.kill().is_active(s.kill_switch)) {
        throw GateBlocked(BlockCode::KillSwitch, "全域急停（Kill Switch）已開啟，暫停執行預約現股委託");
    }
    if (!ctx.recovery_complete()) throw EngineError("系統開機對帳尚未完成，暫停執行預約現股委託");
    auto c = ctx.db().get_compensation_order(comp_id);
    if (!c || c->source != storage::CompSource::Spot) throw EngineError("找不到排隊中的手動現股委託");
    if (rejection_cooling_down(ctx, *c)) throw EngineError("拒單重試冷卻中，請稍後再試。");
    if (before_deferred_exit(ctx, *c))
        throw EngineError("今日買進股數須等到次一交易日 " + tw_comp_open_time(*c) + " 才可送出。");
    if (ctx.profile().tw() && ctx.session(&s).is_preopen_auction && c->order_type == OrderKind::Mkt)
        throw EngineError("台股市價委託須等到 09:00 首筆成交後才可送出。");
    if (!claim_active_compensation(ctx, comp_id)) throw EngineError("此預約委託目前不在排隊狀態");
    c = ctx.db().get_compensation_order(comp_id);
    feeds::Quote q;
    try {
        q = ctx.broker().get_quote(c->symbol);
    } catch (const std::exception&) {
        q = feeds::Quote{};
    }
    const market::MarketSessionInfo sess = ctx.session(&s);
    const bool buy = c->action == core::Action::Buy;
    Px ref;
    if (ctx.profile().tw() && sess.is_preopen_auction) {
        Px pre_ref;
        try {
            pre_ref = ctx.broker().get_reference_price(c->symbol).value_or(Px{});
        } catch (const std::exception&) {
            pre_ref = Px{};
        }
        if (!q.is_halted && (pre_ref.is_positive() || ctx.profile().paper)) {
            ref = pre_ref.is_positive() ? pre_ref : (q.prev_close.is_positive() ? q.prev_close : q.price);
        }
    } else {
        const bool q_ok =
            q.price.is_positive() && !q.is_halted && !q.display_only && !q.is_simtrade &&
            (buy ? ((quote_tradable(ctx, q, sess.is_rth) && (!sess.is_rth || us_trigger_grade(ctx, q, sess))) ||
                    (sess.is_rth && us_thin_rth_tradable(ctx, q, sess)))
                 : (quote_exit_tradable(ctx, q, sess) && (!sess.is_rth || us_exit_trigger_grade(ctx, q, sess))));
        if (q_ok) ref = q.price;
    }
    Px limit;
    const bool is_best_open = c->cap_mode == storage::CapMode::BestOpen;
    Shares exec_qty = c->planned_exec_qty.value_or(c->quantity);
    const auto exec_tif = normalize_tif_for_market(ctx.market(), c->tif);
    if (is_best_open && ref.is_positive()) {
        limit = best_open_marketable_price(ctx, c->symbol, c->action, exec_qty, ref, 0, ref);
        if (buy && limit.is_positive()) {
            ReservationExclusions ex;
            ex.comp_ids.insert(c->id);
            UsBuyBook us_book;
            const BuyReservations pre_res = buy_reservations(ctx, s, ex, true, &us_book);
            const Money open_buy_gross = pre_res.open_buy_gross;
            FeeArgs fa;
            fa.extra_monthly_volume = open_buy_gross;
            fa.order_type = core::OrderType::Lmt;
            fa.tif = to_core_tif(exec_tif);
            const Money reserve_net = ctx.profile().tw() ? buy_cash_reserve_net(ctx, exec_qty, limit, c->symbol, fa, s)
                                                        : us_book.incremental(notional_2dp(limit, exec_qty), s);
            CashGateOptions go;
            go.ex = ex;
            go.symbol = c->symbol;
            go.notify_on_block = false;
            go.read_only = true;
            go.precomputed_reservations = pre_res;
            go.reserve_active_bots = true;
            const CashGateResult gate = evaluate_buy_cash_gate(ctx, reserve_net, go);
            if (!gate.allowed && gate.block_code == BlockCode::InsufficientCash) {
                const Shares max_aff = max_buyable_shares(ctx, limit, gate.effective_free, gate.buffer_pct, open_buy_gross, c->symbol, s, &us_book);
                if (max_aff.is_positive() && max_aff < exec_qty) exec_qty = max_aff;
            }
        }
    } else if (c->order_type == OrderKind::Lmt) {
        limit = buy ? c->max_buy_limit_price.value_or(c->original_trigger_price) : c->min_sell_floor_price.value_or(c->original_trigger_price);
    } else if (ref.is_positive()) {
        limit = round_market_price(ctx, scaled(ref, buy ? c->max_chase_pct : c->max_drop_pct, buy), c->symbol,
                                   buy ? core::Round::Floor : core::Round::Ceil, true, c->action);
        if (buy && c->max_buy_limit_price && c->max_buy_limit_price->is_positive()) limit = core::min_of(limit, *c->max_buy_limit_price);
    }
    Json result = Json::object();
    if ((exec_tif == TifType::Ioc || exec_tif == TifType::Fok) &&
        (exec_qty.count() % Shares::kTwLot || sess.is_closing_auction)) {
        set_comp_status(*c, core::CompStatus::Failed);
        c->resolution_note = "零股或收盤集合競價不支援 IOC／FOK，未送單。請改選 ROD 或盤中整股。";
        c->resolved_at = ctx.now_iso();
        ctx.db().save_compensation_order(*c, ctx.now_iso());
        ctx.touch();
        throw EngineError(c->resolution_note);
    }
    if (ctx.profile().tw() && buy && disposition_blocks_buy(ctx, c->symbol, exec_qty)) {
        // M4-Fix-2 P1-21: the buy intent waits for the disposition hold to clear (never reserve_earmarking)
        set_comp_status(*c, core::CompStatus::Queued);
        c->wait_code = "disposition_buy_hold";
        c->resolution_note = c->symbol + " 為需預收款之處置股，暫停買進（意圖保留，解除處置後自動恢復）";
        ctx.db().save_compensation_order(*c, ctx.now_iso());
        ctx.touch();
        result["requeued"] = true;
        result["wait_code"] = c->wait_code;
        return result;
    }
    if (ctx.profile().tw() && !buy && limit.is_positive()) {
        const ReserveResult rr = ensure_disposition_sell_reserve(ctx, c->symbol, exec_qty);
        if (!rr.ok) {  // M4-Fix-2 P1-21: nothing is sent; the intent retries in 2 minutes
            set_comp_status(*c, core::CompStatus::Queued);
            c->wait_code = "disposition_reserve_failed";
            c->retry_count += 1;
            c->next_retry_at = core::format_iso_utc(ctx.now_ms() + 120'000);
            c->resolution_note = disposition_reserve_failed_text(c->symbol, rr.message) + "（意圖保留，2 分鐘後自動重試）";
            ctx.db().save_compensation_order(*c, ctx.now_iso());
            ctx.touch();
            result["requeued"] = true;
            result["wait_code"] = c->wait_code;
            return result;
        }
    }
    if (!limit.is_positive()) {
        set_comp_status(*c, core::CompStatus::Queued);
        c->next_retry_at = core::format_iso_utc(ctx.now_ms() + 60'000);
        c->resolution_note = "開盤參考價暫無法取得，稍後重試";
        ctx.db().save_compensation_order(*c, ctx.now_iso());
        result["requeued"] = true;
        return result;
    }
    storage::OrderRecord base;
    base.leg_type = storage::LegType::Spot;
    base.bot_name = (c->bot_name && !c->bot_name->empty()) ? *c->bot_name : std::string("手動現股交易");
    base.comp_id = c->id;
    base.symbol = c->symbol;
    base.action = c->action;
    base.order_type = OrderKind::Lmt;
    base.tif = exec_tif;
    if (is_best_open && !immediate_tif(exec_tif) && ref.is_positive()) {
        base.mkt_reprice_anchor_price = ref;
        base.reprice_attempts = 0;
    }
    base.note = c->reason;
    const auto legs = plan_legs(ctx, c->action, exec_qty, c->symbol, limit, ref, is_best_open);
    result = submit_split_order(ctx, gw, base, legs, OrderOrigin::Compensation, "", c->id);
    const auto sent = result.value("sent_quantity", std::int64_t{0});
    const bool unknown = result.value("unknown", false);
    const auto& cats = result.contains("rejected_categories") ? result["rejected_categories"] : Json::array();
    if (unknown) {
        set_comp_status(*c, core::CompStatus::Failed);
        c->wait_code = "unknown_reconcile";
        c->planned_exec_qty = exec_qty;
        c->resolution_note = sent > 0
                                 ? ("已送出 " + std::to_string(sent) + " 股，其餘拆單狀態不明（已鎖定待券商 API 自動對帳）")
                                 : "預約委託送出狀態不明（已鎖定待券商 API 自動對帳，不重送）";
        c->resolved_at = ctx.now_iso();
    } else if (sent > 0) {
        (void)finalize_executed_with_shortfall(ctx, *c, exec_qty, Shares::of(sent),
                                               "已送出 " + std::to_string(sent) + " 股", false, {}, true);
    } else if (!cats.empty()) {
        const auto cat = core::parse_enum<core::RejectCategory>(cats.front().get<std::string>()).value_or(core::RejectCategory::Other);
        const auto message = result.value("message", std::string("券商拒單"));
        if (!requeue_after_broker_reject(ctx, *c, message, c->action, cat, is_protective_t3(*c))) {
            set_comp_status(*c, core::CompStatus::Failed);
            c->resolution_note = message;
            c->resolved_at = ctx.now_iso();
        }
    } else {
        constexpr std::int64_t delay = 60;
        set_comp_status(*c, core::CompStatus::Queued);
        c->retry_count += 1;
        c->next_retry_at = core::format_iso_utc(ctx.now_ms() + delay * core::kMsPerSecond);
        c->resolution_note = result.value("message", std::string("暫時無法送出，稍後重試"));
    }
    ctx.db().save_compensation_order(*c, ctx.now_iso());
    ctx.touch();
    result["compensation"] = storage::codec::encode_comp(*c);
    ctx.emit(make_event("compensation_processed", result));
    return result;
}

std::vector<Json> execute_due_spot_intents(EngineContext& ctx, OrderGateway& gw) {
    std::vector<Json> out;
    if (ctx.kill().latched() || ctx.kill().is_active() || !ctx.recovery_complete()) return out;
    const auto sess = ctx.session();
    const std::int64_t now = ctx.now_ms();
    for (const auto& c : ctx.db().list_compensation_orders(std::string("queued"))) {
        if (c.source != storage::CompSource::Spot) continue;
        if (c.target_et_date && !sess.et_date_str.empty() && *c.target_et_date > sess.et_date_str) continue;
        if (c.next_retry_at) {
            const auto t = core::parse_iso8601_utc_ms(*c.next_retry_at, core::NaiveTz::Utc);
            if (t && *t > now) continue;
        }
        try {
            out.push_back(execute_queued_spot(ctx, gw, c.id));
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Warn, "spot_intent_failed", {{"comp_id", c.id}, {"error", std::string(e.what())}});
        }
    }
    return out;
}

storage::QueuedCompensationOrder cancel_compensation_order(EngineContext& ctx, const std::string& comp_id) {
    auto c = ctx.db().get_compensation_order(comp_id);
    if (!c) throw EngineError("找不到排隊補償單");
    // D04-P1-3: never directly cancel a Processing comp without checking for an in-flight broker order (prevents
    // orphaned live broker orders during crash-restart recovery windows).
    if (c->status == core::CompStatus::Processing) {
        if (auto existing = find_existing_comp_order(ctx, comp_id)) {
            finalize_with_existing_order(ctx, *c, *existing);
            throw EngineError("預約單已產生委託，這次操作未撤單或解除圈存。請至委託紀錄核對成交，必要時撤銷剩餘股數。");
        }
        throw EngineError("預約單正在送出，尚無法確認是否已掛單。暫不取消或解除圈存，系統會自動對帳，請稍後至委託紀錄確認。");
    }
    if (!core::can_transition(c->status, core::CompStatus::CancelledUser) || c->status == core::CompStatus::CancelledUser) {
        throw EngineError("預約單已結束或轉為委託，無法直接取消。本次未更動帳款，請至委託紀錄核對成交及掛單。");
    }
    c->status = core::CompStatus::CancelledUser;
    c->resolution_note = "使用者取消";
    c->resolved_at = ctx.now_iso();
    const bool rebalance_sale = c->source == storage::CompSource::CustomEtf && c->action == core::Action::Sell &&
                                c->etf_trade_action == storage::EtfTradeAction::Rebalance;
    ctx.db().atomic([&] {
        storage::retire_etf_remainder(ctx.db(), *c, ctx.now_iso());
        if (c->source == storage::CompSource::Bot) {
            const auto hold = hold_bot_leg_after_user_cancel(ctx, c->bot_id, c->leg_type, c->leg_index, c->cycle_count, c->symbol);
            if (hold) c->resolution_note += "；機器人於 " + *hold + " 交易日結束前不會自動重排此批";
            if (c->custom_etf_id && c->bot_id && c->etf_basket_id && c->is_gap_fill && c->action == core::Action::Buy) {
                auto bot = ctx.db().get_bot(*c->bot_id);
                if (bot && bot->custom_etf_id == c->custom_etf_id && (!c->cycle_count || c->cycle_count == bot->cycle_count)) {
                    const auto basket = etf::find_basket(*bot, c->leg_type, c->leg_index);
                    if (basket && basket->basket_id() == c->etf_basket_id) {
                        for (auto& leg : basket->legs()) {
                            if (leg.symbol != c->symbol) continue;
                            leg.planned_shares = max_shares(leg.filled_shares, leg.planned_shares - c->quantity);
                            ctx.db().set_kv("etf_gap_cancelled:" + *c->etf_basket_id, "1", ctx.now_iso());
                            c->resolution_note = "已取消此批 " + c->symbol + " 補買 " + fmt_qty(c->quantity) + " 股，後續交易日不會自動重排補買";
                        }
                        etf::refresh_basket_status(ctx, *bot);
                        ctx.db().save_bot(*bot, ctx.now_iso());
                    }
                }
            }
        }
        ctx.db().save_compensation_order(*c, ctx.now_iso());
        if (rebalance_sale) etf::cancel_rebalance_buys(ctx, *c, core::CompStatus::CancelledUser);
    });
    if (c->custom_etf_id && c->bot_id) etf::refresh_etf_bot(ctx, *c->bot_id);
    if (c->action == core::Action::Buy || rebalance_sale) notify_local_buy_reservation_released(ctx);
    ctx.touch();
    ctx.emit(make_event("compensation_cancelled", storage::codec::encode_comp(*c)));
    return *c;
}

}  // namespace gt::engine
