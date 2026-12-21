// GridTrader route C - M4-C1 custom-ETF basket trade planning (see etf_plan.hpp).
#include "engine/tw_schedule.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/etf/etf_plan.hpp"

#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/order_guards.hpp"
#include "engine/reservations.hpp"
#include "market/fees_tw.hpp"

#include <algorithm>
#include <map>

namespace gt::engine::etf {
namespace {

constexpr std::int64_t kE8 = 100'000'000;
constexpr std::int64_t kHundredPct = 100 * kE8;

std::string action_name(storage::EtfTradeAction a) { return std::string(storage::enum_name(a)); }

std::string join(const std::vector<std::string>& v) {
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) out += (i > 0 ? ", " : "") + v[i];
    return out;
}

// limit x (1 + fee_rate_pct / 100), floored at $0.01 (Python max(lmt * (1 + fee_rate_est), 0.01)).
Px with_fee(Px lmt, Ratio fee_rate_pct) {
    const Px v = Px::from_raw(core::mul_div_or_throw(lmt.raw(), core::checked_add(kHundredPct, core::max_of(fee_rate_pct, Ratio{}).raw()), kHundredPct,
                                                     core::Round::HalfEven));
    return core::max_of(v, Px::from_raw(100));
}

Shares floor_shares(Money budget, Px unit) {
    if (!budget.is_positive() || !unit.is_positive()) return Shares{};
    return Shares::of(core::div_round_or_throw(budget.raw(), unit.raw(), core::Round::Floor));
}

Money share_of(Money total, Ratio pct) { return Money::from_raw(core::mul_div_or_throw(total.raw(), pct.raw(), kHundredPct, core::Round::HalfEven)); }

struct Ctx {
    EngineContext& ctx;
    const storage::CustomEtf& etf;
    const storage::AppSettings s;
    const market::MarketSessionInfo session;
    QuoteMap quotes;
    bool paper;
    bool will_queue;
    Ratio slip;

    Px ref(const std::string& sym) const {
        const feeds::Quote& q = quotes.at(sym);
        if (ctx.profile().tw() && session.is_preopen_auction && !will_queue) {
            if (const auto pre = tw_preopen_lmt_reference(ctx, sym, q, session)) return r2(*pre);
        }
        if (session.is_rth && !will_queue && !paper && !quote_tradable(ctx, q, true)) {
            if (const auto fb = rth_lmt_fallback_reference(ctx, sym, q, session)) return r2(*fb);
        }
        if (will_queue && !session.is_rth && !q.is_override && q.extended_price && q.extended_price->is_positive()) return r2(*q.extended_price);
        return r2(q.price);
    }
    bool ok(const std::string& sym) const {
        const feeds::Quote& q = quotes.at(sym);
        if (q.is_halted) return false;
        if (paper) return ref(sym).is_positive();
        if (will_queue && !session.is_rth) return quote_usable_for_offhours(ctx, q) && ref(sym).is_positive();
        // CRO-P1-02: TW 08:30-09:00 pre-open auction accepts LMT+ROD using today's fresh contract reference price.
        if (ctx.profile().tw() && session.is_preopen_auction && !will_queue) {
            return tw_preopen_lmt_reference(ctx, sym, q, session).has_value();
        }
        const bool live_rth = session.is_rth && !will_queue;
        // CRO-P1-03: thin US RTH symbols with verified broker quote_liveness remain tradable up to 15 min between prints.
        if (live_rth && ctx.market() == core::Market::US && us_thin_rth_tradable(ctx, q, session)) return true;
        if (quote_tradable(ctx, q, live_rth) && (!live_rth || us_trigger_grade(ctx, q, session))) return true;
        // D12-F2 (P1-4): RTH LMT legs accept live BBO or fresh TW contract+open proof (no 09:00 cliff / 20m disp lockout).
        return live_rth && rth_lmt_fallback_reference(ctx, sym, q, session).has_value();
    }
    Px buy_limit(const std::string& sym) const {
        if (!ref(sym).is_positive()) return {};
        return round_market_price(ctx, px_scale_pct(ref(sym), slip, true), sym, core::Round::Ceil, true, core::Action::Buy);
    }
    Px sell_limit(const std::string& sym) const {
        const Px r = ref(sym);
        if (!r.is_positive()) return Px{};
        return core::max_of(round_market_price(ctx, px_scale_pct(r, slip, false), sym, core::Round::Floor, true, core::Action::Sell), Px::from_raw(100));
    }
    PlanLeg base(std::size_t i, const char* action) const {
        const auto& c = etf.constituents[i];
        PlanLeg l;
        l.leg_index = static_cast<std::int64_t>(i);
        l.symbol = c.symbol;
        l.name_zh = c.name_zh;
        l.role = c.role;
        l.action = action;
        l.target_weight_pct = c.target_weight_pct;
        l.current_price = ref(c.symbol);
        l.tradable = l.current_price.is_positive() && ok(c.symbol);
        l.held_shares = c.shares;
        l.free_sell_shares = free_sell_shares(ctx, etf, c.symbol);
        return l;
    }
    // _calc_fees(action, q, lmt, extra_monthly_vol_usd=extra, symbol) on a planned row: fills the row's estimate
    // columns and (TW) the FeeBreakdown lot fields Python copies into the row.
    FeeQuote price(PlanLeg& l, core::Action a, Shares q, Px lmt, Money extra) const {
        FeeQuote f;
        if (ctx.profile().tw()) {
            market::TwFeeParams p;
            p.fee_discount = s.tw_fee_discount;
            p.odd_lot_min_fee = s.tw_odd_lot_min_fee_twd;
            p.common_lot_min_fee = s.tw_common_lot_min_fee_twd;
            p.stock_tax_rate_pct = s.tw_stock_tax_rate_pct;
            p.etf_tax_rate_pct = s.tw_etf_tax_rate_pct;
            const auto b = market::compute_tw_order_fees(a, q, lmt, l.symbol, p);
            f.gross = b.gross.money();
            f.commission = b.commission.money();
            f.tax = b.tax.money();
            f.total_fees = b.total_fees.money();
            f.net_settlement = b.net_settlement.money();
            l.tw_lot_summary_zh = b.strategy ? b.lot_summary_zh : std::string();
            Json legs = Json::array();
            for (const auto& x : b.legs) {
                Json lj = Json::object();
                lj["quantity"] = x.quantity.count();
                lj["order_lot"] = std::string(core::to_string(x.lot));
                lj["commission_twd"] = money_json(x.commission);
                lj["tax_twd"] = money_json(x.tax);
                lj["total_fees_twd"] = money_json(x.total_fees);
                legs.push_back(std::move(lj));
            }
            l.tw_legs = std::move(legs);
        } else {
            FeeArgs fa;
            fa.extra_monthly_volume = extra;
            f = ctx.calc_fees(a, q, lmt, l.symbol, fa, &s);
        }
        l.priced = true;
        l.notional = f.gross;
        l.fee = f.total_fees;
        l.net = f.net_settlement;
        if (a == core::Action::Buy)
            l.reserve_net = ctx.profile().tw() ? buy_cash_reserve_net(ctx, q, lmt, l.symbol, {}, s) : l.net;
        return f;
    }
};

void untradable_warning(Ctx& c, TradePlan& p, const std::vector<std::string>& bad) {
    if (bad.empty()) return;
    const std::string strict(c.ctx.profile().strict_acct_zh());
    p.warnings.push_back(c.will_queue ? "成分股 " + join(bad) + " 無法取得有效真實報價或標的暫停交易，" + strict + "禁止送單。"
                                      : "成分股 " + join(bad) + " 即時報價無法取得或已過期，" + strict + "禁止送單。");
}

void plan_buy(Ctx& c, TradePlan& p, const TradeRequest& req, Money other_open_buy_gross, bool force, bool read_only, bool unclear_orders) {
    EngineContext& ctx = c.ctx;
    const Money budget = r2(req.budget.value_or(Money{}));
    p.budget = budget;
    const Ratio buf = core::max_of(c.s.buy_cash_buffer_pct, Ratio{});
    CashGateOptions probe_opt;
    probe_opt.force_refresh_broker = force;
    probe_opt.respect_fail_cache = !force;
    probe_opt.symbol = c.etf.ticker;
    probe_opt.read_only = read_only;
    probe_opt.reserve_active_bots = true;
    const CashGateResult probe = evaluate_buy_cash_gate(ctx, Money{}, probe_opt);
    Money eff = budget;
    bool trimmed = false;
    if (buf.is_positive() && probe.allowed && budget <= probe.effective_free + kCent && with_pct_2dp(budget, buf) > probe.effective_free + kCent) {
        eff = mul_frac_2dp(probe.effective_free, kHundredPct, core::checked_add(kHundredPct, buf.raw()));
        trimmed = true;
    }
    const std::size_t n = c.etf.constituents.size();
    std::vector<Px> lmt(n);
    std::vector<Shares> qty(n);
    const auto lot = share_increment(ctx.profile(), req.tif);
    for (std::size_t i = 0; i < n; ++i) {
        const auto& con = c.etf.constituents[i];
        lmt[i] = c.buy_limit(con.symbol);
        qty[i] = lmt[i].is_positive() ? floor_shares(share_of(eff, con.target_weight_pct), ctx.profile().tw() ? lmt[i] : with_fee(lmt[i], c.s.fee_rate_pct)) : Shares{};
        qty[i] = tradable_quantity(qty[i], lot);
    }
    // TW minimums apply per exchange order. Start at gross weight, then trim the basket by exact reserves.
    Money tot_notional, tot_fees, tot_net, tot_reserve;
    const auto evaluate = [&] {
        p.legs.clear();
        Money extra = other_open_buy_gross;
        tot_notional = tot_fees = tot_net = tot_reserve = Money{};
        for (std::size_t i = 0; i < n; ++i) {
            PlanLeg l = c.base(i, "BUY");
            l.limit_price = lmt[i];
            l.planned_shares = qty[i];
            if (qty[i].is_positive()) {
                const FeeQuote f = c.price(l, core::Action::Buy, qty[i], lmt[i], extra);
                extra = extra + f.gross;
                tot_notional = tot_notional + f.gross;
                tot_fees = tot_fees + f.total_fees;
                tot_net = tot_net + f.net_settlement;
                tot_reserve += l.reserve_net;
            } else {
                l.skipped_reason = !l.current_price.is_positive() ? "缺少有效報價" : "權重配額不足買 1 股（限價約 " + std::string(ctx.profile().cur()) + px2(lmt[i]) + "）";
            }
            p.legs.push_back(std::move(l));
        }
        tot_notional = r2(tot_notional);
        tot_fees = r2(tot_fees);
        tot_net = r2(tot_net);
    };
    const auto total_qty = [&] {
        std::int64_t t = 0;
        for (const auto q : qty) t += q.count();
        return t;
    };
    evaluate();
    // P2-8 / P3-3: proportional trim against the effective budget (keeps one tradable unit per leg)
    for (int it = 0; it < 12 && tot_reserve > eff && total_qty() > 0; ++it) {
        Money one_round;
        for (std::size_t i = 0; i < n; ++i) {
            if (qty[i].is_positive()) one_round = one_round + Money::from_raw(lmt[i].raw()).times(lot);
        }
        const Money overshoot = tot_reserve - eff;
        if (overshoot <= max_money(one_round.times(2), kCent)) break;
        const std::int64_t scale = std::clamp<std::int64_t>(core::mul_div_or_throw(eff.raw(), 99'950'000, tot_reserve.raw(), core::Round::Floor), 1'000'000,
                                                            99'900'000);
        bool changed = false;
        for (std::size_t i = 0; i < n; ++i) {
            if (qty[i].count() <= lot) continue;
            const std::int64_t nxt = lot * std::max<std::int64_t>(1, core::mul_div_or_throw(qty[i].count() / lot, scale, kE8, core::Round::Floor));
            if (nxt < qty[i].count()) {
                qty[i] = Shares::of(nxt);
                changed = true;
            }
        }
        if (!changed) break;
        evaluate();
    }
    // exact over-weight trim (keep the last tradable unit while larger legs exist)
    for (int it = 0; it < 200 && tot_reserve > eff && total_qty() > 0; ++it) {
        std::optional<std::size_t> best;
        std::pair<int, std::int64_t> best_key{-1, 0};
        for (std::size_t i = 0; i < n; ++i) {
            if (!qty[i].is_positive()) continue;
            const Money target = max_money(share_of(eff, c.etf.constituents[i].target_weight_pct), Money::from_units(1));
            const std::int64_t rel = core::mul_div_or_throw((core::notional(lmt[i], qty[i]) - target).raw(), kE8, target.raw(), core::Round::HalfEven);
            const std::pair<int, std::int64_t> key{qty[i].count() > lot ? 1 : 0, rel};
            if (!best || key > best_key) {
                best = i;
                best_key = key;
            }
        }
        if (!best) break;
        const std::size_t b = *best;
        const Money overshoot = tot_reserve - eff;
        const std::int64_t max_trim = std::max<std::int64_t>(1, qty[b].count() / lot - 1);
        std::int64_t step = 1;
        if (lmt[b].is_positive() && overshoot > Money::from_raw(lmt[b].raw()).times(4 * lot)) {
            const Money unit = max_money(Money::from_raw(lmt[b].raw()).times(2 * lot), kCent);
            step = std::min(std::max<std::int64_t>(1, core::div_round_or_throw(overshoot.raw(), unit.raw(), core::Round::Floor)), max_trim);
        }
        qty[b] = Shares::of(std::max<std::int64_t>(qty[b].count() - step * lot, 0));
        evaluate();
    }
    for (auto& l : p.legs) l.actual_weight_pct = pct_of(l.notional, tot_notional);
    const bool within = tot_reserve <= eff;
    CashGateOptions go;
    go.symbol = c.etf.ticker;
    go.read_only = read_only;
    go.reserve_active_bots = true;
    const CashGateResult gate = evaluate_buy_cash_gate(ctx, tot_reserve, go);
    p.total_buy_notional = tot_notional;
    p.total_fees = tot_fees;
    p.total_buy_net = tot_net;
    p.total_buy_reserve = tot_reserve;
    p.unallocated_cash = r2(max_money(budget - tot_reserve, Money{}));
    p.free_cash = gate.effective_free;
    p.local_free_cash = gate.local_free;
    p.active_bots_reserve = gate.active_bots_waiting;
    p.protect_active_bot_reserve = c.s.protect_active_bot_reserve;
    p.broker_available = gate.broker_available;
    p.effective_required = gate.effective_required;
    p.block_code = gate.block_code ? std::string(to_string(*gate.block_code)) : "";
    p.block_reason = gate.allowed ? "" : gate.reason;
    p.blocked_only_by_bot_reserve = gate.blocked_only_by_bot_reserve;
    p.sufficient_funds = gate.allowed && within;
    const std::string cur(ctx.profile().cur());
    if (trimmed) p.warnings.push_back("已自動預留 " + fmt_g(buf) + "% 防違約安全緩衝，本次實際投入上限調整為 " + cur + fmt2(eff) + "。");
    if (std::any_of(p.legs.begin(), p.legs.end(), [](const PlanLeg& l) { return l.current_price.is_positive() && !l.planned_shares.is_positive(); })) {
        p.warnings.emplace_back("部分高單價成分股因本次權重配額不足 1 股已略過，可調高投入金額以完整配置。");
    }
    if (!within) {
        p.warnings.push_back(std::string("計入") + (ctx.profile().tw() ? "" : "階梯") + "手續費後總交割款（" + cur + fmt2(tot_reserve) + "）仍超過本次設定預算（" + cur +
                             fmt2(budget) + "），請微調預算。");
    } else if (!gate.allowed) {
        p.warnings.push_back(!gate.reason.empty() ? gate.reason
                                                  : "交割戶自由可用" + std::string(ctx.profile().ccy_zh()) + "不足（需 " + cur + fmt2(tot_reserve) + "，目前有效可用 " +
                                                        cur + fmt2(gate.effective_free) + "）。");
    }
    if (unclear_orders) p.warnings.emplace_back("此自組 ETF 尚有狀態不明或待核對委託，需先至歷史委託結案後才能買進。");
}

void plan_sell(Ctx& c, TradePlan& p, const TradeRequest& req,
               const std::vector<storage::QueuedCompensationOrder>& comps) {
    EngineContext& ctx = c.ctx;
    const Ratio ratio = core::round_to(req.sell_ratio_pct.value_or(Ratio::from_units(100)), 2, core::Round::HalfEven);
    p.sell_ratio_pct = ratio;
    Money extra;
    for (std::size_t i = 0; i < c.etf.constituents.size(); ++i) {
        PlanLeg l = c.base(i, "SELL");
        l.limit_price = c.sell_limit(l.symbol);
        const Shares free = l.free_sell_shares;
        Shares q;
        if (!free.is_positive()) {
            l.skipped_reason = !l.held_shares.is_positive() ? "目前無可賣持股"
                               : ctx.profile().tw()        ? "所有持股皆有在途／預約賣單鎖定，或為今日買進（須待次一交易日 08:30 起可賣）"
                                                           : "所有持股皆有在途或預約賣單鎖定";
        } else if (ratio >= Ratio::from_raw(9'999'000'000)) {
            q = free;
        } else {
            q = min_shares(Shares::of(core::mul_div_or_throw(free.count(), ratio.raw(), kHundredPct, core::Round::HalfEven)), free);
            if (!q.is_positive()) l.skipped_reason = "持股數過少，依此比例計算不足 1 股";
        }
        q = tradable_quantity(q, share_increment(ctx.profile(), req.tif));
        l.planned_shares = q;
        if (q.is_positive()) {
            const FeeQuote f = c.price(l, core::Action::Sell, q, l.limit_price, extra);
            extra = extra + f.gross;
            p.total_sell_notional = p.total_sell_notional + f.gross;
            p.total_fees = p.total_fees + f.total_fees;
            p.total_sell_net = p.total_sell_net + f.net_settlement;
        }
        p.legs.push_back(std::move(l));
    }
    p.total_sell_notional = r2(p.total_sell_notional);
    p.total_fees = r2(p.total_fees);
    p.total_sell_net = r2(p.total_sell_net);
    p.free_cash = free_local_cash(ctx, c.s);
    p.local_free_cash = p.free_cash;
    if (p.has_unclear_orders) p.warnings.emplace_back("此自組 ETF 尚有待核對委託，需確認狀態後才能執行籃子賣出。");
    if (std::any_of(comps.begin(), comps.end(), [](const auto& x) { return x.action == core::Action::Buy || x.status == core::CompStatus::Processing; })) {
        p.warnings.emplace_back("此自組 ETF 尚有預約買進或送單處理中的開盤補償單，請先取消或待結案後再賣出。");
    }
}

void plan_rebalance(Ctx& c, TradePlan& p, Money other_open_buy_gross, bool force, bool read_only, const std::vector<storage::OrderRecord>& open,
                    const std::vector<storage::QueuedCompensationOrder>& comps) {
    EngineContext& ctx = c.ctx;
    Money total_mv;
    for (const auto& con : c.etf.constituents) total_mv = total_mv + core::notional(c.ref(con.symbol), con.shares);
    if (!total_mv.is_positive()) p.warnings.emplace_back("目前自組 ETF 持倉為 0，請先執行「買進 ETF」建倉後再進行再平衡。");
    std::vector<PlanLeg> sells, buys, holds;
    Money extra = other_open_buy_gross;
    for (std::size_t i = 0; i < c.etf.constituents.size(); ++i) {
        const auto& con = c.etf.constituents[i];
        const Px ref = c.ref(con.symbol);
        const Money cur_val = core::notional(ref, con.shares);
        const Money diff = share_of(total_mv, con.target_weight_pct) - cur_val;
        PlanLeg l = c.base(i, "HOLD");
        l.limit_price = ref;
        l.actual_weight_pct = pct_of(cur_val, total_mv);
        if (!total_mv.is_positive() || !ref.is_positive()) {
            l.actual_weight_pct = Ratio{};
            l.skipped_reason = ref.is_positive() ? "無持倉" : "缺少有效報價";
            holds.push_back(std::move(l));
            continue;
        }
        const Money ref_m = Money::from_raw(ref.raw());
        if (diff <= -ref_m) {
            const Px lmt = c.sell_limit(con.symbol);
            const Shares q = tradable_quantity(min_shares(floor_shares(-diff, ref), l.free_sell_shares), share_increment(ctx.profile(), p.tif));
            if (q.is_positive()) {
                const FeeQuote f = c.price(l, core::Action::Sell, q, lmt, extra);
                extra = extra + f.gross;
                p.total_sell_notional = p.total_sell_notional + f.gross;
                p.total_sell_net = p.total_sell_net + f.net_settlement;
                p.total_fees = p.total_fees + f.total_fees;
                l.action = "SELL";
                l.limit_price = lmt;
                l.planned_shares = q;
                sells.push_back(std::move(l));
                continue;
            }
        } else if (diff >= ref_m) {
            const Px lmt = c.buy_limit(con.symbol);
            const auto step = share_increment(ctx.profile(), p.tif);
            const auto unit = ctx.profile().tw() ? lmt : with_fee(lmt, c.s.fee_rate_pct);
            Shares q = tradable_quantity(floor_shares(diff, unit), step);
            if (ctx.profile().tw()) {
                // Start with principal, then trim to actual TW settlement (including split-lot minimums).
                const auto fits = [&](Shares n) {
                    return buy_cash_reserve_net(ctx, n, lmt, con.symbol, {}, c.s) <= diff;
                };
                if (q.is_positive() && !fits(q)) {
                    std::int64_t lo = 0, hi = q.count() / step;
                    while (hi - lo > 1) {
                        const auto mid = lo + (hi - lo) / 2;
                        if (fits(Shares::of(mid * step))) lo = mid;
                        else hi = mid;
                    }
                    q = Shares::of(lo * step);
                }
            }
            if (q.is_positive()) {
                const FeeQuote f = c.price(l, core::Action::Buy, q, lmt, extra);
                extra = extra + f.gross;
                p.total_buy_notional = p.total_buy_notional + f.gross;
                p.total_buy_net = p.total_buy_net + f.net_settlement;
                p.total_buy_reserve += l.reserve_net;
                p.total_fees = p.total_fees + f.total_fees;
                l.action = "BUY";
                l.limit_price = lmt;
                l.planned_shares = q;
                buys.push_back(std::move(l));
                continue;
            }
        }
        l.skipped_reason = "權重偏差未達 1 股，維持不動";
        holds.push_back(std::move(l));
    }
    p.total_buy_notional = r2(p.total_buy_notional);
    p.total_sell_notional = r2(p.total_sell_notional);
    p.total_fees = r2(p.total_fees);
    p.total_buy_net = r2(p.total_buy_net);
    p.total_sell_net = r2(p.total_sell_net);
    const Money free_cash = free_local_cash(ctx, c.s);
    Money bot_wait;
    bool bot_wait_err = false;
    try {
        bot_wait = active_bots_waiting_reserve(ctx, c.s);
    } catch (const std::exception&) {
        bot_wait_err = true;
    }
    const Money bot_res = c.s.protect_active_bot_reserve ? bot_wait : Money{};
    const Money prot_free = r2(max_money(free_cash - bot_res, Money{}));
    p.free_cash = prot_free;
    p.local_free_cash = prot_free;
    p.active_bots_reserve = bot_wait;
    p.protect_active_bot_reserve = c.s.protect_active_bot_reserve;
    const std::string cur(ctx.profile().cur());
    const std::string ccy(ctx.profile().ccy_zh());
    if (buys.empty()) {
        p.sufficient_funds = true;
    } else if (c.paper) {
        if (bot_wait_err && c.s.protect_active_bot_reserve) {
            p.sufficient_funds = false;
            p.block_code = "balance_unavailable";
            p.block_reason = "防違約安全閘門：無法讀取運行中機器人預留資金（帳本異常），已暫停手動買進";
            p.warnings.push_back(p.block_reason);
        } else {
            const Ratio buf = core::max_of(c.s.buy_cash_buffer_pct, Ratio{});
            const Money need = with_pct_2dp(p.total_buy_reserve, buf);
            const Money unprot_avail = r2(free_cash + p.total_sell_net);
            const Money avail = r2(max_money(unprot_avail - bot_res, Money{}));
            p.sufficient_funds = avail >= need;
            p.blocked_only_by_bot_reserve = !p.sufficient_funds && bot_res > kCent && unprot_avail >= need;
            if (!p.sufficient_funds) {
                const std::string buf_txt = buf.is_positive() ? "（含 " + fmt_g(buf) + "% 安全緩衝後需 " + cur + fmt2(need) + "）" : "";
                const std::string bot_txt = bot_res > kCent ? ("，已扣除運行中機器人預留 " + cur + fmt2(bot_res)) : "";
                p.warnings.push_back("再平衡買進所需" + ccy + "不足（需 " + cur + fmt2(p.total_buy_reserve) + buf_txt + "，賣出回補後可用 " + cur + fmt2(avail) +
                                     bot_txt + "）。");
            }
        }
    } else {
        // live / SinoPac: sell legs settle asynchronously -> never count unsettled proceeds as buy cash
        CashGateOptions go;
        go.force_refresh_broker = force;
        go.respect_fail_cache = !force;
        go.symbol = c.etf.ticker;
        go.read_only = read_only;
        go.reserve_active_bots = true;
        const CashGateResult gate = evaluate_buy_cash_gate(ctx, p.total_buy_reserve, go);
        p.free_cash = gate.effective_free;
        p.local_free_cash = gate.local_free;
        p.active_bots_reserve = gate.active_bots_waiting;
        p.broker_available = gate.broker_available;
        p.block_code = gate.block_code ? std::string(to_string(*gate.block_code)) : "";
        p.block_reason = gate.allowed ? "" : gate.reason;
        p.blocked_only_by_bot_reserve = gate.blocked_only_by_bot_reserve;
        p.sufficient_funds = gate.allowed;
        if (!gate.allowed) {
            p.warnings.push_back(!gate.reason.empty() ? gate.reason
                                                      : "實盤／模擬盤賣單非即時入帳，再平衡買單需使用現有交割戶自由" + ccy + "（需 " + cur + fmt2(p.total_buy_reserve) +
                                                            "，目前有效可用 " + cur + fmt2(gate.effective_free) + "）。");
        }
    }
    if (!open.empty()) p.warnings.push_back("此自組 ETF 尚有 " + std::to_string(open.size()) + " 筆在途或待核對委託，需待結案後再執行再平衡。");
    if (!comps.empty()) p.warnings.push_back("此自組 ETF 尚有 " + std::to_string(comps.size()) + " 筆預約開盤補償單，請先取消或待開盤執行完畢後再執行再平衡。");
    for (auto& l : sells) p.legs.push_back(std::move(l));
    for (auto& l : buys) p.legs.push_back(std::move(l));
    for (auto& l : holds) p.legs.push_back(std::move(l));
}

}  // namespace

void validate_trade_request(const TradeRequest& req) {
    if (req.budget && (!req.budget->is_positive() || *req.budget > Money::from_units(100'000'000))) throw EngineError("投入金額須大於 0 且不超過上限");
    if (req.sell_ratio_pct && (!req.sell_ratio_pct->is_positive() || *req.sell_ratio_pct > Ratio::from_units(100))) {
        throw EngineError("賣出比例須介於 0% 至 100% 之間");
    }
    if (req.slippage_limit_pct && (req.slippage_limit_pct->is_negative() || *req.slippage_limit_pct > Ratio::from_units(5))) {
        throw EngineError("滑價上限須介於 0% 至 5% 之間");
    }
    if (req.action == storage::EtfTradeAction::Buy && !req.budget) throw EngineError("買進自組 ETF 必須填入大於 0 的投入金額");
    if (req.action == storage::EtfTradeAction::Sell && !req.sell_ratio_pct) throw EngineError("賣出自組 ETF 必須填入 1%~100% 的賣出比例 (sell_ratio_pct)");
}

std::vector<const PlanLeg*> TradePlan::executable() const {
    std::vector<const PlanLeg*> out;
    for (const auto& l : legs) {
        if (l.planned_shares.is_positive() && (l.action == "BUY" || l.action == "SELL")) out.push_back(&l);
    }
    return out;
}

Json TradePlan::to_json() const {
    Json j = Json::object();
    j["etf_id"] = etf_id;
    j["ticker"] = ticker;
    j["name"] = name;
    j["action"] = action_name(action);
    j["tif"] = std::string(storage::enum_name(tif));
    j["slippage_limit_pct"] = ratio_json(slippage_pct);
    const bool buy = action == storage::EtfTradeAction::Buy;
    const bool sell = action == storage::EtfTradeAction::Sell;
    if (buy) j["budget_usd"] = money_json(budget);
    if (sell) j["sell_ratio_pct"] = ratio_json(sell_ratio_pct);
    Json ls = Json::array();
    for (const auto& l : legs) {
        Json r = Json::object();
        r["leg_index"] = l.leg_index;
        r["symbol"] = l.symbol;
        r["name_zh"] = l.name_zh;
        r["role"] = l.role;
        r["action"] = l.action;
        r["target_weight_pct"] = ratio_json(l.target_weight_pct);
        r["current_price"] = px_json(l.current_price);
        r["limit_price"] = px_json(l.limit_price);
        r["tradable"] = l.tradable;
        r["held_shares"] = l.held_shares.count();
        r["free_sell_shares"] = l.free_sell_shares.count();
        r["planned_shares"] = l.planned_shares.count();
        r["estimated_notional_usd"] = money_json(l.notional);
        r["estimated_fee_usd"] = money_json(l.fee);
        r["net_settlement_usd"] = money_json(l.net);
        r["buy_cash_reserve_usd"] = l.action == "BUY" ? money_json(l.reserve_net) : Json(nullptr);
        if (l.priced) {
            r["tw_lot_summary_zh"] = l.tw_lot_summary_zh ? Json(*l.tw_lot_summary_zh) : Json(nullptr);
            r["tw_saved_fee_twd"] = money_json(Money{});
            r["tw_legs"] = l.tw_legs;
        }
        if (buy) {
            r["skipped_reason"] = l.skipped_reason;
            r["actual_weight_pct"] = ratio_json(l.actual_weight_pct);
        } else {
            r["actual_weight_pct"] = ratio_json(l.actual_weight_pct);
            r["skipped_reason"] = l.skipped_reason;
        }
        ls.push_back(std::move(r));
    }
    j["legs"] = std::move(ls);
    j["executable_legs_count"] = static_cast<std::int64_t>(executable().size());
    j["total_buy_notional_usd"] = money_json(total_buy_notional);
    j["total_sell_notional_usd"] = money_json(total_sell_notional);
    j["total_fees_usd"] = money_json(total_fees);
    j["total_buy_net_usd"] = money_json(total_buy_net);
    j["buy_cash_reserve_usd"] = sell ? Json(nullptr) : money_json(total_buy_reserve);
    j["total_sell_net_usd"] = money_json(total_sell_net);
    j["unallocated_cash_usd"] = money_json(unallocated_cash);
    j["free_broker_cash_usd"] = money_json(free_cash);
    if (!sell) {  // Python's SELL plan carries no cash-gate keys; REBALANCE has no effective_required_usd
        j["local_free_cash_usd"] = money_json(local_free_cash);
        j["broker_available_cash_usd"] = broker_available ? money_json(*broker_available) : Json(nullptr);
        if (buy) j["effective_required_usd"] = money_json(effective_required);
        j["active_bots_reserve_usd"] = money_json(active_bots_reserve);
        j["protect_active_bot_reserve"] = protect_active_bot_reserve;
        j["anti_default_block_code"] = block_code;
        j["anti_default_block_reason"] = block_reason;
    }
    j["sufficient_funds"] = sufficient_funds;
    j["has_untradable_quotes"] = has_untradable;
    j["open_orders_count"] = open_orders;
    j["queued_comps_count"] = queued_comps;
    j["has_pending_resume"] = has_pending_resume;
    j["has_cancellable_remainder"] = has_cancellable_remainder;
    j["has_unclear_orders"] = has_unclear_orders;
    j["will_queue_for_open"] = will_queue;
    j["scheduled_open_tw"] = scheduled_open_tw;
    j["warnings"] = warnings;
    return j;
}

bool queue_trade(EngineContext& ctx, const TradeRequest& req, const market::MarketSessionInfo& session,
                 const storage::AppSettings& settings) {
    return req.queue_for_open || ctx.must_queue_for_rth(session, settings) ||
           (ctx.profile().tw() && session.is_preopen_auction &&
            (req.tif == storage::TifType::Ioc || req.tif == storage::TifType::Fok));
}

TradePlan plan_custom_etf_legs(EngineContext& ctx, const storage::CustomEtf& etf, const TradeRequest& req, const QuoteMap* prefetched,
                               bool force_refresh_broker, bool read_only) {
    const storage::AppSettings s = ctx.settings();
    const market::MarketSessionInfo session = ctx.session(&s);
    std::vector<std::string> need;
    for (const auto& c : etf.constituents) {
        if (prefetched == nullptr || prefetched->count(c.symbol) == 0) need.push_back(c.symbol);
    }
    QuoteMap quotes = fetch_quotes(ctx, need);
    if (prefetched != nullptr) {
        for (const auto& c : etf.constituents) {
            if (prefetched->count(c.symbol) != 0) quotes[c.symbol] = prefetched->at(c.symbol);
        }
    }
    const bool will_queue = queue_trade(ctx, req, session, s);
    const Ratio slip = req.slippage_limit_pct ? core::round_to(*req.slippage_limit_pct, 2, core::Round::HalfEven) : etf.slippage_limit_pct;
    Ctx c{ctx, etf, s, session, std::move(quotes), ctx.profile().paper, will_queue, slip};
    ReservationExclusions ex;
    const Money other_open_buy_gross = buy_reservations(ctx, s, ex, read_only).open_buy_gross;
    const auto open = reserved_orders(ctx, etf.id);
    const auto comps = active_comps(ctx, etf.id);
    TradePlan p;
    p.etf_id = etf.id;
    p.ticker = etf.ticker;
    p.name = etf.name;
    p.action = req.action;
    p.tif = req.tif;
    p.slippage_pct = slip;
    p.open_orders = static_cast<std::int64_t>(open.size());
    p.queued_comps = static_cast<std::int64_t>(comps.size());
    p.has_pending_resume = ctx.db().get_kv("etf_resume:" + etf.id).has_value();
    p.has_cancellable_remainder = cancellable_remainders(ctx, etf.id) > 0;
    p.has_unclear_orders = has_unclear_orders(ctx, etf.id, open);
    p.will_queue = will_queue;
    const auto target = market::target_trading_date_for_session(session, ctx.market());
    p.scheduled_open_tw = ctx.profile().tw() && !target.empty()
        ? tw_scheduled_open_for_date(core::to_taipei(ctx.now_ms()).local.date, target,
                                     tw_comp_open_time(storage::OrderKind::Lmt, req.tif))
        : session.next_rth_exec_tw;
    switch (req.action) {
        case storage::EtfTradeAction::Buy: {
            const bool unclear = std::any_of(open.begin(), open.end(), [](const auto& o) {
                return o.status == core::OrderStatus::PendingSubmit || o.status == core::OrderStatus::Unknown || o.status == core::OrderStatus::NeedsReview;
            });
            plan_buy(c, p, req, other_open_buy_gross, force_refresh_broker, read_only, unclear);
            break;
        }
        case storage::EtfTradeAction::Sell: plan_sell(c, p, req, comps); break;
        case storage::EtfTradeAction::Rebalance: plan_rebalance(c, p, other_open_buy_gross, force_refresh_broker, read_only, open, comps); break;
    }
    // A missing price can hide an entire target by making its computed quantity zero.
    for (const auto& l : p.legs) {
        const bool needs_quote = l.planned_shares.is_positive() ||
            (p.action != storage::EtfTradeAction::Sell && !l.current_price.is_positive()) ||
            (p.action == storage::EtfTradeAction::Rebalance && l.held_shares.is_positive());
        if (needs_quote && !l.tradable && (!c.paper || !l.current_price.is_positive()))
            p.untradable_symbols.push_back(l.symbol);
    }
    p.has_untradable = !p.untradable_symbols.empty();
    untradable_warning(c, p, p.untradable_symbols);
    return p;
}

Json preview_custom_etf_trade(EngineContext& ctx, const std::string& etf_id, const TradeRequest& req) {
    validate_trade_request(req);
    std::optional<storage::CustomEtf> etf;
    try {
        etf = get_etf(ctx, etf_id);
    } catch (const std::exception&) {
        throw EngineError("自組 ETF " + etf_id + " 帳本資料損毀，無法試算");
    }
    if (!etf) throw EngineError("找不到該自組 ETF");
    return plan_custom_etf_legs(ctx, *etf, req, nullptr, false, true).to_json();
}

}  // namespace gt::engine::etf
