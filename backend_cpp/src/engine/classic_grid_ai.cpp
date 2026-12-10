// GridTrader Stage 2.3 - Zero-float quantitative Classic Spot Grid AI parameter recommender & OHLC reference backtest.
#include "engine/classic_grid_ai.hpp"

#include "core/civil_time.hpp"
#include "core/fixed.hpp"
#include "core/int128.hpp"
#include "engine/bot_rules.hpp"
#include "engine/calculator.hpp"
#include "engine/order_guards.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "market/tick_size.hpp"
#include "storage/codec_common.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <vector>

namespace gt::engine {
namespace {

constexpr std::size_t kMinQuantBars = 15;
constexpr std::int64_t kMinGrids = 2;
constexpr std::int64_t kMaxGrids = 60;
constexpr std::int64_t kMaxAprRaw = 99'999'000'000LL;  // 999.99% in Ratio units (1e8)

// Exact integer square root of unsigned 128-bit integer via 64-step binary search (zero binary floats, zero overflow).
std::uint64_t isqrt_u128(core::wide::U128 n) noexcept {
    std::uint64_t lo = 0;
    std::uint64_t hi = std::numeric_limits<std::uint64_t>::max();
    while (lo < hi) {
        const std::uint64_t mid = lo + ((hi - lo) >> 1U) + 1U;
        if (core::wide::cmp(core::wide::mul_64x64(mid, mid), n) <= 0) {
            lo = mid;
        } else {
            hi = mid - 1U;
        }
    }
    return lo;
}

Px market_tick(core::Market m, const std::string& sym, Px ref_px) noexcept {
    if (m == core::Market::TW) return market::tw_tick_size(ref_px, market::is_tw_etf(sym));
    return market::us_tick_size(ref_px);
}

Px snap_px(Px raw, core::Market m, const std::string& sym, core::Round dir) {
    if (m == core::Market::TW) return market::round_tw_price(raw, sym, dir);
    return market::round_us_price(raw, dir);
}

Json ratio2_json(Ratio r) {
    const std::int64_t scaled = core::mul_div_or_throw(r.raw(), 100, Ratio::kScale, core::Round::HalfEven);
    return storage::codec::raw_to_json(scaled, 2);
}

Money estimate_cell_fee(EngineContext& ctx, core::Action act, Shares qty, Px price, const std::string& sym,
                        const storage::AppSettings& s) {
    FeeArgs fa;
    fa.order_type = core::OrderType::Lmt;
    fa.tif = to_core_tif(default_tif(ctx));
    if (ctx.profile().tw()) fa.actual_lot = tw_lot_for(qty);
    return ctx.calc_fees(act, qty, price, sym, fa, &s).total_fees;
}

std::vector<storage::KBar> sanitize_bars(const std::vector<storage::KBar>& raw) {
    std::vector<storage::KBar> out;
    out.reserve(raw.size());
    for (const auto& b : raw) {
        if (!b.open.is_positive() || !b.high.is_positive() || !b.low.is_positive() || !b.close.is_positive()) {
            continue;
        }
        storage::KBar c = b;
        c.high = core::max_of(c.high, core::max_of(c.open, c.close));
        c.low = core::min_of(c.low, core::min_of(c.open, c.close));
        if (!out.empty() && !c.time.empty() && out.back().time == c.time) {
            out.back() = c;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

// Resolve reference price safely: paper may honor client hint; live/sim NEVER trusts untrusted client price hints.
Px resolve_ai_ref_price(EngineContext& ctx, const std::string& sym, const ClassicGridAiParams& req,
                        const std::vector<storage::KBar>& clean_bars) {
    if (ctx.profile().paper && req.current_price && req.current_price->is_positive()) {
        return *req.current_price;
    }
    if (const auto q = safe_quote(ctx, sym); q && q->price.is_positive()) {
        if (ctx.profile().paper || quote_usable_for_valuation(ctx, *q)) return q->price;
        // Read-only recommender: on live off-hours/weekends, a stale broker/Yahoo quote is still better than failing.
        if (clean_bars.empty()) return q->price;
    }
    if (!clean_bars.empty() && clean_bars.back().close.is_positive()) {
        return clean_bars.back().close;
    }
    try {
        const auto bq = ctx.broker().get_browse_quote(sym);
        if (bq.price.is_positive()) return bq.price;
    } catch (const std::exception&) {
    }
    throw EngineError("無法取得 " + sym + " 目前參考價或歷史收盤價，請稍後再試");
}

struct VolStats {
    bool fallback_used{false};
    Px atr_14;
    Ratio atr_14_pct;
    Px boll_lower;
    Px boll_upper;
    Px pct05_low;
    Px pct95_high;
    Px lower_price;
    Px upper_price;
    Ratio range_width_pct;
    std::size_t bars_used{0};
};

VolStats compute_vol_stats(core::Market market, const std::string& sym, Px ref_px, std::int64_t horizon_days,
                           const std::vector<storage::KBar>& clean_bars) {
    VolStats st;
    const std::size_t h_sz = static_cast<std::size_t>(horizon_days);
    const std::size_t win_start = clean_bars.size() > h_sz ? (clean_bars.size() - h_sz) : 0;
    const std::size_t n = clean_bars.size() - win_start;
    st.bars_used = n;

    // 1. ATR(14) using up to 14 most recent True Ranges (fallback to 2.0% of ref_px if < 2 bars).
    if (clean_bars.size() >= 2) {
        const std::size_t tr_end = clean_bars.size();
        const std::size_t tr_cnt = std::min<std::size_t>(14, tr_end - 1);
        const std::size_t tr_begin = tr_end - tr_cnt;
        core::wide::U128 tr_sum{};
        for (std::size_t i = tr_begin; i < tr_end; ++i) {
            const std::int64_t hi = clean_bars[i].high.raw();
            const std::int64_t lo = clean_bars[i].low.raw();
            const std::int64_t pc = clean_bars[i - 1].close.raw();
            const std::int64_t r1 = hi - lo;
            const std::int64_t r2 = hi >= pc ? (hi - pc) : (pc - hi);
            const std::int64_t r3 = lo >= pc ? (lo - pc) : (pc - lo);
            const std::uint64_t tr = static_cast<std::uint64_t>(std::max({r1, r2, r3, std::int64_t{0}}));
            core::wide::U128 next{};
            if (core::wide::add(tr_sum, core::wide::U128{0, tr}, next)) tr_sum = next;
        }
        core::wide::U128 q{};
        std::uint64_t rem = 0;
        core::wide::divmod(tr_sum, static_cast<std::uint64_t>(tr_cnt), q, rem);
        const std::uint64_t atr_u = q.hi != 0 ? static_cast<std::uint64_t>(ref_px.raw()) : q.lo;
        st.atr_14 = Px::from_raw(std::max<std::int64_t>(
            1, static_cast<std::int64_t>(std::min<std::uint64_t>(atr_u, static_cast<std::uint64_t>(INT64_MAX / 8)))));
    } else {
        st.atr_14 = Px::from_raw(std::max<std::int64_t>(1, core::mul_div_or_throw(ref_px.raw(), 2, 100, core::Round::HalfEven)));
    }
    st.atr_14_pct = Ratio::from_raw(core::mul_div_or_throw(st.atr_14.raw(), 100 * Ratio::kScale, ref_px.raw(), core::Round::HalfEven));

    std::int64_t raw_lo = 0;
    std::int64_t raw_hi = 0;
    if (n < kMinQuantBars) {
        st.fallback_used = true;
        const std::int64_t pct = horizon_days <= 30 ? 10 : (horizon_days <= 60 ? 15 : 22);
        raw_lo = core::mul_div_or_throw(ref_px.raw(), 100 - pct, 100, core::Round::Floor);
        raw_hi = core::mul_div_or_throw(ref_px.raw(), 100 + pct, 100, core::Round::Ceil);
        st.boll_lower = Px::from_raw(std::max<std::int64_t>(1, raw_lo));
        st.boll_upper = Px::from_raw(std::max<std::int64_t>(raw_lo + 1, raw_hi));
        st.pct05_low = st.boll_lower;
        st.pct95_high = st.boll_upper;
    } else {
        // 2. Mean & exact U128 population standard deviation of close prices over window.
        core::wide::U128 sum_c{};
        std::vector<std::int64_t> lows;
        std::vector<std::int64_t> highs;
        lows.reserve(n);
        highs.reserve(n);
        for (std::size_t i = win_start; i < clean_bars.size(); ++i) {
            const auto& b = clean_bars[i];
            core::wide::U128 next{};
            if (core::wide::add(sum_c, core::wide::U128{0, static_cast<std::uint64_t>(b.close.raw())}, next)) sum_c = next;
            lows.push_back(b.low.raw());
            highs.push_back(b.high.raw());
        }
        core::wide::U128 mean_q{};
        std::uint64_t mean_r = 0;
        core::wide::divmod(sum_c, static_cast<std::uint64_t>(n), mean_q, mean_r);
        const std::int64_t mean_raw = static_cast<std::int64_t>(mean_q.lo);

        core::wide::U128 sum_sq{};
        for (std::size_t i = win_start; i < clean_bars.size(); ++i) {
            const std::int64_t c = clean_bars[i].close.raw();
            const std::uint64_t diff = static_cast<std::uint64_t>(c >= mean_raw ? (c - mean_raw) : (mean_raw - c));
            const core::wide::U128 sq = core::wide::mul_64x64(diff, diff);
            core::wide::U128 next{};
            if (core::wide::add(sum_sq, sq, next)) {
                sum_sq = next;
            } else {
                sum_sq = core::wide::kI128MaxMag;
            }
        }
        core::wide::U128 var_q{};
        std::uint64_t var_r = 0;
        core::wide::divmod(sum_sq, static_cast<std::uint64_t>(n), var_q, var_r);
        const std::uint64_t sigma_u = isqrt_u128(var_q);
        const std::int64_t sigma_raw = static_cast<std::int64_t>(std::min<std::uint64_t>(sigma_u, static_cast<std::uint64_t>(INT64_MAX / 16)));

        const std::int64_t k_tenths = horizon_days >= 120 ? 22 : 20;
        const std::int64_t band = core::mul_div_or_throw(sigma_raw, k_tenths, 10, core::Round::HalfEven);
        const std::int64_t boll_lo = std::max<std::int64_t>(1, mean_raw > band ? (mean_raw - band) : 1);
        const std::int64_t boll_hi = core::checked_add(mean_raw, band);

        // 3. 5% low and 95% high historical percentiles.
        std::sort(lows.begin(), lows.end());
        std::sort(highs.begin(), highs.end());
        const std::size_t idx05 = (5U * (n - 1U)) / 100U;
        const std::size_t idx95 = std::min<std::size_t>(n - 1U, (95U * (n - 1U) + 99U) / 100U);
        const std::int64_t p05 = lows[idx05];
        const std::int64_t p95 = highs[idx95];

        st.boll_lower = Px::from_raw(boll_lo);
        st.boll_upper = Px::from_raw(boll_hi);
        st.pct05_low = Px::from_raw(p05);
        st.pct95_high = Px::from_raw(p95);

        raw_lo = boll_lo > 1 ? core::div_round_or_throw(core::checked_add(boll_lo, p05), 2, core::Round::Floor) : p05;
        raw_hi = core::div_round_or_throw(core::checked_add(boll_hi, p95), 2, core::Round::Ceil);
    }

    // 4. Cushion around ref_px (ensure grid wraps current price with >= max(2*ATR14, 3%/4%/5% * ref_px)) & outlier caps.
    const std::int64_t cushion_pct = horizon_days <= 30 ? 3 : (horizon_days <= 60 ? 4 : 5);
    const std::int64_t min_cushion = std::max<std::int64_t>(
        core::checked_mul(st.atr_14.raw(), 2),
        core::mul_div_or_throw(ref_px.raw(), cushion_pct, 100, core::Round::Ceil));
    const std::int64_t max_down_pct = horizon_days <= 30 ? 35 : (horizon_days <= 60 ? 45 : 55);
    const std::int64_t max_up_pct = horizon_days <= 30 ? 45 : (horizon_days <= 60 ? 65 : 90);
    const std::int64_t min_allowed_lo = std::max<std::int64_t>(1, core::mul_div_or_throw(ref_px.raw(), 100 - max_down_pct, 100, core::Round::Floor));
    const std::int64_t max_allowed_hi = core::mul_div_or_throw(ref_px.raw(), 100 + max_up_pct, 100, core::Round::Ceil);

    std::int64_t clamped_lo = std::min<std::int64_t>(raw_lo, ref_px.raw() > min_cushion ? (ref_px.raw() - min_cushion) : min_allowed_lo);
    clamped_lo = std::max<std::int64_t>(clamped_lo, min_allowed_lo);
    std::int64_t clamped_hi = std::max<std::int64_t>(raw_hi, core::checked_add(ref_px.raw(), min_cushion));
    clamped_hi = std::min<std::int64_t>(clamped_hi, max_allowed_hi);

    // 5. Snap conservatively outward to market ticks and guarantee at least 2 tick intervals.
    const Px tick = market_tick(market, sym, ref_px);
    Px lo_px = snap_px(Px::from_raw(clamped_lo), market, sym, core::Round::Floor);
    Px hi_px = snap_px(Px::from_raw(clamped_hi), market, sym, core::Round::Ceil);
    if (!lo_px.is_positive()) lo_px = tick;
    if (lo_px >= ref_px && ref_px > tick) {
        lo_px = snap_px(Px::from_raw(ref_px.raw() - tick.raw()), market, sym, core::Round::Floor);
        if (!lo_px.is_positive()) lo_px = tick;
    }
    if (hi_px <= ref_px) {
        hi_px = snap_px(Px::from_raw(core::checked_add(ref_px.raw(), tick.raw())), market, sym, core::Round::Ceil);
    }
    const Px min_span = Px::from_raw(core::checked_mul(tick.raw(), 2));
    if (hi_px.raw() - lo_px.raw() < min_span.raw()) {
        hi_px = snap_px(Px::from_raw(core::checked_add(lo_px.raw(), min_span.raw())), market, sym, core::Round::Ceil);
    }

    st.lower_price = lo_px;
    st.upper_price = hi_px;
    st.range_width_pct = Ratio::from_raw(
        core::mul_div_or_throw(hi_px.raw() - lo_px.raw(), 100 * Ratio::kScale, lo_px.raw(), core::Round::HalfEven));
    return st;
}

struct BacktestStats {
    std::int64_t days{0};
    std::int64_t arbitrage_count{0};
    Money grid_profit_usd;
    Ratio grid_apr_pct;
    Ratio total_return_pct;
    Ratio max_drawdown_pct;
    Ratio in_range_days_pct;
};

BacktestStats run_ohlc_backtest(EngineContext& ctx, const storage::AppSettings& s, const std::string& sym,
                                const ClassicGridPlan& plan, bool initial_buy_enabled,
                                const std::vector<storage::KBar>& clean_bars, std::int64_t horizon_days) {
    BacktestStats bt;
    if (clean_bars.empty() || plan.grid_prices.size() < 2) return bt;
    const std::size_t h_sz = static_cast<std::size_t>(horizon_days);
    const std::size_t win_start = clean_bars.size() > h_sz ? (clean_bars.size() - h_sz) : 0;
    const std::size_t days = clean_bars.size() - win_start;
    if (days == 0) return bt;

    const std::size_t n_cells = plan.grid_prices.size() - 1;
    const Shares qty = plan.per_grid_shares.is_positive() ? plan.per_grid_shares : Shares::of(1);
    const Px lower = plan.grid_prices.front();
    const Px upper = plan.grid_prices.back();
    const Px start_px = clean_bars[win_start].open;

    std::vector<bool> holding(n_cells, false);
    std::vector<Money> entry_cost(n_cells);
    Money cash;
    Money init_cap;
    Shares held_shares;

    for (std::size_t i = 0; i < n_cells; ++i) {
        const Px bp = plan.grid_prices[i];
        const Px sp = plan.grid_prices[i + 1];
        if (initial_buy_enabled && bp >= start_px && sp > start_px) {
            const Money g = notional_2dp(start_px, qty);
            const Money cost = r2(g + estimate_cell_fee(ctx, core::Action::Buy, qty, start_px, sym, s));
            holding[i] = true;
            entry_cost[i] = cost;
            init_cap = r2(init_cap + cost);
            held_shares = held_shares + qty;
        } else {
            const Money g = notional_2dp(bp, qty);
            const Money res = r2(g + estimate_cell_fee(ctx, core::Action::Buy, qty, bp, sym, s));
            cash = r2(cash + res);
            init_cap = r2(init_cap + res);
        }
    }

    // P2-4: track prev_p so pure dip-buy mode only triggers WaitingBuy cells when price strictly crosses downward
    // through grid_prices[i] (aligns with live lv.buy_price < eval_px; never buys upper levels on day 1 below them).
    Px prev_p = start_px;
    auto process_price = [&](Px p) {
        if (p < prev_p) {
            for (std::size_t i = 0; i < n_cells; ++i) {
                const Px bp = plan.grid_prices[i];
                if (!holding[i] && bp >= p && bp <= prev_p) {
                    const Money cost = r2(notional_2dp(bp, qty) + estimate_cell_fee(ctx, core::Action::Buy, qty, bp, sym, s));
                    if (cash >= cost) {
                        cash = r2(cash - cost);
                        holding[i] = true;
                        entry_cost[i] = cost;
                        held_shares = held_shares + qty;
                    }
                }
            }
        }
        if (p > prev_p) {
            for (std::size_t i = 0; i < n_cells; ++i) {
                if (holding[i] && plan.grid_prices[i + 1] <= p) {
                    const Px sp = plan.grid_prices[i + 1];
                    const Money gross = notional_2dp(sp, qty);
                    const Money fee = estimate_cell_fee(ctx, core::Action::Sell, qty, sp, sym, s);
                    const Money net = r2(gross - fee);
                    const Money profit = r2(net - entry_cost[i]);
                    cash = r2(cash + net);
                    held_shares = held_shares - qty;
                    holding[i] = false;
                    entry_cost[i] = Money{};
                    bt.grid_profit_usd = r2(bt.grid_profit_usd + profit);
                    ++bt.arbitrage_count;
                }
            }
        }
        prev_p = p;
    };

    Money peak_eq = init_cap;
    std::int64_t in_range_days = 0;
    for (std::size_t idx = win_start; idx < clean_bars.size(); ++idx) {
        const auto& b = clean_bars[idx];
        if (b.close >= lower && b.close <= upper) ++in_range_days;
        const bool green = b.close >= b.open;
        const std::array<Px, 4> path = green ? std::array<Px, 4>{b.open, b.low, b.high, b.close}
                                             : std::array<Px, 4>{b.open, b.high, b.low, b.close};
        const std::size_t start_step = (idx == win_start) ? 1U : 0U;
        for (std::size_t step = start_step; step < path.size(); ++step) {
            process_price(path[step]);
        }
        const Money eq = r2(cash + notional_2dp(b.close, held_shares));
        if (eq > peak_eq) peak_eq = eq;
        if (peak_eq.is_positive() && eq < peak_eq) {
            const Ratio dd = Ratio::from_raw(
                core::mul_div_or_throw((peak_eq - eq).raw(), 100 * Ratio::kScale, peak_eq.raw(), core::Round::HalfEven));
            if (dd > bt.max_drawdown_pct) bt.max_drawdown_pct = dd;
        }
    }

    bt.days = static_cast<std::int64_t>(days);
    bt.in_range_days_pct = Ratio::from_raw(
        core::mul_div_or_throw(in_range_days, 100 * Ratio::kScale, bt.days, core::Round::HalfEven));
    const Money cap_base = core::max_of(init_cap, plan.required_budget_usd);
    if (cap_base.is_positive()) {
        const std::int64_t period_pct_raw =
            core::mul_div_or_throw(bt.grid_profit_usd.raw(), 100 * Ratio::kScale, cap_base.raw(), core::Round::HalfEven);
        const std::int64_t apr_raw = core::mul_div_or_throw(period_pct_raw, 252, bt.days, core::Round::HalfEven);
        bt.grid_apr_pct = Ratio::from_raw(std::clamp<std::int64_t>(apr_raw, -kMaxAprRaw, kMaxAprRaw));
    }
    if (init_cap.is_positive()) {
        const Money final_eq = r2(cash + notional_2dp(clean_bars.back().close, held_shares));
        bt.total_return_pct = Ratio::from_raw(
            core::mul_div_or_throw((final_eq - init_cap).raw(), 100 * Ratio::kScale, init_cap.raw(), core::Round::HalfEven));
    }
    return bt;
}

}  // namespace

Json recommend_classic_grid(EngineContext& ctx, const ClassicGridAiParams& req,
                            const std::vector<storage::KBar>& raw_bars, const std::string& data_source) {
    if (req.horizon_days != 30 && req.horizon_days != 60 && req.horizon_days != 120) {
        throw EngineError("智能參數回測天數僅支援 30、60 或 120 日");
    }
    if (!req.budget_usd.is_positive()) {
        throw EngineError("總投資額必須大於 0");
    }
    const std::string sym = validate_symbol_for_market(ctx.market(), req.symbol);
    const storage::AppSettings s = ctx.settings();
    std::vector<storage::KBar> clean_bars = sanitize_bars(raw_bars);
    const Px ref_px = resolve_ai_ref_price(ctx, sym, req, clean_bars);

    // P2-4: validate persisted KbarStore cache BEFORE stitching today's live quote, so stale (>180d) or split-divergent
    // (>50% vs ref_px) cached bars can never be masked by today's appended bar!
    if (data_source == "cache" && !clean_bars.empty()) {
        const auto z = ctx.market() == core::Market::TW ? core::to_taipei(ctx.now_ms()) : core::to_new_york(ctx.now_ms());
        const std::string cutoff_iso = core::to_iso(core::add_days(z.local.date, -180));
        const Px last_close = clean_bars.back().close;
        const bool stale_date = !clean_bars.back().time.empty() && clean_bars.back().time < cutoff_iso;
        const std::int64_t diff_raw = last_close.raw() >= ref_px.raw() ? (last_close.raw() - ref_px.raw())
                                                                       : (ref_px.raw() - last_close.raw());
        const bool divergent_px = last_close.raw() <= 0 || diff_raw > (ref_px.raw() / 2);
        if (stale_date || divergent_px) clean_bars.clear();
    }
    if (!clean_bars.empty()) {
        if (const auto q = safe_quote(ctx, sym); q && q->price.is_positive() && (ctx.profile().paper || quote_usable_for_valuation(ctx, *q))) {
            clean_bars = sanitize_bars(feeds::stitch_live_quote_into_kbars(clean_bars, &*q, ctx.session(), ctx.now_ms()));
        }
    }

    const VolStats vol = compute_vol_stats(ctx.market(), sym, ref_px, req.horizon_days, clean_bars);

    // Choose Geometric when range width > 25% (keeps per-grid percentage return consistent), else Arithmetic.
    const bool use_geom = vol.range_width_pct > Ratio::from_raw(25 * Ratio::kScale);
    const storage::ClassicGridMode mode =
        use_geom ? storage::ClassicGridMode::Geometric : storage::ClassicGridMode::Arithmetic;

    // Target grid step = max(0.55 * ATR(14), max(4 * roundtrip_fee_tax_rate, 0.50%) * ref_px).
    const Ratio rt_rate = calc::effective_roundtrip_cost_rate(ctx.market(), s, sym);
    const Ratio four_x_rt = Ratio::from_raw(core::checked_mul(rt_rate.raw(), 4));
    const Ratio floor_rate = Ratio::from_raw(500'000);  // 0.0050 = 0.50% plain multiplier
    const Ratio min_step_rate = core::max_of(four_x_rt, floor_rate);

    const std::int64_t atr_step_raw = core::mul_div_or_throw(vol.atr_14.raw(), 55, 100, core::Round::HalfEven);
    const std::int64_t fee_step_raw = core::mul_div_or_throw(ref_px.raw(), min_step_rate.raw(), Ratio::kScale, core::Round::Ceil);
    const Px tick = market_tick(ctx.market(), sym, ref_px);
    const std::int64_t target_step = std::max<std::int64_t>({atr_step_raw, fee_step_raw, tick.raw(), std::int64_t{1}});
    const std::int64_t span = vol.upper_price.raw() - vol.lower_price.raw();
    const std::int64_t n_ideal = std::clamp<std::int64_t>(span / target_step, kMinGrids, kMaxGrids);

    // Search downward from n_ideal to 2 to guarantee:
    //   (1) valid tick-aligned non-overlapping grid prices,
    //   (2) per_grid_shares >= 1 within budget_usd, AND
    //   (3) every cell has strictly positive net profit after market fees & TW tax.
    ClassicGridParams chosen_params;
    chosen_params.symbol = sym;
    chosen_params.lower_price = vol.lower_price;
    chosen_params.upper_price = vol.upper_price;
    chosen_params.grid_mode = mode;
    chosen_params.budget_usd = req.budget_usd;
    chosen_params.initial_buy_enabled = req.initial_buy_enabled;
    chosen_params.slippage_limit_pct = req.slippage_limit_pct;
    chosen_params.current_price = ref_px;

    std::optional<ClassicGridPlan> best_feasible;
    std::int64_t best_feasible_n = 0;
    std::optional<ClassicGridPlan> best_positive_profit;
    std::int64_t best_positive_n = 0;
    std::optional<ClassicGridPlan> any_valid;
    std::int64_t any_valid_n = 0;

    for (std::int64_t cand_n = n_ideal; cand_n >= kMinGrids; --cand_n) {
        chosen_params.grid_count = cand_n;
        try {
            ClassicGridPlan p = compute_classic_grid_plan(ctx, chosen_params, sym, ref_px, s);
            if (!any_valid) {
                any_valid = p;
                any_valid_n = cand_n;
            }
            if (p.min_profit_pct.is_positive()) {
                // Keep smallest required budget (lowest cand_n) as fallback when budget is too small for n_ideal.
                best_positive_profit = p;
                best_positive_n = cand_n;
            }
            if (p.per_grid_shares.is_positive() && p.min_profit_pct.is_positive()) {
                best_feasible = std::move(p);
                best_feasible_n = cand_n;
                break;
            }
        } catch (const EngineError&) {
            continue;
        }
    }

    ClassicGridPlan final_plan;
    if (best_feasible) {
        chosen_params.grid_count = best_feasible_n;
        final_plan = std::move(*best_feasible);
    } else if (best_positive_profit) {
        chosen_params.grid_count = best_positive_n;
        final_plan = std::move(*best_positive_profit);
    } else if (any_valid) {
        chosen_params.grid_count = any_valid_n;
        final_plan = std::move(*any_valid);
    } else {
        chosen_params.grid_count = kMinGrids;
        final_plan = compute_classic_grid_plan(ctx, chosen_params, sym, ref_px, s);
    }

    // Historical daily OHLC reference backtest (only when real historical bars are available).
    BacktestStats bt;
    if (!vol.fallback_used) {
        bt = run_ohlc_backtest(ctx, s, sym, final_plan, req.initial_buy_enabled, clean_bars, req.horizon_days);
    }

    // Non-intrusive suggested Stop-Loss (lower - 1.5*ATR14) & Trailing-Up Cap (upper + max(3*step, 2*ATR14)).
    std::optional<Px> suggested_sl;
    const std::int64_t sl_offset = core::mul_div_or_throw(vol.atr_14.raw(), 15, 10, core::Round::Ceil);
    if (vol.lower_price.raw() > sl_offset) {
        const Px sl_px = snap_px(Px::from_raw(vol.lower_price.raw() - sl_offset), ctx.market(), sym, core::Round::Floor);
        if (sl_px.is_positive() && sl_px < vol.lower_price) suggested_sl = sl_px;
    }
    std::optional<Px> suggested_cap;
    if (final_plan.grid_prices.size() >= 2) {
        const std::int64_t top_step = final_plan.grid_prices.back().raw() - final_plan.grid_prices[final_plan.grid_prices.size() - 2].raw();
        const std::int64_t cap_offset = std::max<std::int64_t>(core::checked_mul(top_step, 3), core::checked_mul(vol.atr_14.raw(), 2));
        Px cap_px = snap_px(Px::from_raw(core::checked_add(vol.upper_price.raw(), cap_offset)), ctx.market(), sym, core::Round::Floor);
        if (cap_px <= vol.upper_price) {
            cap_px = snap_px(Px::from_raw(core::checked_add(vol.upper_price.raw(), std::max<std::int64_t>(top_step, tick.raw()))),
                             ctx.market(), sym, core::Round::Ceil);
        }
        if (cap_px > vol.upper_price) suggested_cap = cap_px;
    }

    std::string rationale;
    if (vol.fallback_used) {
        rationale = "歷史日K不足（僅 " + std::to_string(vol.bars_used) + " 根），已自動降級為安全區間並依手續費與預算校正格數";
    } else {
        rationale = "依近 " + std::to_string(vol.bars_used) + " 日歷史日K（布林 " +
                    std::string(req.horizon_days >= 120 ? "2.2σ" : "2.0σ") +
                    " + 5%~95% 分位數 + ATR(14) " + ratio2_json(vol.atr_14_pct).dump() + "%）與手續費試算";
    }

    Json out = Json::object();
    out["symbol"] = sym;
    out["horizon_days"] = req.horizon_days;
    out["reference_price"] = px_json(ref_px);
    out["lower_price"] = px_json(vol.lower_price);
    out["upper_price"] = px_json(vol.upper_price);
    out["grid_count"] = chosen_params.grid_count;
    out["grid_mode"] = std::string(storage::enum_name(mode));
    out["atr_14"] = px_json(vol.atr_14);
    out["atr_14_pct"] = ratio2_json(vol.atr_14_pct);
    out["bollinger_lower"] = px_json(vol.boll_lower);
    out["bollinger_upper"] = px_json(vol.boll_upper);
    out["percentile_05_low"] = px_json(vol.pct05_low);
    out["percentile_95_high"] = px_json(vol.pct95_high);
    out["range_width_pct"] = ratio2_json(vol.range_width_pct);
    out["data_source"] = data_source.empty() ? "unavailable" : data_source;
    out["bars_used"] = vol.bars_used;
    out["fallback_used"] = vol.fallback_used;
    out["backtest_days"] = bt.days;
    out["backtest_arbitrage_count"] = bt.arbitrage_count;
    out["backtest_grid_profit_usd"] = money_json(bt.grid_profit_usd);
    out["backtest_grid_apr_pct"] = ratio2_json(bt.grid_apr_pct);
    out["backtest_total_return_pct"] = ratio2_json(bt.total_return_pct);
    out["max_drawdown_pct"] = ratio2_json(bt.max_drawdown_pct);
    out["in_range_days_pct"] = ratio2_json(bt.in_range_days_pct);
    out["suggested_stop_loss_price"] = suggested_sl ? px_json(*suggested_sl) : Json();
    out["suggested_trailing_up_cap_price"] = suggested_cap ? px_json(*suggested_cap) : Json();
    out["rationale"] = std::move(rationale);
    out["disclaimer"] = "歷史日K簡化回測僅供參考，不代表未來收益保證";
    out["plan"] = classic_grid_plan_to_json(final_plan, chosen_params, sym);
    return out;
}

}  // namespace gt::engine
