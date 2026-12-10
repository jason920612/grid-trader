// GridTrader Stage 2.2 - Pionex-style Intraday Classic Grid Trailing Up (1A steady limit + 2A budget-safe share step-down).
// Zero binary floats: all price, budget, fee, and integer-share arithmetic uses exact fixed-point types.
#include "engine/classic_grid.hpp"

#include "core/fixed.hpp"
#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/order_cancel.hpp"
#include "market/tick_size.hpp"

#include <algorithm>
#include <stdexcept>
#include <vector>

namespace gt::engine {
namespace {

constexpr int kMaxTrailingShiftsPerTick = 20;

Px snap_trailing_px(Px raw, core::Market market, const std::string& symbol) {
    if (market == core::Market::TW) return market::round_tw_price(raw, symbol, core::Round::HalfEven);
    return market::round_us_price(raw, core::Round::HalfEven);
}

Money estimate_trailing_fee(EngineContext& ctx, core::Action act, Shares qty, Px price, const std::string& sym,
                            const storage::AppSettings& s) {
    FeeArgs fa;
    fa.order_type = core::OrderType::Lmt;
    fa.tif = to_core_tif(default_tif(ctx));
    if (ctx.profile().tw()) fa.actual_lot = tw_lot_for(qty);
    return ctx.calc_fees(act, qty, price, sym, fa, &s).total_fees;
}

}  // namespace

TrailingUpOutcome step_classic_grid_trailing_up(EngineContext& ctx, storage::BotConfig& bot, Px eval_px,
                                                const storage::AppSettings& s,
                                                const std::vector<storage::OrderRecord>& open_orders,
                                                bool closing_auction) {
    TrailingUpOutcome out;
    if (!bot.classic_grid || !bot.classic_grid->trailing_up_enabled || bot.total_shares.is_positive()) return out;
    const auto& cg0 = *bot.classic_grid;
    if (cg0.levels.size() < 2 || cg0.grid_prices.size() != static_cast<std::size_t>(cg0.grid_count + 1)) return out;

    // 1. Pre-flight (zero side effects): compute up to kMaxTrailingShiftsPerTick consecutive 1-grid shifts while
    //    eval_px >= upper + 1 interval (Pionex rule), strictly respecting trailing_up_cap_price, take_profit_price,
    //    strictly positive after-fee spread, and bot.budget_usd (2A: integer-share step-down down to >= 1 share).
    std::vector<Px> cur_prices = cg0.grid_prices;
    std::int64_t cur_q = cg0.per_grid_shares.count();
    std::int64_t shifts = 0;
    bool hit_budget = false;

    auto req_cash_for = [&](const std::vector<Px>& ps, std::int64_t q) -> Money {
        Money tot;
        const Shares sh = Shares::of(q);
        for (std::int64_t i = 0; i < cg0.grid_count; ++i) {
            tot = r2(tot + buy_cash_reserve_net(ctx, sh, ps[static_cast<std::size_t>(i)], bot.symbol, {}, s));
        }
        return tot;
    };
    auto fit_shares = [&](const std::vector<Px>& ps, std::int64_t max_q) -> std::int64_t {
        if (max_q <= 0) return 0;
        if (req_cash_for(ps, max_q) <= bot.budget_usd) return max_q;
        if (req_cash_for(ps, 1) > bot.budget_usd) return 0;
        std::int64_t lo = 1;
        std::int64_t hi = max_q - 1;
        while (lo < hi) {
            const std::int64_t mid = lo + (hi - lo + 1) / 2;
            if (req_cash_for(ps, mid) <= bot.budget_usd) lo = mid;
            else hi = mid - 1;
        }
        if (ctx.profile().tw() && lo > 1000 && (lo % 1000) != 0) lo = (lo / 1000) * 1000;
        return lo;
    };

    for (int step_n = 0; step_n < kMaxTrailingShiftsPerTick; ++step_n) {
        const Px prev_hi = cur_prices.back();
        const Px prev_prev = cur_prices[cur_prices.size() - 2];
        const Px new_lo = cur_prices[1];
        Px raw_hi;
        if (cg0.grid_mode == storage::ClassicGridMode::Arithmetic) {
            raw_hi = Px::from_raw(prev_hi.raw() + (prev_hi.raw() - prev_prev.raw()));
        } else {
            raw_hi = Px::from_raw(core::mul_div_or_throw(prev_hi.raw(), prev_hi.raw(), prev_prev.raw(), core::Round::HalfEven));
        }
        const Px next_hi = snap_trailing_px(raw_hi, ctx.market(), bot.symbol);
        if (next_hi <= prev_hi || eval_px < next_hi) break;
        if (cg0.trailing_up_cap_price && next_hi > *cg0.trailing_up_cap_price) break;
        if (cg0.take_profit_price && next_hi >= *cg0.take_profit_price) break;
        std::vector<Px> next_prices;
        try {
            next_prices = compute_classic_grid_prices(new_lo, next_hi, cg0.grid_count, cg0.grid_mode, ctx.market(), bot.symbol);
        } catch (const std::exception&) {
            break;
        }
        if (cg0.trailing_up_cap_price && next_prices.back() > *cg0.trailing_up_cap_price) break;
        if (cg0.take_profit_price && next_prices.back() >= *cg0.take_profit_price) break;
        const std::int64_t cand_q = fit_shares(next_prices, cur_q);
        if (cand_q <= 0) {
            hit_budget = true;
            break;
        }
        // P2-02: verify EVERY cell in the shifted grid retains strictly positive after-fee net profit (min-fee safe).
        const Shares sh_c = Shares::of(cand_q);
        bool all_profitable = true;
        for (std::size_t i = 0; i + 1 < next_prices.size(); ++i) {
            const Px bp = next_prices[i];
            const Px sp = next_prices[i + 1];
            const Money b_tot = r2(notional_2dp(bp, sh_c) + estimate_trailing_fee(ctx, core::Action::Buy, sh_c, bp, bot.symbol, s));
            const Money s_net = r2(notional_2dp(sp, sh_c) - estimate_trailing_fee(ctx, core::Action::Sell, sh_c, sp, bot.symbol, s));
            if (s_net <= b_tot) {
                all_profitable = false;
                break;
            }
        }
        if (!all_profitable) break;
        cur_prices = std::move(next_prices);
        cur_q = cand_q;
        ++shifts;
    }

    if (shifts == 0) {
        if (hit_budget) {
            auto& warned = ctx.runtime().trailing_up_warned_upper;
            if (auto it = warned.find(bot.id); it == warned.end() || it->second != cg0.upper_price) {
                warned[bot.id] = cg0.upper_price;
                Json p{{"bot_id", bot.id},
                       {"symbol", bot.symbol},
                       {"upper_price", px_json(cg0.upper_price)},
                       {"budget_usd", money_json(bot.budget_usd)},
                       {"reason", bot.name + " 觸發移動上移但總投資額不足以配置新區間每格 1 股，已停止上移（保留原網格運作）"}};
                out.events.push_back(make_event("classic_grid_trailing_up_budget_limit", std::move(p)));
                ctx.emit_and_notify(out.events.back());
            }
        }
        return out;
    }

    // 2. Intraday cancel of existing Submitted BUY Tranche orders before shifting (never cancel sells/partial/auction).
    if (!open_orders.empty()) {
        if (closing_auction) return out;
        for (const auto& o : open_orders) {
            if (o.action != core::Action::Buy || o.leg_type != storage::LegType::Tranche ||
                o.status != core::OrderStatus::Submitted) {
                return out;
            }
        }
        for (const auto& o : open_orders) {
            const auto cr = request_cancel_order(ctx, o.id, "普通網格移動上移：撤銷舊區間買單");
            out.events.insert(out.events.end(), cr.events.begin(), cr.events.end());
        }
        const auto fresh_bot = ctx.db().get_bot(bot.id);
        const auto res = ctx.db().list_reserved_orders_safe();
        bool any_open = !res.corrupt.empty();
        for (const auto& o : res.valid) {
            if (o.bot_id.value_or("") == bot.id) {
                any_open = true;
                break;
            }
        }
        if (!fresh_bot || !fresh_bot->classic_grid || fresh_bot->total_shares.is_positive()) return out;
        if (any_open) {
            out.wait_cancel = true;  // wait for live async broker cancel ACK before mutating grid levels
            return out;
        }
    }

    // 3. Atomic commit of shifted grid (1A: sets initial_buy_done=true so no market buy fires after shift).
    const Px old_lo = cg0.lower_price;
    const Px old_hi = cg0.upper_price;
    const Shares old_q = cg0.per_grid_shares;
    bool committed = false;
    std::int64_t new_count = 0;
    const std::string now = ctx.now_iso();
    ctx.db().atomic([&] {
        auto fresh = ctx.db().get_bot(bot.id);
        if (!fresh || !fresh->classic_grid || fresh->total_shares.is_positive() || fresh->classic_grid->exit_active) return;
        auto& cg = *fresh->classic_grid;
        std::vector<storage::ClassicGridLevel> next_levels;
        next_levels.reserve(static_cast<std::size_t>(cg.grid_count));
        for (std::int64_t i = 0; i < cg.grid_count; ++i) {
            storage::ClassicGridLevel lv;
            lv.index = i;
            lv.buy_price = cur_prices[static_cast<std::size_t>(i)];
            lv.sell_price = cur_prices[static_cast<std::size_t>(i + 1)];
            const std::size_t src_i = static_cast<std::size_t>(i + shifts);
            if (src_i < cg.levels.size()) lv.completed_cycles = cg.levels[src_i].completed_cycles;
            next_levels.push_back(std::move(lv));
        }
        cg.lower_price = cur_prices.front();
        cg.upper_price = cur_prices.back();
        cg.grid_prices = cur_prices;
        cg.levels = std::move(next_levels);
        cg.per_grid_shares = Shares::of(cur_q);
        cg.initial_buy_done = true;
        cg.trailing_up_count += shifts;
        new_count = cg.trailing_up_count;
        fresh->reference_high = cg.upper_price;
        bot = ctx.db().save_bot(*fresh, now);
        committed = true;
    });
    if (!committed) return out;
    ctx.runtime().trailing_up_warned_upper.erase(bot.id);
    ctx.touch();
    Json p{{"bot_id", bot.id},
           {"symbol", bot.symbol},
           {"shifts", shifts},
           {"trailing_up_count", new_count},
           {"old_lower", px_json(old_lo)},
           {"old_upper", px_json(old_hi)},
           {"new_lower", px_json(bot.classic_grid->lower_price)},
           {"new_upper", px_json(bot.classic_grid->upper_price)},
           {"old_per_grid_shares", old_q.count()},
           {"new_per_grid_shares", cur_q},
           {"reason", bot.name + " 移動網格自動上移 " + std::to_string(shifts) + " 格（區間 " + fmt2(old_lo) + "~" +
                          fmt2(old_hi) + " → " + fmt2(bot.classic_grid->lower_price) + "~" +
                          fmt2(bot.classic_grid->upper_price) + "，每格 " + std::to_string(cur_q) + " 股）"}};
    out.events.push_back(make_event("classic_grid_trailing_up", std::move(p)));
    ctx.emit_and_notify(out.events.back());
    out.shifted = true;
    return out;
}

}  // namespace gt::engine
