// GridTrader route C - M4-C2 read-only previews (see previews.hpp).
#include "engine/us_fee_timeline.hpp"
#include "engine/tw_schedule.hpp"
#include "engine/previews.hpp"

#include "core/civil_time.hpp"
#include "engine/bot_rules.hpp"
#include "engine/calculator.hpp"
#include "engine/cash_gate.hpp"
#include "engine/comp_exec.hpp"
#include "engine/etf/etf_bot_plan.hpp"
#include "engine/manual_orders.hpp"
#include "engine/order_gateway.hpp"
#include "engine/order_guards.hpp"
#include "engine/reservations.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "market/fees_tw.hpp"
#include "market/fees_us.hpp"
#include "storage/codec_bot.hpp"

#include <algorithm>

namespace gt::engine {
namespace {

using storage::OrderKind;
constexpr std::int64_t kE8 = 100'000'000;

Json ratio_num(Ratio r) { return storage::codec::raw_to_json(r.raw(), Ratio::kDecimals); }

// ------------------------------------------------------------------------------------------- fee breakdown
struct FeeView {
    Json json;
    Money net_settlement;
    Money cash_delta;
    Money gross, commission, tax, total_fees;
};

FeeView compute_fees(EngineContext& ctx, core::Action action, Shares qty, Px price, const std::string& symbol, const FeeArgs& args,
                     const storage::AppSettings& st) {
    // Same parameter mapping as EngineContext::calc_fees (the preview needs the FULL FeeBreakdown, not FeeQuote).
    FeeView v;
    Json j = Json::object();
    j["action"] = std::string(core::to_string(action));
    if (ctx.market() == core::Market::TW) {
        market::TwFeeParams p;
        p.fee_discount = st.tw_fee_discount;
        p.odd_lot_min_fee = st.tw_odd_lot_min_fee_twd;
        p.common_lot_min_fee = st.tw_common_lot_min_fee_twd;
        p.stock_tax_rate_pct = st.tw_stock_tax_rate_pct;
        p.etf_tax_rate_pct = st.tw_etf_tax_rate_pct;
        const auto b = market::compute_tw_order_fees(action, qty, price, symbol, p, args.order_type, args.tif, args.actual_lot);
        j["quantity"] = b.quantity.count();
        j["unit_price"] = px_json(b.unit_price);
        j["gross_order_value_usd"] = money_json(b.gross.money());
        j["applied_fee_rate_pct"] = ratio_num(b.applied_fee_rate_pct);
        j["is_overflow_rate"] = false;
        j["monthly_used_before_usd"] = money_json(Money{});
        j["monthly_used_after_usd"] = money_json(Money{});
        j["monthly_cap_usd"] = money_json(Money{});
        j["commission_usd"] = money_json(b.commission.money());
        j["taf_fee_usd"] = money_json(Money{});
        j["sec_fee_usd"] = money_json(Money{});
        j["tax_usd"] = money_json(b.tax.money());
        j["currency"] = "TWD";
        Json legs = Json::array();
        if (b.strategy) {
            j["tw_lot_strategy"] = std::string(market::to_string(*b.strategy));
            j["tw_lot_summary_zh"] = b.lot_summary_zh;
            for (const auto& l : b.legs) {
                Json lj = Json::object();
                lj["quantity"] = l.quantity.count();
                lj["order_lot"] = std::string(core::to_string(l.lot));
                lj["commission_twd"] = money_json(l.commission);
                lj["tax_twd"] = money_json(l.tax);
                lj["total_fees_twd"] = money_json(l.total_fees);
                legs.push_back(std::move(lj));
            }
        } else {
            j["tw_lot_strategy"] = nullptr;
            j["tw_lot_summary_zh"] = nullptr;
        }
        j["tw_saved_fee_twd"] = money_json(Money{});
        j["tw_legs"] = std::move(legs);
        j["total_fees_usd"] = money_json(b.total_fees.money());
        j["net_settlement_usd"] = money_json(b.net_settlement.money());
        j["cash_delta_usd"] = money_json(b.cash_delta.money());
        j["warning"] = nullptr;
        v.gross = b.gross.money();
        v.commission = b.commission.money();
        v.tax = b.tax.money();
        v.total_fees = b.total_fees.money();
        v.net_settlement = b.net_settlement.money();
        v.cash_delta = b.cash_delta.money();
    } else {
        market::UsFeeParams p;
        const Money base = args.monthly_base ? *args.monthly_base : ctx.monthly_volume(args.exclude_order_id);
        p.monthly_used_before = base + max_money(args.extra_monthly_volume, Money{});
        p.monthly_cap = st.monthly_fee_cap_usd;
        p.promo_fee_rate_pct = st.fee_rate_pct;
        p.overflow_fee_rate_pct = st.overflow_fee_rate_pct;
        p.overflow_min_fee = st.overflow_min_fee_usd;
        p.taf_per_share = st.taf_fee_per_share_usd;
        p.taf_max = st.taf_max_fee_usd;
        p.sec_rate_per_million = st.sec_fee_rate_per_million;
        const auto b = market::compute_us_order_fees(action, qty, price, p);
        j["quantity"] = b.quantity.count();
        j["unit_price"] = px_json(b.unit_price);
        j["gross_order_value_usd"] = money_json(b.gross.money());
        j["applied_fee_rate_pct"] = ratio_num(b.applied_fee_rate_pct);
        j["is_overflow_rate"] = b.is_overflow_rate;
        j["monthly_used_before_usd"] = money_json(b.monthly_used_before.money());
        j["monthly_used_after_usd"] = money_json(b.monthly_used_after.money());
        j["monthly_cap_usd"] = money_json(b.monthly_cap.money());
        j["commission_usd"] = money_json(b.commission.money());
        j["taf_fee_usd"] = money_json(b.taf_fee.money());
        j["sec_fee_usd"] = money_json(b.sec_fee.money());
        j["tax_usd"] = money_json(Money{});
        j["currency"] = "USD";
        j["tw_lot_strategy"] = nullptr;
        j["tw_lot_summary_zh"] = nullptr;
        j["tw_saved_fee_twd"] = money_json(Money{});
        j["tw_legs"] = Json::array();
        j["total_fees_usd"] = money_json(b.total_fees.money());
        j["net_settlement_usd"] = money_json(b.net_settlement.money());
        j["cash_delta_usd"] = money_json(b.cash_delta.money());
        j["warning"] = b.warning ? Json(*b.warning) : Json(nullptr);
        v.gross = b.gross.money();
        v.commission = b.commission.money();
        v.total_fees = b.total_fees.money();
        v.net_settlement = b.net_settlement.money();
        v.cash_delta = b.cash_delta.money();
    }
    v.json = std::move(j);
    return v;
}

// max_buyable_shares is defined below in gt::engine (shared with comp_exec / spot_orders).

// _queued_mkt_buy_reserve_price: order_gateway.hpp (M4-Fix-1 P0-1 shares it with the spot order path).

Json tranches_json(const std::vector<storage::TrancheState>& v) {
    Json a = Json::array();
    for (const auto& t : v) a.push_back(storage::codec::encode_tranche(t));
    return a;
}

Json tiers_json(const std::vector<storage::TakeProfitTierState>& v) {
    Json a = Json::array();
    for (const auto& t : v) a.push_back(storage::codec::encode_tier(t));
    return a;
}

void check_plan_shape(const PreviewBotRequest& req) {  // models.PreviewBotRequest.check_preview_params
    if (req.tranche_weights.empty() || req.tranche_weights.size() != req.buy_drops_pct.size()) {
        throw EngineError("分批權重與下跌觸發百分比數量必須一致且至少 1 批");
    }
    Ratio sum;
    bool negative = false;
    for (const Ratio w : req.tranche_weights) {
        negative = negative || w.is_negative();
        sum += w;
    }
    if (negative || !sum.is_positive()) throw EngineError("分批資金權重不可為負數，且總和必須大於 0");
}

// etf_bot._preview_etf_bot
Json preview_etf_bot(EngineContext& ctx, const PreviewBotRequest& req) {
    const storage::CustomEtf etf_def = etf::load_bot_etf(ctx, req.custom_etf_id.value_or(""));
    const etf::EtfMarket m = etf::snapshot_market(ctx, etf_def);
    if (!m.nav_ok) throw EngineError("自組 ETF " + etf_def.ticker + " 目前無法試算：" + m.nav_reason);
    Px ref_high = m.nav;
    try {
        ref_high = etf::etf_reference_high(ctx, etf_def, m, req.reference_high);
    } catch (const EngineError&) {
        if (req.anchor_mode == storage::AnchorMode::SwingHigh) throw;
        ref_high = m.nav;
    }
    const Px nav = (req.current_price && req.current_price->is_positive()) ? *req.current_price : m.nav;
    std::map<std::string, Px> prices = m.prices;
    if (nav != m.nav) {
        for (auto& [sym, p] : prices) p = Px::from_raw(core::mul_div_or_throw(p.raw(), nav.raw(), m.nav.raw(), core::Round::HalfEven));
    }
    etf::TranchePlanArgs a;
    a.budget = req.budget_usd;
    a.weights = req.tranche_weights;
    a.drops = req.buy_drops_pct;
    a.anchor_mode = req.anchor_mode;
    a.reference_high = ref_high;
    a.slippage_pct = req.slippage_limit_pct;
    const etf::TranchePlanResult plan = etf::plan_etf_tranches(ctx, etf_def.constituents, prices, nav, a);
    const Ratio fee_rate = calc::effective_buy_fee_rate(ctx.market(), ctx.settings());
    Money deployed_raw;
    std::int64_t units_e8 = 0;  // sum of gross / min(trigger, nav) at 1e-8 (the fills_etf.cpp unit convention)
    Shares total;
    for (const auto& t : plan.tranches) {
        Money gross;
        for (const auto& l : t.etf_legs) gross = gross + core::notional(l.est_price, l.planned_shares);
        deployed_raw = deployed_raw + gross;
        total = total + t.planned_shares;
        const Px p = core::min_of(t.trigger_price, nav);
        if (t.trigger_price.is_positive() && p.is_positive()) {
            units_e8 = core::checked_add(units_e8, core::mul_div_or_throw(gross.raw(), kE8, p.raw(), core::Round::HalfEven));
        }
    }
    const Money deployed = r2(deployed_raw);
    const Px blended = units_e8 > 0 ? Px::from_raw(core::checked_mul(
                                          core::mul_div_or_throw(deployed.raw(), kE8, core::checked_mul(units_e8, 100), core::Round::HalfEven), 100))
                                    : Px{};
    const Money fees = mul_frac_2dp(deployed, fee_rate.raw(), Ratio::kScale);
    const bool deep = req.anchor_mode == storage::AnchorMode::DeepDip;
    const std::size_t n_cand = deep ? std::min<std::size_t>(1, plan.tranches.size()) : plan.tranches.size();
    Json immediate = Json::array();
    Money imm_cost;
    for (std::size_t i = 0; i < n_cand; ++i) {
        const auto& t = plan.tranches[i];
        if (!t.planned_shares.is_positive() || nav > t.trigger_price) continue;
        immediate.push_back(t.index);
        for (const auto& l : t.etf_legs) imm_cost = imm_cost + l.est_cost_usd;
    }
    const auto tiers = [&](Shares shares, Px avg) {
        calc::TpTierInput in{shares, avg, req.tp1_pct, req.tp2_pct, req.trailing_stop_pct, Px{}, false, nullptr, core::Market::US, ""};
        auto v = calc::compute_tp_tiers(in);
        etf::label_etf_tiers(v);
        return tiers_json(v);
    };
    Json shortfalls = Json::array();
    for (const auto& s : plan.shortfalls) shortfalls.push_back(etf::shortfall_json(s));
    Json j = Json::object();
    j["is_custom_etf"] = true;
    j["custom_etf_id"] = etf_def.id;
    j["etf_ticker"] = etf_def.ticker;
    j["etf_name"] = etf_def.name;
    j["budget_sufficient"] = plan.shortfalls.empty();
    j["min_budget_usd"] = money_json(plan.min_budget);
    j["budget_shortfalls"] = std::move(shortfalls);
    j["immediate_tranches"] = std::move(immediate);
    j["immediate_cost_usd"] = money_json(r2(imm_cost));
    j["untradable_reason"] = plan.shortfalls.empty() ? std::string() : etf::budget_error(ctx, etf_def.ticker, plan.shortfalls, plan.min_budget);
    j["current_price"] = px_json(r2(nav));
    j["reference_high"] = px_json(r2(core::max_of(ref_high, nav)));
    j["tranches"] = tranches_json(plan.tranches);
    j["total_planned_shares"] = total.count();
    j["total_deployed_usd"] = money_json(deployed);
    j["total_estimated_fee_usd"] = money_json(fees);
    j["leftover_cash_usd"] = money_json(r2(max_money(req.budget_usd - deployed - fees, Money{})));
    j["blended_avg_cost_all_filled"] = px_json(blended);
    const auto& t1 = plan.tranches.front();
    j["tp_preview_after_t1"] = tiers(t1.planned_shares, t1.trigger_price);
    j["tp_preview_all_filled"] = tiers(total, blended);
    return j;
}

}  // namespace

// _ensure_live_52w_reference (R2-P1-1 / CRO-P1-04): borrow live 52W high from free feed when broker snapshot omits it.
feeds::Quote ensure_live_52w_reference(EngineContext& ctx, const std::string& sym, feeds::Quote q) {
    if (ctx.profile().paper || q.high_52w_is_live || ctx.market_data() == nullptr) return q;
    feeds::Quote base;
    try {
        base = ctx.market_data()->get_raw_quote_no_override(sym);
    } catch (const std::exception&) {
        return q;
    }
    if (base.high_52w_is_live && base.source != feeds::QuoteSource::Snapshot && base.high_52w.is_positive()) {
        q.high_52w = r2(core::max_of(base.high_52w, q.price));
        q.low_52w = r2(base.low_52w.is_positive() ? core::min_of(base.low_52w, q.price) : q.price);
        q.drawdown_pct = q.high_52w.is_positive() ? feeds::pct_change(q.price, q.high_52w) : Ratio{};
        q.prev_close = base.prev_close;
        q.high_52w_is_live = true;
    }
    return q;
}

Shares max_buyable_shares(EngineContext& ctx, Px unit, Money free_cash, Ratio buf_pct, Money other_open_buy_gross,
                          const std::string& symbol, const storage::AppSettings& s, const UsBuyBook* us_book) {
    if (!unit.is_positive() || !free_cash.is_positive()) return Shares{};
    const Ratio buf = core::max_of(buf_pct, Ratio{});
    std::int64_t hi = core::div_round_or_throw(free_cash.raw(), core::max_of(unit, Px::from_raw(100)).raw(), core::Round::Floor);
    if (hi <= 0) return Shares{};
    FeeArgs fa;  // LMT / ROD, the month's volume read once
    fa.extra_monthly_volume = other_open_buy_gross;
    if (ctx.market() == core::Market::US && !us_book) fa.monthly_base = ctx.monthly_volume();
    std::int64_t lo = 0;
    while (lo < hi) {
        const std::int64_t mid = lo + (hi - lo + 1) / 2;
        const Money res_net = us_book && !ctx.profile().tw() ? us_book->incremental(notional_2dp(unit, Shares::of(mid)), s)
                                                           : buy_cash_reserve_net(ctx, Shares::of(mid), unit, symbol, fa, s);
        if (with_pct_2dp(res_net, buf) <= free_cash) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return Shares::of(lo);
}

Json quote_json(const feeds::Quote& q) {
    Json j = Json::object();
    j["symbol"] = q.symbol;
    j["price"] = px_json(q.price);
    j["prev_close"] = px_json(q.prev_close);
    j["change_pct"] = ratio_num(q.change_pct);
    j["high_52w"] = px_json(q.high_52w);
    j["low_52w"] = px_json(q.low_52w);
    j["drawdown_pct"] = ratio_num(q.drawdown_pct);
    j["timestamp"] = core::format_iso_utc(q.ts_utc_ms);
    j["source"] = std::string(feeds::to_string(q.source));
    j["is_override"] = q.is_override;
    j["is_stale"] = q.is_stale;
    j["high_52w_is_live"] = q.high_52w_is_live;
    j["extended_price"] = q.extended_price ? px_json(*q.extended_price) : Json(nullptr);
    j["extended_change_pct"] = q.extended_change_pct ? ratio_num(*q.extended_change_pct) : Json(nullptr);
    switch (q.extended_session) {
        case feeds::ExtendedSession::None: j["extended_session"] = nullptr; break;
        case feeds::ExtendedSession::Pre: j["extended_session"] = "pre"; break;
        case feeds::ExtendedSession::Post: j["extended_session"] = "post"; break;
    }
    j["extended_hours_supported"] = q.extended_hours_supported;
    j["rth_session_ready"] = q.rth_session_ready;
    j["is_halted"] = q.is_halted;
    j["split_adjusted_through_date"] = q.split_adjusted_through_date;
    return j;
}

Json fee_breakdown_json(EngineContext& ctx, core::Action action, Shares qty, Px price, const std::string& symbol, const FeeArgs& args,
                        const storage::AppSettings& s) {
    return compute_fees(ctx, action, qty, price, symbol, args, s).json;
}

Json preview_bot(EngineContext& ctx, const PreviewBotRequest& req) {
    if (req.custom_etf_id && !req.custom_etf_id->empty()) {
        check_plan_shape(req);
        return preview_etf_bot(ctx, req);
    }
    check_plan_shape(req);
    const std::string sym = validate_symbol_for_market(ctx.market(), req.symbol);
    feeds::Quote q = ctx.broker().get_quote(sym);
    const bool has_ref = req.reference_high && req.reference_high->is_positive();
    const bool needs_live_52w = req.anchor_mode == storage::AnchorMode::SwingHigh;
    if (!ctx.profile().paper && !has_ref) {
        q = ensure_live_52w_reference(ctx, sym, q);
        if (needs_live_52w && (!q.high_52w_is_live || !q.high_52w.is_positive())) {
            throw EngineError("暫時無法取得 " + sym + " 的即時 52 週高點，因此「52W 高點回檔」模式暫無法自動試算；"
                              "行情恢復後將自動解除，您也可改用「深跌階梯加碼」模式或手動輸入參考高點");
        }
    }
    const Px cur_px = (req.current_price && req.current_price->is_positive()) ? *req.current_price : q.price;
    const Px auto_ref = (q.high_52w_is_live && q.high_52w.is_positive()) ? core::max_of(q.high_52w, cur_px) : cur_px;
    calc::PreviewInput in;
    in.plan.budget = req.budget_usd;
    in.plan.tranche_weights = req.tranche_weights;
    in.plan.buy_drops_pct = req.buy_drops_pct;
    in.plan.anchor_mode = req.anchor_mode;
    in.plan.reference_high = has_ref ? *req.reference_high : (ctx.profile().paper ? q.high_52w : auto_ref);
    in.plan.current_price = cur_px;
    in.plan.fee_rate = calc::effective_buy_fee_rate(ctx.market(), ctx.settings());
    in.plan.market = ctx.market();
    in.plan.symbol = sym;
    in.tp1_pct = req.tp1_pct;
    in.tp2_pct = req.tp2_pct;
    in.trailing_stop_pct = req.trailing_stop_pct;
    const calc::Preview p = calc::estimate_preview(in);
    Json j = Json::object();
    j["immediate_tranches"] = p.immediate_tranches;
    j["immediate_cost_usd"] = money_json(p.immediate_cost);
    j["untradable_reason"] = p.untradable_reason;
    j["current_price"] = px_json(p.current_price);
    j["reference_high"] = px_json(p.reference_high);
    j["tranches"] = tranches_json(p.tranches);
    j["total_planned_shares"] = p.total_planned_shares.count();
    j["total_deployed_usd"] = money_json(p.total_deployed);
    j["total_estimated_fee_usd"] = money_json(p.total_estimated_fee);
    j["leftover_cash_usd"] = money_json(p.leftover_cash);
    j["blended_avg_cost_all_filled"] = px_json(p.blended_avg_cost_all_filled);
    j["tp_preview_after_t1"] = tiers_json(p.tp_preview_after_t1);
    j["tp_preview_all_filled"] = tiers_json(p.tp_preview_all_filled);
    return j;
}

Json preview_spot_order(EngineContext& ctx, const ManualOrderRequest& req) {
    const storage::AppSettings s = ctx.settings();
    const AccountProfile& prof = ctx.profile();
    const std::string sym = validate_symbol_for_market(ctx.market(), req.symbol);
    const storage::TifType tif = normalize_tif_for_market(ctx.market(), req.tif);
    const feeds::Quote quote = ctx.broker().get_quote(sym);
    const bool buy = req.action == core::Action::Buy;
    const market::MarketSessionInfo sess = ctx.session(&s);
    const bool preopen_spot = prof.tw() && sess.is_preopen_auction;
    bool will_queue = req.queue_for_open || ctx.must_queue_for_rth(sess, s) || (preopen_spot && req.order_type == OrderKind::Mkt);
    const bool whole = req.quantity.count() % Shares::kTwLot == 0;
    const bool tw_protective_mkt =
        prof.tw() && !will_queue && req.order_type == OrderKind::Mkt && (!whole || sess.is_closing_auction);
    Px unit;
    if (req.order_type == OrderKind::Mkt || !req.limit_price || !req.limit_price->is_positive()) {
        if (tw_protective_mkt) {
            unit = best_open_marketable_price(ctx, sym, req.action, req.quantity, quote.price, 0, quote.price);
            if (!unit.is_positive()) {
                throw EngineError("無法計算台股零股／收盤集合競價之保護限價，請改用限價 ROD（未送出）");
            }
        } else if (buy && req.order_type == OrderKind::Mkt && (prof.tw() || will_queue)) {
            // P1-5 / P0-7 / off-hours best_open MKT: today's CONTRACT limit-up in TW session, or the queued order's
            // own gap-chase reserve bound off-hours (both TW & US)
            const Px ref_p = (will_queue && !sess.is_rth && !quote.is_override && quote.extended_price && quote.extended_price->is_positive())
                                 ? *quote.extended_price
                                 : quote.price;
            unit = will_queue ? queued_mkt_buy_reserve_price(ctx, sym, ref_p, s) : tw_mkt_buy_reserve_price(ctx, sym);
            if (!unit.is_positive()) {
                if (prof.tw()) {
                    throw EngineError("無法取得 " + sym + " 今日合約漲停價（無漲跌幅限制或合約尚未更新），台股市價買單無法安全圈存資金，請改用限價單");
                }
                unit = quote.price;
            }
        } else {
            unit = quote.price;
        }
    } else {
        // P2-12: tick snap (BUY down / SELL up) without clamping the user's limit into the daily band
        unit = round_market_price(ctx, *req.limit_price, sym, buy ? core::Round::Floor : core::Round::Ceil, false, std::nullopt);
    }
    bool band_wait = false;
    if (prof.tw() && req.order_type == OrderKind::Lmt && !will_queue) {
        const auto [ld, lu] = tw_price_limits(ctx, sym);
        will_queue = (ld && ld->is_positive() && unit < *ld) || (lu && lu->is_positive() && unit > *lu);
        band_wait = will_queue;
    }
    const auto sell = plan_spot_sell(ctx, req, sym, will_queue, tif);
    if (sell.sufficient()) check_tw_immediate_tif(ctx, req, sess);
    if (sell.deferred.is_positive() && req.order_type == OrderKind::Mkt && sell.immediate.count() % Shares::kTwLot != 0) {
        unit = best_open_marketable_price(ctx, sym, req.action, sell.immediate, quote.price, 0, quote.price);
        if (!unit.is_positive()) throw EngineError("無法計算台股零股保護限價，未送出本日委託。");
    }
    UsBuyBook us_book;
    const auto reserved = buy_reservations(ctx, s, {}, true, buy ? &us_book : nullptr);
    const Money other_open_buy_gross = buy ? reserved.open_buy_gross : Money{};
    FeeArgs fa;
    fa.extra_monthly_volume = other_open_buy_gross;
    fa.order_type = to_core_order_type(req.order_type, tif);
    fa.tif = to_core_tif(tif);
    FeeView fees = compute_fees(ctx, req.action, req.quantity, unit, sym, fa, s);
    if (sell.immediate.is_positive() && sell.deferred.is_positive()) {
        // Distinct orders on different days incur separate minimum commissions.
        const auto a = compute_fees(ctx, req.action, sell.immediate, unit, sym, fa, s);
        const auto b = compute_fees(ctx, req.action, sell.deferred, unit, sym, fa, s);
        fees.net_settlement = a.net_settlement + b.net_settlement;
        fees.cash_delta = a.cash_delta + b.cash_delta;
        fees.json["gross_order_value_usd"] = money_json(a.gross + b.gross);
        fees.json["commission_usd"] = money_json(a.commission + b.commission);
        fees.json["tax_usd"] = money_json(a.tax + b.tax);
        fees.json["total_fees_usd"] = money_json(a.total_fees + b.total_fees);
        fees.json["net_settlement_usd"] = money_json(fees.net_settlement);
        fees.json["cash_delta_usd"] = money_json(fees.cash_delta);
        fees.json["tw_legs"] = a.json.at("tw_legs");
        for (const auto& leg : b.json.at("tw_legs")) fees.json["tw_legs"].push_back(leg);
        fees.json["tw_lot_strategy"] = nullptr;
        fees.json["tw_lot_summary_zh"] = "本日 " + fmt_qty(sell.immediate) + " 股，次一交易日 " + fmt_qty(sell.deferred) + " 股";
    }
    const storage::AccountPools pools = ctx.pools();
    const Money all_res = reserved.all;
    const Money free_cash = r2(max_money(pools.broker_cash_usd - all_res, Money{}));
    const auto pos = ctx.db().get_manual_position(sym);
    const Px held_avg = pos ? pos->avg_cost : Px{};

    std::optional<CashGateResult> gate;
    Money eff_free;
    bool sufficient_funds = true;
    Shares max_buyable;
    Money gate_req;
    if (buy) {
        CashGateOptions go;
        go.symbol = sym;
        go.notify_on_block = false;
        go.read_only = true;
        go.reserve_active_bots = true;
        go.precomputed_reservations = reserved;
        gate_req = prof.tw() ? buy_cash_reserve_net(ctx, req.quantity, unit, sym, fa, s)
                             : us_book.incremental(fees.gross, s);
        gate = evaluate_buy_cash_gate(ctx, gate_req, go);
        eff_free = gate->effective_free;
        sufficient_funds = gate->allowed;
        const bool unverifiable = gate->block_code == BlockCode::BalanceUnavailable || gate->block_code == BlockCode::CashMismatch;
        if (!unverifiable && unit.is_positive()) {
            max_buyable = max_buyable_shares(ctx, unit, eff_free, gate->buffer_pct, other_open_buy_gross, sym, s, &us_book);
        }
    } else {
        eff_free = free_cash;
        max_buyable = max_buyable_shares(ctx, unit, free_cash, Ratio{}, Money{}, sym, s);
    }
    const Money remaining_cash = r2(eff_free + (buy ? -gate->required_net : fees.cash_delta));
    Json j = Json::object();
    j["symbol"] = sym;
    j["quote"] = quote_json(quote);
    j["fees"] = fees.json;
    j["broker_cash_usd"] = money_json(eff_free);
    j["local_free_cash_usd"] = money_json(gate ? gate->local_free : free_cash);
    j["effective_free_cash_usd"] = money_json(eff_free);
    j["broker_available_cash_usd"] = (gate && gate->broker_available) ? money_json(*gate->broker_available) : Json(nullptr);
    j["effective_required_usd"] = money_json(gate ? gate->effective_required : fees.net_settlement);
    j["active_bots_reserve_usd"] = money_json(gate ? gate->active_bots_waiting : Money{});
    j["protect_active_bot_reserve"] = s.protect_active_bot_reserve;
    j["anti_default_block_code"] = (gate && gate->block_code) ? std::string(to_string(*gate->block_code)) : std::string();
    j["anti_default_block_reason"] = gate ? gate->reason : std::string();
    j["total_broker_cash_usd"] = money_json(pools.broker_cash_usd);
    j["remaining_cash_after_usd"] = money_json(remaining_cash);
    j["buy_cash_reserve_usd"] = buy ? money_json(gate_req) : Json(nullptr);
    j["held_shares"] = sell.free.count();
    j["total_held_shares"] = sell.held.count();
    j["reserved_sell_shares"] = sell.reserved.count();
    j["t0_locked_shares"] = sell.locked.count();
    j["held_avg_cost"] = px_json(held_avg);
    j["sufficient_funds"] = sufficient_funds;
    j["sufficient_shares"] = sell.sufficient();
    j["sufficient_shares_now"] = buy || sell.free >= req.quantity;
    j["t1_deferred_quantity"] = sell.deferred.count();
    if (!sell.sufficient()) j["insufficient_shares_reason"] = sell.reason;
    if (!buy) j["immediate_quantity"] = sell.immediate.count();
    if (band_wait && buy) j["wait_code"] = "band_wait";
    if (sell.deferred.is_positive() || (prof.tw() && will_queue && (buy || sell.sufficient()))) {
        const auto target = sell.deferred.is_positive() ? sell.target_date : market::target_trading_date_for_session(sess, ctx.market());
        j["target_et_date"] = target;
        j["scheduled_open_tw"] = tw_scheduled_open_for_date(core::to_taipei(ctx.now_ms()).local.date, target,
            tw_comp_open_time(req.order_type, tif), sell.deferred.is_positive() ? TwOpenDate::Iso : TwOpenDate::Relative);
    }
    j["estimated_realized_pnl_usd"] = nullptr;
    if (!buy && req.quantity.is_positive() && pos && (held_avg.is_positive() || pos->total_cost_basis.is_positive())) {
        const auto sold_cost = pos->total_cost_basis.is_positive() && pos->shares.is_positive()
            ? mul_frac_2dp(pos->total_cost_basis, req.quantity.count(), pos->shares.count())
            : notional_2dp(held_avg, req.quantity);
        j["estimated_realized_pnl_usd"] = money_json(r2(fees.cash_delta - sold_cost));
    }
    j["max_buyable_shares"] = max_buyable.count();
    return j;
}

}  // namespace gt::engine
