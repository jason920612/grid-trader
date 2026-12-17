// GridTrader Stage 2 - Pionex-style Classic Spot Grid Bot planning, creation, and profit extraction.
#include "engine/classic_grid.hpp"

#include "core/fixed.hpp"
#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/calculator.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/classic_grid_exec.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/reservations.hpp"
#include "engine/tentative_price.hpp"
#include "market/tick_size.hpp"
#include "storage/codec_bot.hpp"
#include "storage/codec_common.hpp"
#include "storage/codec_settings.hpp"
#include "storage/idempotency.hpp"

#include <algorithm>
#include <set>

namespace gt::engine {
namespace {

constexpr std::int64_t kMinGrids = 2;
constexpr std::int64_t kMaxGrids = 60;
constexpr std::int64_t kGeomScale = 1'000'000'000;  // 1e9 fixed-point scale for N-th root

Px snap_grid_px(Px raw, core::Market market, const std::string& symbol) {
    if (market == core::Market::TW) return market::round_tw_price(raw, symbol, core::Round::HalfEven);
    return market::round_us_price(raw, core::Round::HalfEven);
}

// Compute (base / kGeomScale)^exp * kGeomScale capped at cap_val + 1 to prevent overflow.
std::int64_t geom_pow_capped(std::int64_t base, std::int64_t exp, std::int64_t cap_val) {
    std::int64_t acc = kGeomScale;
    std::int64_t cur = base;
    std::int64_t e = exp;
    while (e > 0) {
        if ((e & 1) != 0) {
            if (cur > 0 && acc > (cap_val + 1) && cur >= kGeomScale) return cap_val + 1;
            try {
                acc = core::mul_div_or_throw(acc, cur, kGeomScale, core::Round::HalfEven);
            } catch (const std::exception&) {
                return cap_val + 1;
            }
            if (acc > cap_val) return cap_val + 1;
        }
        e >>= 1;
        if (e > 0) {
            try {
                cur = core::mul_div_or_throw(cur, cur, kGeomScale, core::Round::HalfEven);
            } catch (const std::exception&) {
                return cap_val + 1;
            }
            if (cur > cap_val) cur = cap_val + 1;
        }
    }
    return acc;
}

// Pure integer binary search for r = (upper / lower)^(1 / n) scaled by kGeomScale.
std::int64_t geom_step_ratio(Px lower, Px upper, std::int64_t n) {
    const std::int64_t target = core::mul_div_or_throw(upper.raw(), kGeomScale, lower.raw(), core::Round::HalfEven);
    std::int64_t lo = kGeomScale;
    std::int64_t hi = std::max<std::int64_t>(kGeomScale + 1, target);
    for (int iter = 0; iter < 62 && lo < hi; ++iter) {
        const std::int64_t mid = lo + (hi - lo + 1) / 2;
        if (geom_pow_capped(mid, n, target) <= target) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return lo;
}

Money estimate_grid_fee(EngineContext& ctx, core::Action act, Shares qty, Px price, const std::string& sym,
                        const storage::AppSettings& s) {
    FeeArgs fa;
    fa.order_type = core::OrderType::Lmt;
    fa.tif = to_core_tif(default_tif(ctx));
    if (ctx.profile().tw()) fa.actual_lot = tw_lot_for(qty);
    return ctx.calc_fees(act, qty, price, sym, fa, &s).total_fees;
}

ClassicGridPlan build_plan(EngineContext& ctx, const ClassicGridParams& req, const std::string& sym,
                           Px ref_px, const storage::AppSettings& s) {
    ClassicGridPlan plan;
    plan.reference_price = ref_px;
    plan.grid_prices = compute_classic_grid_prices(req.lower_price, req.upper_price, req.grid_count,
                                                   req.grid_mode, ctx.market(), sym);
    const std::size_t n = static_cast<std::size_t>(req.grid_count);
    // Classify each interval [P_i, P_{i+1}]:
    //   P_i >= ref_px && P_{i+1} > ref_px -> upper sell slot (needs initial buy if initial_buy_enabled)
    //   P_i < ref_px                      -> lower buy slot (waits for dip to buy at P_i)
    Money per_share_init_cost;
    Money per_share_buy_cost;
    const Px init_buy_lim = round_market_price(ctx, scale_pct(ref_px, req.slippage_limit_pct, true), sym,
                                               core::Round::Ceil, false, std::nullopt);
    const Ratio buy_fee_rate = calc::effective_buy_fee_rate(ctx.market(), s);
    for (std::size_t i = 0; i < n; ++i) {
        const Px buy_p = plan.grid_prices[i];
        const Px sell_p = plan.grid_prices[i + 1];
        if (buy_p >= ref_px && sell_p > ref_px) {
            if (req.initial_buy_enabled) {
                ++plan.sell_grid_count;
                per_share_init_cost = per_share_init_cost + Money::from_raw(init_buy_lim.raw());
            } else {
                // pure dip-buy mode: upper slots remain idle unless price drops below buy_p later
                ++plan.buy_grid_count;
                per_share_buy_cost = per_share_buy_cost + Money::from_raw(buy_p.raw());
            }
        } else if (buy_p < ref_px) {
            ++plan.buy_grid_count;
            per_share_buy_cost = per_share_buy_cost + Money::from_raw(buy_p.raw());
        }
    }
    const Money unit_gross = per_share_init_cost + per_share_buy_cost;
    if (!unit_gross.is_positive()) {
        throw EngineError("目前價位高於全部網格區間，無法計算有效網格配置");
    }
    // Include buy fee buffer (1 + buy_fee_rate) + 0.5% safety margin for min-fee rounding.
    const std::int64_t fee_mul = Ratio::kScale + buy_fee_rate.raw() + Ratio::from_raw(500'000).raw();
    const Money unit_with_fee = Money::from_raw(core::mul_div_or_throw(unit_gross.raw(), fee_mul, Ratio::kScale, core::Round::Ceil));
    std::int64_t q = unit_with_fee.is_positive() ? (req.budget_usd.raw() / unit_with_fee.raw()) : 0;
    // Refine exact shares downward if exact per-grid fee calculation exceeds budget_usd.
    auto total_need_for = [&](std::int64_t sh_per_grid) -> std::tuple<Money, Money, Money> {
        if (sh_per_grid <= 0) return {Money{}, Money{}, Money{}};
        Money init_c, res_c;
        if (plan.sell_grid_count > 0 && req.initial_buy_enabled) {
            const Shares init_sh = Shares::of(plan.sell_grid_count * sh_per_grid);
            const Money g = notional_2dp(init_buy_lim, init_sh);
            init_c = r2(g + estimate_grid_fee(ctx, core::Action::Buy, init_sh, init_buy_lim, sym, s));
        }
        const Shares one = Shares::of(sh_per_grid);
        for (std::size_t i = 0; i < n; ++i) {
            const Px buy_p = plan.grid_prices[i];
            const Px sell_p = plan.grid_prices[i + 1];
            const bool is_upper = (buy_p >= ref_px && sell_p > ref_px);
            if (is_upper && req.initial_buy_enabled) continue;
            if (!is_upper && !(buy_p < ref_px)) continue;
            const Money g = notional_2dp(buy_p, one);
            res_c = r2(res_c + g + estimate_grid_fee(ctx, core::Action::Buy, one, buy_p, sym, s));
        }
        return {init_c, res_c, r2(init_c + res_c)};
    };
    while (q > 0) {
        // CR-P1-04: on TW, prefer clean 1,000-share whole-lot multiples when per-grid shares >= 1,000
        // (avoids unnecessary whole+odd split legs on every resting grid order).
        if (ctx.profile().tw() && q > 1000 && (q % 1000) != 0) q = (q / 1000) * 1000;
        const auto [ic, rc, tot] = total_need_for(q);
        if (tot <= req.budget_usd) {
            plan.per_grid_shares = Shares::of(q);
            plan.initial_buy_shares = Shares::of(plan.sell_grid_count * q);
            plan.initial_buy_cost_usd = ic;
            plan.reserve_buy_cost_usd = rc;
            plan.required_budget_usd = tot;
            break;
        }
        q = (ctx.profile().tw() && q > 1000) ? (q - 1000) : (q - 1);
    }
    if (!plan.per_grid_shares.is_positive()) {
        const auto [ic1, rc1, tot1] = total_need_for(1);
        plan.required_budget_usd = tot1;
        plan.warnings.push_back("總投資額不足以配置每格至少 1 股（最低約需 " + std::string(ctx.profile().cur()) +
                                fmt2(tot1) + "），請增加投資額或減少網格數量");
    }
    const Shares eff_q = plan.per_grid_shares.is_positive() ? plan.per_grid_shares : Shares::of(1);
    plan.per_grid_notional_usd = notional_2dp(ref_px, eff_q);

    // Fee-adjusted per-grid profit rate across all intervals [P_i, P_{i+1}].
    bool has_rate = false;
    Ratio min_r, max_r;
    for (std::size_t i = 0; i < n; ++i) {
        const Px bp = plan.grid_prices[i];
        const Px sp = plan.grid_prices[i + 1];
        const Money bg = notional_2dp(bp, eff_q);
        const Money sg = notional_2dp(sp, eff_q);
        const Money bf = estimate_grid_fee(ctx, core::Action::Buy, eff_q, bp, sym, s);
        const Money sf = estimate_grid_fee(ctx, core::Action::Sell, eff_q, sp, sym, s);
        const Money cost = r2(bg + bf);
        const Money net_profit = r2(sg - sf - cost);
        const Ratio pct = cost.is_positive()
                              ? Ratio::from_raw(core::mul_div_or_throw(net_profit.raw(), 100 * Ratio::kScale, cost.raw(), core::Round::HalfEven))
                              : Ratio{};
        if (!has_rate) {
            min_r = max_r = pct;
            has_rate = true;
        } else {
            if (pct < min_r) min_r = pct;
            if (pct > max_r) max_r = pct;
        }
    }
    plan.min_profit_pct = min_r;
    plan.max_profit_pct = max_r;
    if (!min_r.is_positive()) {
        plan.warnings.push_back("部分網格扣除手續費與交易稅後單格淨利潤率 <= 0%，建議放寬價格區間或減少網格數量");
    }
    plan.available_cash_usd = free_local_cash(ctx, s);
    plan.can_afford = plan.per_grid_shares.is_positive() && plan.required_budget_usd <= plan.available_cash_usd;
    if (plan.per_grid_shares.is_positive() && !plan.can_afford) {
        plan.warnings.push_back("目前可用資金（" + std::string(ctx.profile().cur()) + fmt2(plan.available_cash_usd) +
                                "）低於本次網格所需資金（" + std::string(ctx.profile().cur()) + fmt2(plan.required_budget_usd) + "）");
    }
    if (req.trailing_up_enabled && req.trailing_up_cap_price && req.trailing_up_cap_price->is_positive()) {
        const Px cap_px = ctx.market() == core::Market::TW
                              ? market::round_tw_price(*req.trailing_up_cap_price, sym, core::Round::Floor)
                              : market::round_us_price(*req.trailing_up_cap_price, core::Round::Floor);
        if (cap_px <= plan.grid_prices.back()) {
            plan.warnings.push_back("最高上移上限價必須高於網格上限價");
        } else if (req.take_profit_price && req.take_profit_price->is_positive() &&
                   cap_px >= snap_grid_px(*req.take_profit_price, ctx.market(), sym)) {
            plan.warnings.push_back("最高上移上限價必須低於自動止盈價");
        }
    }
    return plan;
}

Json ratio2_json(Ratio r) {
    const std::int64_t scaled = core::mul_div_or_throw(r.raw(), 100, Ratio::kScale, core::Round::HalfEven);
    return storage::codec::raw_to_json(scaled, 2);
}

Json plan_to_json(const ClassicGridPlan& p, const ClassicGridParams& req, const std::string& sym) {
    Json prices = Json::array();
    for (const auto px : p.grid_prices) prices.push_back(px_json(px));
    Json j = Json::object();
    j["symbol"] = sym;
    j["lower_price"] = px_json(req.lower_price);
    j["upper_price"] = px_json(req.upper_price);
    j["grid_count"] = req.grid_count;
    j["grid_mode"] = std::string(storage::enum_name(req.grid_mode));
    j["reference_price"] = px_json(p.reference_price);
    j["grid_prices"] = std::move(prices);
    j["per_grid_shares"] = p.per_grid_shares.count();
    j["per_grid_notional_usd"] = money_json(p.per_grid_notional_usd);
    j["buy_grid_count"] = p.buy_grid_count;
    j["sell_grid_count"] = p.sell_grid_count;
    j["initial_buy_shares"] = p.initial_buy_shares.count();
    j["initial_buy_cost_usd"] = money_json(p.initial_buy_cost_usd);
    j["reserve_buy_cost_usd"] = money_json(p.reserve_buy_cost_usd);
    j["required_budget_usd"] = money_json(p.required_budget_usd);
    j["min_profit_pct"] = ratio2_json(p.min_profit_pct);
    j["max_profit_pct"] = ratio2_json(p.max_profit_pct);
    j["available_cash_usd"] = money_json(p.available_cash_usd);
    j["can_afford"] = p.can_afford;
    j["warnings"] = p.warnings;
    return j;
}

Px resolve_ref_price(EngineContext& ctx, const std::string& sym, std::optional<Px> hint, bool strict_live) {
    if (hint && hint->is_positive() && !strict_live) return *hint;
    const auto q = safe_quote(ctx, sym);
    if (q && q->price.is_positive() && (!strict_live || ctx.profile().paper || quote_usable_for_valuation(ctx, *q))) {
        return q->price;
    }
    // CR-P2-04 / CR-P1-11: on live/sim accounts NEVER fall back to untrusted client hint when live quote is unavailable!
    if (!strict_live && hint && hint->is_positive()) return *hint;
    throw EngineError("無法取得 " + sym + " 目前有效即時市價，請稍後再試");
}

}  // namespace

std::vector<Px> compute_classic_grid_prices(Px lower, Px upper, std::int64_t grid_count,
                                            storage::ClassicGridMode mode, core::Market market,
                                            const std::string& symbol) {
    if (!lower.is_positive() || !upper.is_positive() || lower >= upper) {
        throw EngineError("網格價格區間無效：最高價必須嚴格大於最低價且皆大於 0");
    }
    if (grid_count < kMinGrids || grid_count > kMaxGrids) {
        throw EngineError("網格數量必須介於 " + std::to_string(kMinGrids) + " 至 " + std::to_string(kMaxGrids) + " 格之間");
    }
    const Px lo = snap_grid_px(lower, market, symbol);
    const Px hi = snap_grid_px(upper, market, symbol);
    if (!lo.is_positive() || lo >= hi) {
        throw EngineError("依市場最小跳動單位換算後，最高價必須嚴格大於最低價");
    }
    std::vector<Px> out;
    out.reserve(static_cast<std::size_t>(grid_count + 1));
    out.push_back(lo);
    if (mode == storage::ClassicGridMode::Arithmetic) {
        const std::int64_t span = hi.raw() - lo.raw();
        for (std::int64_t i = 1; i < grid_count; ++i) {
            const std::int64_t raw = lo.raw() + core::mul_div_or_throw(span, i, grid_count, core::Round::HalfEven);
            out.push_back(snap_grid_px(Px::from_raw(raw), market, symbol));
        }
    } else {
        const std::int64_t step = geom_step_ratio(lo, hi, grid_count);
        std::int64_t factor = kGeomScale;
        for (std::int64_t i = 1; i < grid_count; ++i) {
            factor = core::mul_div_or_throw(factor, step, kGeomScale, core::Round::HalfEven);
            const std::int64_t raw = core::mul_div_or_throw(lo.raw(), factor, kGeomScale, core::Round::HalfEven);
            out.push_back(snap_grid_px(Px::from_raw(raw), market, symbol));
        }
    }
    out.push_back(hi);
    for (std::size_t i = 1; i < out.size(); ++i) {
        if (out[i] <= out[i - 1]) {
            throw EngineError("區間價差過窄或網格數過密，依市場最小跳動單位無法拆出 " + std::to_string(grid_count) +
                              " 格不重疊價位，請放寬區間或減少網格數");
        }
    }
    return out;
}

ClassicGridPlan compute_classic_grid_plan(EngineContext& ctx, const ClassicGridParams& req, const std::string& sym,
                                          Px ref_px, const storage::AppSettings& s) {
    return build_plan(ctx, req, sym, ref_px, s);
}

Json classic_grid_plan_to_json(const ClassicGridPlan& p, const ClassicGridParams& req, const std::string& sym) {
    return plan_to_json(p, req, sym);
}

bool classic_grid_has_unknown_order(EngineContext& ctx, const std::string& bot_id,
                                    const std::vector<EngineEvent>& eval_evs) {
    if (std::any_of(eval_evs.begin(), eval_evs.end(), [](const EngineEvent& ev) { return ev.type == "order_unknown"; })) {
        return true;
    }
    for (const auto& o : ctx.db().list_reserved_orders_safe().valid) {
        if (o.bot_id.value_or("") == bot_id &&
            (o.status == core::OrderStatus::Unknown || o.status == core::OrderStatus::PendingSubmit)) {
            return true;
        }
    }
    return false;
}

Json preview_classic_grid(EngineContext& ctx, const ClassicGridParams& req) {
    const std::string sym = validate_symbol_for_market(ctx.market(), req.symbol);
    if (!req.budget_usd.is_positive()) throw EngineError("總投資額必須大於 0");
    const storage::AppSettings s = ctx.settings();
    const Px ref_px = resolve_ref_price(ctx, sym, req.current_price, false);
    const ClassicGridPlan plan = build_plan(ctx, req, sym, ref_px, s);
    return plan_to_json(plan, req, sym);
}

Json create_classic_grid_bot(EngineContext& ctx, OrderGateway& gw, const ClassicGridParams& req) {
    if (!ctx.recovery_complete()) throw EngineError("系統啟動復原尚未完成，請稍候再建立機器人");
    const std::string sym = validate_symbol_for_market(ctx.market(), req.symbol);
    if (!req.budget_usd.is_positive()) throw EngineError("總投資額必須大於 0");
    if (req.trigger_price && !req.trigger_price->is_positive()) throw EngineError("觸發價格必須大於 0");
    // CR-P2-04: snap optional TP/SL/trigger prices to market tick BEFORE validating relative to tick-aligned bounds.
    const Px snapped_lo = snap_grid_px(req.lower_price, ctx.market(), sym);
    const Px snapped_hi = snap_grid_px(req.upper_price, ctx.market(), sym);
    const std::optional<Px> snapped_trig =
        req.trigger_price ? std::optional<Px>(snap_grid_px(*req.trigger_price, ctx.market(), sym)) : std::nullopt;
    const std::optional<Px> snapped_tp =
        req.take_profit_price ? std::optional<Px>(snap_grid_px(*req.take_profit_price, ctx.market(), sym)) : std::nullopt;
    const std::optional<Px> snapped_sl =
        req.stop_loss_price ? std::optional<Px>(snap_grid_px(*req.stop_loss_price, ctx.market(), sym)) : std::nullopt;
    const std::optional<Px> snapped_cap =
        (req.trailing_up_enabled && req.trailing_up_cap_price && req.trailing_up_cap_price->is_positive())
            ? std::optional<Px>(ctx.market() == core::Market::TW
                                    ? market::round_tw_price(*req.trailing_up_cap_price, sym, core::Round::Floor)
                                    : market::round_us_price(*req.trailing_up_cap_price, core::Round::Floor))
            : std::nullopt;
    if (snapped_trig && !snapped_trig->is_positive()) throw EngineError("觸發價格依市場最小跳動單位換算後必須大於 0");
    if (snapped_tp && *snapped_tp <= snapped_hi) {
        throw EngineError("自動止盈價格（對齊跳動檔位後）必須高於網格上限價");
    }
    if (snapped_sl && (!snapped_sl->is_positive() || *snapped_sl >= snapped_lo)) {
        throw EngineError("自動止損價格（對齊跳動檔位後）必須大於 0 且低於網格下限價");
    }
    if (snapped_cap && *snapped_cap <= snapped_hi) {
        throw EngineError("最高上移上限價（對齊跳動檔位後）必須高於網格上限價");
    }
    if (snapped_cap && snapped_tp && *snapped_cap >= *snapped_tp) {
        throw EngineError("最高上移上限價必須低於自動止盈價（達止盈價將直接清倉停機）");
    }
    if (!req.idempotency_key.empty()) {
        if (auto existing = storage::get_idempotency_result(ctx.db(), "bot:" + req.idempotency_key)) {
            const std::string kind = existing->value("kind", std::string("classic_grid_create"));
            if (kind != "classic_grid_create") {
                throw EngineError("冪等鍵衝突：該 X-Idempotency-Key 已用於其他操作");
            }
            const std::string bid = existing->value("bot_id", std::string());
            if (!bid.empty()) {
                if (auto b = ctx.db().get_bot(bid)) {
                    Json out = Json::object();
                    out["bot"] = bot_json(*b);
                    out["idempotent_replay"] = true;
                    return out;
                }
            }
        }
    }
    const storage::AppSettings s = ctx.settings();
    // P2-3: refuse creating a new ClassicGrid bot while Kill Switch is engaged (replays checked above still succeed).
    if (ctx.kill().latched() || ctx.kill().is_active(s.kill_switch)) {
        throw EngineError("緊急停止（Kill Switch）啟動中，禁止建立普通網格機器人");
    }
    const Px ref_px = resolve_ref_price(ctx, sym, req.current_price, !ctx.profile().paper);
    const ClassicGridPlan plan = build_plan(ctx, req, sym, ref_px, s);
    if (!plan.per_grid_shares.is_positive()) {
        throw EngineError(plan.warnings.empty() ? "投資額不足以配置每格至少 1 股" : plan.warnings.front());
    }
    if (!plan.min_profit_pct.is_positive()) {
        throw EngineError("每格扣除手續費與交易稅後淨利潤率 <= 0%，請放寬價格區間或減少網格數量");
    }

    storage::BotConfig bot;
    bot.id = new_id("bot-", 8);
    const std::string base_name(core::text::py_strip(req.name));
    bot.name = base_name.empty() ? (sym + " 普通網格") : base_name;
    bot.symbol = sym;
    bot.strategy_type = storage::StrategyType::ClassicGrid;
    bot.execution_mode = storage::ExecutionMode::FullAuto;
    bot.broker_mode = ctx.broker().broker_type();
    bot.status = core::BotStatus::Monitoring;
    bot.budget_usd = r2(req.budget_usd);
    bot.skim_ratio_pct = Ratio{};  // Classic grid keeps profits explicitly withdrawable via extract-profit!
    bot.slippage_limit_pct = req.slippage_limit_pct;
    bot.auto_reset_cycle = false;
    bot.reference_high = plan.grid_prices.back();
    bot.tranche_weights.clear();
    bot.buy_drops_pct.clear();
    if (!req.idempotency_key.empty()) bot.idempotency_key = req.idempotency_key;

    storage::ClassicGridConfig cg;
    cg.lower_price = plan.grid_prices.front();
    cg.upper_price = plan.grid_prices.back();
    cg.grid_count = req.grid_count;
    cg.grid_mode = req.grid_mode;
    cg.trigger_price = snapped_trig;
    if (snapped_trig && snapped_trig->is_positive()) {
        cg.trigger_direction_down = (*snapped_trig <= ref_px);
        cg.trigger_activated = false;
    } else {
        cg.trigger_activated = true;
    }
    cg.take_profit_price = snapped_tp;
    cg.stop_loss_price = snapped_sl;
    cg.initial_buy_enabled = req.initial_buy_enabled;
    // CR-P2-04: when waiting on trigger_price, do NOT prematurely lock initial_buy_done based on pre-trigger price.
    cg.initial_buy_done = !req.initial_buy_enabled || (cg.trigger_activated && !plan.initial_buy_shares.is_positive());
    cg.trailing_up_enabled = req.trailing_up_enabled;
    cg.trailing_up_cap_price = snapped_cap;
    cg.per_grid_shares = plan.per_grid_shares;
    cg.grid_prices = plan.grid_prices;
    cg.levels.reserve(static_cast<std::size_t>(req.grid_count));
    for (std::int64_t i = 0; i < req.grid_count; ++i) {
        storage::ClassicGridLevel lv;
        lv.index = i;
        lv.buy_price = plan.grid_prices[static_cast<std::size_t>(i)];
        lv.sell_price = plan.grid_prices[static_cast<std::size_t>(i + 1)];
        cg.levels.push_back(std::move(lv));
    }
    bot.classic_grid = std::move(cg);

    const std::string now = ctx.now_iso();
    ctx.db().atomic([&] {
        bot = ctx.db().save_bot(bot, now);
        if (!req.idempotency_key.empty()) {
            storage::save_idempotency_result(
                ctx.db(), "bot:" + req.idempotency_key,
                Json{{"kind", "classic_grid_create"}, {"bot_id", bot.id}}, now);
        }
    });
    ctx.touch();

    // Immediately run one evaluation tick so Paper / open-RTH initial buy & active resting orders fire right away.
    // P1-4: never silently swallow SubmitKind::Unknown — surface explicit unknown flags so UI retains idempotency key.
    const auto eval_evs = evaluate_classic_grid_bot(ctx, gw, bot.id);
    if (auto fresh = ctx.db().get_bot(bot.id)) bot = std::move(*fresh);
    const bool init_unknown = classic_grid_has_unknown_order(ctx, bot.id, eval_evs);

    Json out = Json::object();
    out["bot"] = bot_json(bot);
    out["plan"] = plan_to_json(plan, req, sym);
    out["idempotent_replay"] = false;
    out["initial_order_unknown"] = init_unknown;
    out["unknown"] = init_unknown;
    if (init_unknown) {
        out["message"] = "⚠️ 普通網格 " + sym + " 已建立，但開單底倉／掛單送出結果不明（券商回應逾時），請先至" +
                         std::string(ctx.profile().broker_check_hint()) + "核對委託狀態，切勿重複建立！";
    }
    return out;
}

Json extract_classic_grid_profit(EngineContext& ctx, const std::string& bot_id,
                                 std::optional<Money> amount_opt, const std::string& idempotency_key) {
    if (!ctx.recovery_complete()) throw EngineError("系統啟動復原尚未完成，暫時禁止提取網格套利資金");
    if (idempotency_key.empty()) throw EngineError("提取網格套利資金必須提供 X-Idempotency-Key");
    if (auto prev = storage::get_idempotency_result(ctx.db(), "grid_extract:" + idempotency_key)) {
        const std::string kind = prev->value("kind", std::string());
        const std::string prev_bot = prev->value("bot_id", std::string());
        if ((!kind.empty() && kind != "classic_grid_extract") || (!prev_bot.empty() && prev_bot != bot_id)) {
            throw EngineError("冪等鍵衝突：該 X-Idempotency-Key 已用於其他機器人或操作");
        }
        Json replay = *prev;
        replay["idempotent_replay"] = true;
        return replay;
    }
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) throw EngineError("找不到該機器人");
    if (bot->strategy_type != storage::StrategyType::ClassicGrid || !bot->classic_grid) {
        throw EngineError("僅普通網格（Classic Grid）支援提取網格套利資金");
    }
    assert_no_pending_price_finalization(ctx, bot_id, {}, false, "普通網格機器人");
    const auto& cg = *bot->classic_grid;
    const Money bot_withdrawable = r2(max_money(cg.realized_grid_profit_usd - cg.extracted_profit_usd, Money{}));
    if (!bot_withdrawable.is_positive()) {
        throw EngineError("目前尚無可提取的網格套利資金（可提取金額為 0）");
    }

    // CR-P1-02: cap against free local cash AND (for non-paper accounts) verified safe_withdrawable_usd (strict Fail-Closed!).
    const storage::AppSettings s = ctx.settings();
    const storage::AccountPools cur_pools = ctx.pools();
    Money account_cap = free_local_cash(ctx, s);
    if (!ctx.profile().paper) {
        const Json sw = compute_safe_withdrawable(ctx, false);
        const bool verified = sw.value("broker_verified", false);
        if (!verified) {
            throw EngineError("實盤券商交割戶餘額尚未完成對帳驗證，暫時無法安全提取網格套利資金");
        }
        if (!sw.contains("safe_withdrawable_usd") || !sw["safe_withdrawable_usd"].is_number()) {
            throw EngineError("實盤可安全轉出餘額計算欄位缺失（Fail-Closed），暫停提取網格套利資金");
        }
        const Money safe_cash = Money::from_raw(storage::codec::number_to_raw(
            sw["safe_withdrawable_usd"], Money::kDecimals, {}, "safe_withdrawable_usd"));
        // safe_withdrawable_usd already includes existing skimmed_cash_pool_usd; only surplus beyond already-skimmed can be newly earmarked.
        const Money newly_earmarkable = r2(max_money(safe_cash - cur_pools.skimmed_cash_pool_usd, Money{}));
        account_cap = min_money(account_cap, newly_earmarkable);
    }
    const Money max_extract = r2(min_money(bot_withdrawable, account_cap));
    if (!max_extract.is_positive()) {
        throw EngineError("帳上可用現金或可安全轉出餘額不足，目前無法從網格提取資金（請確認無在途買單佔用或未結交割款）");
    }
    const Money amount = amount_opt ? r2(*amount_opt) : max_extract;
    if (!amount.is_positive()) throw EngineError("提取金額必須大於 0");
    if (amount > max_extract) {
        throw EngineError("提取金額超過目前可安全提取上限（上限 " + std::string(ctx.profile().cur()) + fmt2(max_extract) + "）");
    }

    const std::string now = ctx.now_iso();
    storage::AccountPools updated_pools;
    Json response;
    ctx.db().atomic([&] {
        auto fresh = ctx.db().get_bot(bot_id);
        if (!fresh || !fresh->classic_grid) throw EngineError("找不到該機器人");
        storage::AccountPools pools = ctx.pools();
        const Money fresh_free = free_local_cash(ctx, s);
        const Money fresh_bot_w = r2(max_money(fresh->classic_grid->realized_grid_profit_usd -
                                               fresh->classic_grid->extracted_profit_usd, Money{}));
        if (amount > fresh_bot_w || amount > pools.broker_cash_usd || amount > fresh_free) {
            throw EngineError("餘額或可用現金已異動，請重新整理後再提取");
        }
        fresh->classic_grid->extracted_profit_usd = r2(fresh->classic_grid->extracted_profit_usd + amount);
        fresh->skimmed_profit_usd = r2(fresh->skimmed_profit_usd + amount);
        pools.broker_cash_usd = r2(pools.broker_cash_usd - amount);
        pools.skimmed_cash_pool_usd = r2(pools.skimmed_cash_pool_usd + amount);
        updated_pools = ctx.save_pools(pools);
        *fresh = ctx.db().save_bot(*fresh, now);

        storage::CashflowEntry cf;
        cf.id = new_id("cf-", 8);
        cf.bot_id = fresh->id;
        cf.bot_name = fresh->name;
        cf.symbol = fresh->symbol;
        cf.cycle_count = fresh->cycle_count;
        cf.tier_label = "提取網格套利資金（轉入可安全轉出池）";
        cf.profit_skimmed_usd = amount;
        cf.created_at = now;
        ctx.db().save_ledger_entry(cf);

        const Money rem = r2(max_money(fresh->classic_grid->realized_grid_profit_usd -
                                       fresh->classic_grid->extracted_profit_usd, Money{}));
        response = Json::object();
        response["kind"] = "classic_grid_extract";
        response["bot_id"] = fresh->id;
        response["bot"] = bot_json(*fresh);
        response["pools"] = storage::codec::encode_pools(updated_pools);
        response["extracted_amount_usd"] = money_json(amount);
        response["remaining_withdrawable_usd"] = money_json(rem);
        response["idempotent_replay"] = false;
        storage::save_idempotency_result(ctx.db(), "grid_extract:" + idempotency_key, response, now);
    });
    ctx.touch();
    Json evp = Json::object();
    evp["bot_id"] = bot_id;
    evp["symbol"] = bot->symbol;
    evp["extracted_amount_usd"] = money_json(amount);
    evp["message"] = "已自普通網格 " + bot->name + " 提取套利資金 " + std::string(ctx.profile().cur()) + fmt2(amount) +
                     " 至可安全轉出池（不計入網格本金）";
    ctx.emit_and_notify(make_event("grid_profit_extracted", std::move(evp)));
    return response;
}

void cancel_classic_grid_orders_for_ex_div(EngineContext& ctx, const std::vector<std::string>& bot_ids) {
    std::set<std::string> cg_ids;
    for (const auto& id : bot_ids) {
        if (const auto b = ctx.db().get_bot(id); b && b->strategy_type == storage::StrategyType::ClassicGrid) {
            cg_ids.insert(id);
        }
    }
    if (cg_ids.empty()) return;
    for (const auto& o : ctx.db().list_reserved_orders_safe().valid) {
        if (o.bot_id && cg_ids.count(*o.bot_id) != 0 &&
            (o.status == core::OrderStatus::Submitted || o.status == core::OrderStatus::PartiallyFilled)) {
            (void)request_cancel_order(ctx, o.id, "台股除息等比換算普通網格，撤銷除息前掛單");
        }
    }
}

bool scale_classic_grid_for_ex_dividend(EngineContext& ctx, storage::BotConfig& bot, Px reference, Px close) {
    (void)ctx;
    if (bot.strategy_type != storage::StrategyType::ClassicGrid || !bot.classic_grid || !reference.is_positive() ||
        !close.is_positive()) {
        return true;
    }
    auto& cg = *bot.classic_grid;
    auto sc = [&](Px p, core::Round mode) -> Px {
        return market::round_tw_price(mul_px(p, reference.raw(), close.raw(), core::Round::HalfEven), bot.symbol, mode);
    };
    std::vector<Px> next_prices;
    next_prices.reserve(cg.grid_prices.size());
    for (const Px p : cg.grid_prices) next_prices.push_back(sc(p, core::Round::HalfUp));
    bool ok = next_prices.size() == static_cast<std::size_t>(cg.grid_count + 1) && next_prices.size() >= 3 &&
              next_prices.front().is_positive();
    for (std::size_t i = 1; ok && i < next_prices.size(); ++i) {
        if (next_prices[i] <= next_prices[i - 1]) ok = false;
    }
    if (!ok) {
        bot.is_paused = true;
        bot.status = core::BotStatus::Paused;
        bot.pause_reason = "ex_dividend_grid_collapse";
        return false;
    }
    cg.grid_prices = next_prices;
    cg.lower_price = next_prices.front();
    cg.upper_price = next_prices.back();
    for (std::size_t i = 0; i < cg.levels.size() && (i + 1) < next_prices.size(); ++i) {
        cg.levels[i].buy_price = next_prices[i];
        cg.levels[i].sell_price = next_prices[i + 1];
        cg.levels[i].active_buy_order_id.reset();
        cg.levels[i].active_sell_order_id.reset();
    }
    if (cg.trigger_price && cg.trigger_price->is_positive()) cg.trigger_price = sc(*cg.trigger_price, core::Round::HalfUp);
    if (cg.take_profit_price && cg.take_profit_price->is_positive()) {
        cg.take_profit_price = sc(*cg.take_profit_price, core::Round::Ceil);
    }
    if (cg.stop_loss_price && cg.stop_loss_price->is_positive()) {
        cg.stop_loss_price = sc(*cg.stop_loss_price, core::Round::Floor);
    }
    if (cg.trailing_up_cap_price && cg.trailing_up_cap_price->is_positive()) {
        cg.trailing_up_cap_price = sc(*cg.trailing_up_cap_price, core::Round::Floor);
    }
    return true;
}

Money classic_grid_waiting_buy_reserve(EngineContext& ctx, const storage::AppSettings& s, const storage::BotConfig& bot) {
    if (bot.strategy_type != storage::StrategyType::ClassicGrid || !bot.classic_grid) return Money{};
    const auto& cg = *bot.classic_grid;
    if (cg.exit_active || !cg.per_grid_shares.is_positive()) return Money{};
    const auto safe_orders = ctx.db().list_reserved_orders_safe(true);
    if (!safe_orders.corrupt.empty()) {
        throw storage::codec::CodecError("orders 資料表存在損毀列（" + safe_orders.corrupt.front().id + "），無法安全計算普通網格預留資金");
    }
    const std::optional<Money> monthly =
        ctx.market() == core::Market::US ? std::optional<Money>(ctx.monthly_volume()) : std::nullopt;
    // Exclude levels with active resting buy orders and cap by remaining bot budget so in-flight initial buys never double-count.
    std::set<std::int64_t> open_buy_levels;
    Money bot_open_buy_res;
    for (const auto& o : safe_orders.valid) {
        if (o.bot_id.value_or("") != bot.id || o.action != core::Action::Buy) continue;
        if (o.leg_type == storage::LegType::Tranche) open_buy_levels.insert(o.leg_index);
        const Shares rem = reserved_quantity(ctx, o);
        if (!rem.is_positive()) continue;
        if (const auto unit = buy_reserve_unit_price(ctx, o)) {
            FeeArgs fa;
            fa.monthly_base = monthly;
            bot_open_buy_res = r2(bot_open_buy_res + buy_cash_reserve_net(ctx, rem, *unit, o.symbol, fa, s));
        }
    }
    Money total;
    for (const auto& lv : cg.levels) {
        if (lv.holding_shares.is_positive() || open_buy_levels.count(lv.index) != 0) continue;
        FeeArgs fa;
        fa.monthly_base = monthly;
        total = r2(total + buy_cash_reserve_net(ctx, cg.per_grid_shares, lv.buy_price, bot.symbol, fa, s));
    }
    if (bot.budget_usd.is_positive()) {
        const Money rem_budget = r2(max_money(bot.budget_usd - bot.total_cost_basis - bot_open_buy_res, Money{}));
        total = min_money(total, rem_budget);
    }
    return total;
}

Json arm_classic_grid_manual_exit(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id,
                                  const std::string& idempotency_key) {
    if (!ctx.recovery_complete()) throw EngineError("系統啟動復原尚未完成，請稍候再操作");
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot || bot->strategy_type != storage::StrategyType::ClassicGrid || !bot->classic_grid) {
        throw EngineError("找不到普通網格機器人");
    }
    if (!bot->total_shares.is_positive()) throw EngineError("目前持倉為 0，無法賣出");
    // Cancel any open non-exit orders first so live async cancels begin releasing locked shares immediately.
    for (const auto& o : ctx.db().list_reserved_orders_safe().valid) {
        if (o.bot_id.value_or("") == bot->id &&
            !(o.leg_type == storage::LegType::ManualBot && (o.leg_index == -2 || o.leg_index == -3)) &&
            (o.status == core::OrderStatus::Submitted || o.status == core::OrderStatus::PartiallyFilled)) {
            (void)request_cancel_order(ctx, o.id, "普通網格手動全部清倉，先撤銷既有掛單");
        }
    }
    const std::string now = ctx.now_iso();
    ctx.db().atomic([&] {
        auto fresh = ctx.db().get_bot(bot_id);
        if (!fresh || !fresh->classic_grid) throw EngineError("找不到普通網格機器人");
        fresh->is_paused = false;
        fresh->buy_paused = true;
        fresh->pause_reason.reset();
        if (core::can_transition(fresh->status, core::BotStatus::Holding)) fresh->status = core::BotStatus::Holding;
        fresh->classic_grid->exit_active = true;
        fresh->classic_grid->exit_reason = "classic_grid_manual_exit";
        (void)ctx.db().save_bot(*fresh, now);
    });
    notify_local_buy_reservation_released(ctx);
    ctx.touch();

    // Immediately step the persistent exit state machine (liquidates synchronously in RTH if shares are free;
    // stays armed with exit_active=true across off-hours, live async cancel, or TW T+0 lock until cleared).
    // P2-05: inspect returned events and reserved orders so SubmitKind::Unknown is surfaced explicitly to the UI!
    const auto eval_evs = evaluate_classic_grid_bot(ctx, gw, bot_id, true);
    auto after = ctx.db().get_bot(bot_id);
    const bool has_unknown = classic_grid_has_unknown_order(ctx, bot_id, eval_evs);
    const bool cleared = !has_unknown && after && !after->total_shares.is_positive() &&
                         (!after->classic_grid || !after->classic_grid->exit_active);

    Json res = Json::object();
    res["event"] = has_unknown ? "order_unknown" : (cleared ? "order_filled" : "classic_grid_exit_armed");
    res["queued"] = !cleared && !has_unknown;
    res["unknown"] = has_unknown;
    if (after) res["bot"] = bot_json(*after);
    res["message"] = has_unknown
                         ? ("⚠️ 普通網格 " + bot->symbol + " 清倉委託送出結果不明（券商回應逾時），請先至" +
                            std::string(ctx.profile().broker_check_hint()) + "確認委託狀態，切勿重複賣出！")
                         : (cleared
                                ? ("已完成普通網格 " + bot->symbol + " 手動全部清倉並暫停機器人")
                                : ("已啟動普通網格 " + bot->symbol +
                                   " 全倉退出模式（已停止買進並撤銷舊掛單；將於可賣時段／撤單確認／T+0 解鎖後自動以保護限價清倉並暫停）"));
    if (!idempotency_key.empty() && !has_unknown) {
        Json cached = Json::object();
        cached["kind"] = "manual_bot";
        cached["result"] = res;
        storage::save_idempotency_result(ctx.db(), idempotency_key, cached, ctx.now_iso());
    }
    ctx.emit_and_notify(make_event(has_unknown ? "order_unknown" : (cleared ? "classic_grid_manual_exit" : "classic_grid_exit_armed"), res));
    return res;
}

}  // namespace gt::engine
