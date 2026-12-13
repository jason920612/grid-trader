// GridTrader Stage 2.1 - Mid-run Classic Spot Grid parameter editing & live preview (see classic_grid_edit.hpp).
#include "engine/classic_grid_edit.hpp"

#include "core/fixed.hpp"
#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/calculator.hpp"
#include "engine/cash_gate.hpp"
#include "engine/classic_grid.hpp"
#include "engine/classic_grid_exec.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/reservations.hpp"
#include "market/tick_size.hpp"
#include "storage/codec_bot.hpp"
#include "storage/codec_common.hpp"
#include "storage/idempotency.hpp"

#include <algorithm>
#include <tuple>

namespace gt::engine {
namespace {

constexpr const char* kEditWaitCancelReason = "classic_grid_edit_wait_cancel";

Px snap_edit_px(EngineContext& ctx, Px raw, const std::string& sym) {
    return ctx.market() == core::Market::TW ? market::round_tw_price(raw, sym, core::Round::HalfEven)
                                            : market::round_us_price(raw, core::Round::HalfEven);
}

Money estimate_edit_fee(EngineContext& ctx, core::Action act, Shares qty, Px price, const std::string& sym,
                        const storage::AppSettings& s) {
    FeeArgs fa;
    fa.order_type = core::OrderType::Lmt;
    fa.tif = to_core_tif(default_tif(ctx));
    if (ctx.profile().tw()) fa.actual_lot = tw_lot_for(qty);
    return ctx.calc_fees(act, qty, price, sym, fa, &s).total_fees;
}

Json ratio2_json(Ratio r) {
    const std::int64_t scaled = core::mul_div_or_throw(r.raw(), 100, Ratio::kScale, core::Round::HalfEven);
    return storage::codec::raw_to_json(scaled, 2);
}

Px resolve_edit_ref_price(EngineContext& ctx, const storage::BotConfig& bot, std::optional<Px> hint, bool strict_live) {
    if (hint && hint->is_positive() && !strict_live) return *hint;
    const auto q = safe_quote(ctx, bot.symbol);
    if (q && q->price.is_positive() && (!strict_live || ctx.profile().paper || quote_usable_for_valuation(ctx, *q))) {
        return q->price;
    }
    if (!strict_live && hint && hint->is_positive()) return *hint;
    if (bot.avg_cost.is_positive() && ctx.profile().paper) return bot.avg_cost;
    throw EngineError("無法取得 " + bot.symbol + " 目前有效即時市價，無法試算或修改普通網格參數");
}

struct ResolvedControls {
    std::string name;
    Ratio slippage;
    bool trailing_up{false};
    std::optional<Px> trailing_up_cap_price;
    std::optional<Px> trigger_price;
    bool trigger_activated{true};
    bool trigger_direction_down{true};
    std::optional<Px> take_profit_price;
    std::optional<Px> stop_loss_price;
};

struct BotOpenSnapshot {
    std::vector<storage::OrderRecord> orders;
    bool any_unclear{false};
    bool has_corrupt{false};
    Money own_buy_reserved;
};

BotOpenSnapshot inspect_bot_open_orders(EngineContext& ctx, const storage::BotConfig& bot,
                                        const storage::AppSettings& s) {
    BotOpenSnapshot snap;
    const auto res = ctx.db().list_reserved_orders_safe();
    snap.has_corrupt = !res.corrupt.empty();
    for (const auto& o : res.valid) {
        if (o.bot_id.value_or("") != bot.id) continue;
        snap.orders.push_back(o);
        if (o.status == core::OrderStatus::Unknown || o.status == core::OrderStatus::NeedsReview ||
            o.status == core::OrderStatus::PendingSubmit || o.status == core::OrderStatus::CancelPending) {
            snap.any_unclear = true;
        }
        if (o.action == core::Action::Buy &&
            (o.status == core::OrderStatus::Submitted || o.status == core::OrderStatus::PartiallyFilled)) {
            const Shares rem = max_shares(o.quantity - o.filled_quantity, Shares{});
            if (rem.is_positive()) {
                snap.own_buy_reserved = r2(snap.own_buy_reserved +
                                           buy_cash_reserve_net(ctx, rem, o.limit_price, bot.symbol, {}, s));
            }
        }
    }
    return snap;
}

ResolvedControls resolve_and_validate_controls(EngineContext& ctx, const storage::BotConfig& bot,
                                               const ClassicGridEditParams& req, Px new_lower, Px new_upper,
                                               Px ref_px) {
    const auto& cg = *bot.classic_grid;
    ResolvedControls out;
    out.name = bot.name;
    if (req.name) {
        const std::string trimmed(core::text::py_strip(*req.name));
        if (!trimmed.empty()) out.name = trimmed;
    }
    out.slippage = req.slippage_limit_pct.value_or(bot.slippage_limit_pct);
    if (out.slippage.is_negative() || out.slippage > Ratio::from_units(10)) {
        throw EngineError("滑價保護上限必須介於 0% ~ 10%");
    }
    out.trailing_up = req.trailing_up_enabled.value_or(cg.trailing_up_enabled);
    out.trailing_up_cap_price = req.has_trailing_up_cap_price ? req.trailing_up_cap_price : cg.trailing_up_cap_price;
    if (!out.trailing_up || (out.trailing_up_cap_price && !out.trailing_up_cap_price->is_positive())) {
        out.trailing_up_cap_price.reset();
    } else if (out.trailing_up_cap_price) {
        out.trailing_up_cap_price = ctx.market() == core::Market::TW
                                        ? market::round_tw_price(*out.trailing_up_cap_price, bot.symbol, core::Round::Floor)
                                        : market::round_us_price(*out.trailing_up_cap_price, core::Round::Floor);
        if (*out.trailing_up_cap_price <= new_upper) {
            throw EngineError("最高上移上限價（" + fmt2(*out.trailing_up_cap_price) + "）必須高於網格最高價（" + fmt2(new_upper) + "）");
        }
    }

    // Trigger price: only editable while not yet triggered!
    out.trigger_price = cg.trigger_price;
    out.trigger_activated = cg.trigger_activated;
    out.trigger_direction_down = cg.trigger_direction_down;
    if (req.has_trigger_price) {
        if (cg.trigger_activated) {
            const bool same_as_old = (req.trigger_price == cg.trigger_price);
            if (!same_as_old) {
                throw EngineError("此普通網格已觸發啟動，無法再修改觸發價格");
            }
        } else if (req.trigger_price && req.trigger_price->is_positive()) {
            out.trigger_price = snap_edit_px(ctx, *req.trigger_price, bot.symbol);
            out.trigger_direction_down = (*out.trigger_price <= ref_px);
            out.trigger_activated = false;
        } else {
            out.trigger_price.reset();
            out.trigger_activated = true;
        }
    }

    // Take-profit price (snapped to market tick; must be strictly above upper & current ref price to avoid typo dump)
    out.take_profit_price = req.has_take_profit_price ? req.take_profit_price : cg.take_profit_price;
    if (out.take_profit_price) {
        if (!out.take_profit_price->is_positive()) {
            out.take_profit_price.reset();
        } else {
            out.take_profit_price = snap_edit_px(ctx, *out.take_profit_price, bot.symbol);
            if (*out.take_profit_price <= new_upper) {
                throw EngineError("自動止盈價（" + fmt2(*out.take_profit_price) + "）必須高於網格最高價（" +
                                  fmt2(new_upper) + "），請調整或清除自動止盈價");
            }
            if (ref_px.is_positive() && *out.take_profit_price <= ref_px) {
                throw EngineError("自動止盈價（" + fmt2(*out.take_profit_price) + "）必須高於目前現價（" +
                                  fmt2(ref_px) + "），避免儲存後立刻觸發清倉");
            }
        }
    }

    // Stop-loss price (snapped to market tick; must be strictly below lower & current ref price to avoid typo dump)
    out.stop_loss_price = req.has_stop_loss_price ? req.stop_loss_price : cg.stop_loss_price;
    if (out.stop_loss_price) {
        if (!out.stop_loss_price->is_positive()) {
            out.stop_loss_price.reset();
        } else {
            out.stop_loss_price = snap_edit_px(ctx, *out.stop_loss_price, bot.symbol);
            if (*out.stop_loss_price >= new_lower) {
                throw EngineError("自動止損價（" + fmt2(*out.stop_loss_price) + "）必須低於網格最低價（" +
                                  fmt2(new_lower) + "），請調整或清除自動止損價");
            }
            if (ref_px.is_positive() && *out.stop_loss_price >= ref_px) {
                throw EngineError("自動止損價（" + fmt2(*out.stop_loss_price) + "）必須低於目前現價（" +
                                  fmt2(ref_px) + "），避免儲存後立刻觸發止損");
            }
        }
    }
    if (out.trailing_up_cap_price && out.take_profit_price && *out.trailing_up_cap_price >= *out.take_profit_price) {
        throw EngineError("最高上移上限價（" + fmt2(*out.trailing_up_cap_price) + "）必須低於自動止盈價（" + fmt2(*out.take_profit_price) + "）");
    }
    return out;
}

struct RemapOutcome {
    std::vector<storage::ClassicGridLevel> levels;
    std::int64_t mapped_holding_grids{0};
    Shares overflow_shares;
};

// Zero-orphan, penny-exact cost-basis remapping of bot.total_shares onto new_grid_prices.
RemapOutcome remap_levels(const std::vector<Px>& new_grid_prices, Shares per_grid_shares, Shares total_shares,
                          Money total_cost_basis, Px avg_cost_fallback, Px ref_px) {
    RemapOutcome out;
    const std::size_t n = new_grid_prices.size() - 1;
    out.levels.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        storage::ClassicGridLevel lv;
        lv.index = static_cast<std::int64_t>(i);
        lv.buy_price = new_grid_prices[i];
        lv.sell_price = new_grid_prices[i + 1];
        out.levels.push_back(std::move(lv));
    }
    if (!total_shares.is_positive() || !per_grid_shares.is_positive() || n == 0) return out;

    Shares rem = total_shares;
    // Pass 1: upper grids strictly above ref_px (buy_price >= ref_px && sell_price > ref_px), highest first.
    for (std::size_t k = n; k > 0 && rem.is_positive(); --k) {
        auto& lv = out.levels[k - 1];
        if (lv.buy_price >= ref_px && lv.sell_price > ref_px) {
            const Shares give = min_shares(rem, per_grid_shares);
            lv.holding_shares = give;
            rem = rem - give;
        }
    }
    // Pass 2: straddling / other sellable grids (sell_price > ref_px) with room < per_grid_shares, highest first.
    for (std::size_t k = n; k > 0 && rem.is_positive(); --k) {
        auto& lv = out.levels[k - 1];
        if (lv.sell_price > ref_px && lv.holding_shares < per_grid_shares) {
            const Shares give = min_shares(rem, per_grid_shares - lv.holding_shares);
            lv.holding_shares = lv.holding_shares + give;
            rem = rem - give;
        }
    }
    // Pass 3: if shares still remain (e.g. user reduced per_grid_shares or lowered range), attach overflow
    // to the nearest sellable level above ref_px (or top level if entire range is below ref_px) so ZERO shares are orphaned.
    if (rem.is_positive()) {
        out.overflow_shares = rem;
        std::size_t target = n - 1;
        for (std::size_t i = 0; i < n; ++i) {
            if (out.levels[i].sell_price > ref_px) {
                target = i;
                break;
            }
        }
        out.levels[target].holding_shares = out.levels[target].holding_shares + rem;
        rem = Shares{};
    }

    // Penny-exact cost basis conservation: keep original avg_cost when sum(notional) <= total_cost_basis
    // (preserving exact displayed avg_cost without baking fees into entry_price); otherwise floor 2dp,
    // and distribute the exact non-negative residual (buy fees + sub-cent rounding) into entry_fee_usd.
    Px unit_px;
    if (avg_cost_fallback.is_positive() &&
        (!total_cost_basis.is_positive() || notional_2dp(avg_cost_fallback, total_shares) <= total_cost_basis)) {
        unit_px = avg_cost_fallback;
    } else if (total_cost_basis.is_positive()) {
        const std::int64_t raw_per_sh = total_cost_basis.raw() / total_shares.count();
        const std::int64_t floored_2dp = (raw_per_sh / 100) * 100;
        if (floored_2dp > 0) unit_px = Px::from_raw(floored_2dp);
    }
    if (!unit_px.is_positive()) unit_px = ref_px;

    Money sum_notional;
    std::vector<std::size_t> held_indices;
    for (std::size_t i = 0; i < n; ++i) {
        if (!out.levels[i].holding_shares.is_positive()) continue;
        out.levels[i].entry_price = unit_px;
        sum_notional = r2(sum_notional + notional_2dp(unit_px, out.levels[i].holding_shares));
        held_indices.push_back(i);
    }
    out.mapped_holding_grids = static_cast<std::int64_t>(held_indices.size());

    Money rem_fee = max_money(r2(total_cost_basis - sum_notional), Money{});
    if (rem_fee.is_positive() && !held_indices.empty()) {
        Shares rem_sh = total_shares;
        for (std::size_t idx_pos = 0; idx_pos < held_indices.size(); ++idx_pos) {
            auto& lv = out.levels[held_indices[idx_pos]];
            Money share_fee;
            if (idx_pos + 1 == held_indices.size() || !rem_sh.is_positive()) {
                share_fee = rem_fee;
            } else {
                const std::int64_t raw = core::mul_div_or_throw(rem_fee.raw(), lv.holding_shares.count(),
                                                                rem_sh.count(), core::Round::HalfEven);
                share_fee = min_money(r2(Money::from_raw(raw)), rem_fee);
            }
            lv.entry_fee_usd = share_fee;
            rem_fee = max_money(r2(rem_fee - share_fee), Money{});
            rem_sh = max_shares(rem_sh - lv.holding_shares, Shares{});
        }
    }
    return out;
}

ClassicGridEditPreview build_edit_preview(EngineContext& ctx, const storage::BotConfig& bot,
                                          const ClassicGridEditParams& req, const storage::AppSettings& s,
                                          Px ref_px, const BotOpenSnapshot& open_snap,
                                          const ResolvedControls& ctrl, bool is_structural) {
    const auto& cg = *bot.classic_grid;
    ClassicGridEditPreview pv;
    pv.is_structural = is_structural;
    pv.will_immediately_activate = (!cg.trigger_activated && ctrl.trigger_activated);
    pv.reference_price = ref_px;
    pv.old_lower_price = cg.lower_price; pv.old_upper_price = cg.upper_price; pv.old_grid_count = cg.grid_count;
    pv.old_budget_usd = bot.budget_usd;
    pv.new_budget_usd = req.budget_usd ? r2(*req.budget_usd) : bot.budget_usd;
    pv.budget_delta_usd = r2(pv.new_budget_usd - pv.old_budget_usd);
    pv.existing_cost_basis_usd = bot.total_cost_basis;
    pv.existing_shares = bot.total_shares;
    pv.old_per_grid_shares = cg.per_grid_shares;
    pv.grid_count = req.grid_count.value_or(cg.grid_count);
    pv.grid_mode = req.grid_mode.value_or(cg.grid_mode);
    pv.own_open_buy_reserved_usd = open_snap.own_buy_reserved;
    pv.open_orders_to_cancel = is_structural ? static_cast<std::int64_t>(open_snap.orders.size()) : 0;
    pv.available_cash_usd = r2(free_local_cash(ctx, s) + (is_structural ? open_snap.own_buy_reserved : Money{}));

    const Px req_lo = req.lower_price.value_or(cg.lower_price);
    const Px req_hi = req.upper_price.value_or(cg.upper_price);
    pv.grid_prices = compute_classic_grid_prices(req_lo, req_hi, pv.grid_count, pv.grid_mode, ctx.market(), bot.symbol);
    pv.lower_price = pv.grid_prices.front();
    pv.upper_price = pv.grid_prices.back();
    const std::size_t n = static_cast<std::size_t>(pv.grid_count);

    // Count upper sell grids and lower buy grids at ref_px.
    std::int64_t upper_count = 0;
    std::int64_t lower_buy_count = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const Px bp = pv.grid_prices[i];
        const Px sp = pv.grid_prices[i + 1];
        if (bp >= ref_px && sp > ref_px) {
            ++upper_count;
        } else if (bp < ref_px) {
            ++lower_buy_count;
        }
    }
    pv.sell_grid_count = upper_count;
    pv.buy_grid_count = (req.top_up_initial_buy || bot.total_shares.is_positive()) ? lower_buy_count
                                                                                   : (lower_buy_count + upper_count);

    if (!is_structural) {
        pv.new_per_grid_shares = cg.per_grid_shares;
        pv.required_total_budget_usd = bot.budget_usd;
        // P1-06: if clearing trigger_price immediately activates an idle bot, estimate initial buy & enforce cash/unclear gates!
        if (pv.will_immediately_activate) {
            if (cg.initial_buy_enabled && !cg.initial_buy_done && upper_count > 0 && cg.per_grid_shares.is_positive()) {
                const Px init_lim = round_market_price(ctx, scale_pct(ref_px, ctrl.slippage, true), bot.symbol,
                                                       core::Round::Ceil, false, std::nullopt);
                const std::int64_t target_up = upper_count * cg.per_grid_shares.count();
                if (target_up > bot.total_shares.count()) {
                    pv.activate_buy_shares = Shares::of(target_up - bot.total_shares.count());
                    pv.activate_buy_cost_usd = r2(notional_2dp(init_lim, pv.activate_buy_shares) +
                                                  estimate_edit_fee(ctx, core::Action::Buy, pv.activate_buy_shares, init_lim, bot.symbol, s));
                    pv.required_cash_usd = pv.activate_buy_cost_usd;
                }
            }
            if (pv.activate_buy_cost_usd > pv.available_cash_usd) {
                pv.warnings.push_back("清除觸發價後預計立即買進底倉 " + std::to_string(pv.activate_buy_shares.count()) +
                                      " 股（約 " + std::string(ctx.profile().cur()) + fmt2(pv.activate_buy_cost_usd) +
                                      "），目前可用資金（" + std::string(ctx.profile().cur()) + fmt2(pv.available_cash_usd) + "）不足");
            }
            if (open_snap.has_corrupt || open_snap.any_unclear) {
                pv.warnings.push_back("此機器人尚有狀態不明或損毀委託，禁止立即清除觸發價啟動");
            }
        }
        pv.can_apply = !cg.exit_active &&
                       (!pv.will_immediately_activate ||
                        (!open_snap.has_corrupt && !open_snap.any_unclear && pv.activate_buy_cost_usd <= pv.available_cash_usd));
        // Compute current profit rate band for display consistency.
        const Shares eff_q = pv.new_per_grid_shares.is_positive() ? pv.new_per_grid_shares : Shares::of(1);
        bool has_r = false;
        for (std::size_t i = 0; i < n; ++i) {
            const Px bp = pv.grid_prices[i];
            const Px sp = pv.grid_prices[i + 1];
            const Money cost = r2(notional_2dp(bp, eff_q) + estimate_edit_fee(ctx, core::Action::Buy, eff_q, bp, bot.symbol, s));
            const Money net = r2(notional_2dp(sp, eff_q) - estimate_edit_fee(ctx, core::Action::Sell, eff_q, sp, bot.symbol, s) - cost);
            const Ratio pct = cost.is_positive()
                                  ? Ratio::from_raw(core::mul_div_or_throw(net.raw(), 100 * Ratio::kScale, cost.raw(), core::Round::HalfEven))
                                  : Ratio{};
            if (!has_r) { pv.min_profit_pct = pv.max_profit_pct = pct; has_r = true; }
            else { if (pct < pv.min_profit_pct) pv.min_profit_pct = pct; if (pct > pv.max_profit_pct) pv.max_profit_pct = pct; }
        }
        return pv;
    }

    // Structural edit checks
    if (pv.new_budget_usd < bot.total_cost_basis) {
        pv.warnings.push_back("新總投資額（" + std::string(ctx.profile().cur()) + fmt2(pv.new_budget_usd) +
                              "）不可低於目前已持倉成本（" + std::string(ctx.profile().cur()) + fmt2(bot.total_cost_basis) + "）");
        pv.can_apply = false;
        return pv;
    }

    const Money cash_budget = max_money(r2(pv.new_budget_usd - bot.total_cost_basis), Money{});
    const Px init_buy_lim = round_market_price(ctx, scale_pct(ref_px, ctrl.slippage, true), bot.symbol,
                                               core::Round::Ceil, false, std::nullopt);
    const Ratio buy_fee_rate = calc::effective_buy_fee_rate(ctx.market(), s);

    // P1-02: exact cash needed for candidate per_grid_shares q across ALL empty / partially filled slots
    // (both below AND above ref_px!), ensuring total_cost_basis + reserve_buy_cost <= new_budget_usd ALWAYS holds!
    auto cash_need_for = [&](std::int64_t q) -> std::tuple<Shares, Money, Money, Money> {
        if (q <= 0) return {Shares{}, Money{}, Money{}, Money{}};
        Shares top_up;
        Money top_cost;
        Money res_c;
        if (req.top_up_initial_buy) {
            if (upper_count > 0) {
                const std::int64_t target_upper = upper_count * q;
                if (target_upper > bot.total_shares.count()) {
                    top_up = Shares::of(target_upper - bot.total_shares.count());
                    top_cost = r2(notional_2dp(init_buy_lim, top_up) +
                                  estimate_edit_fee(ctx, core::Action::Buy, top_up, init_buy_lim, bot.symbol, s));
                }
            }
            const Shares one = Shares::of(q);
            for (std::size_t i = 0; i < n; ++i) {
                const Px bp = pv.grid_prices[i];
                const Px sp = pv.grid_prices[i + 1];
                if (bp >= ref_px && sp > ref_px) continue;  // covered by existing shares + top_up
                res_c = r2(res_c + buy_cash_reserve_net(ctx, one, bp, bot.symbol, {}, s));
            }
        } else {
            // Option A: map existing shares onto the new grid, then budget EVERY unfilled / partially filled slot!
            const RemapOutcome sim_rm = remap_levels(pv.grid_prices, Shares::of(q), bot.total_shares,
                                                     bot.total_cost_basis, bot.avg_cost, ref_px);
            for (const auto& lv : sim_rm.levels) {
                const std::int64_t gap = q - lv.holding_shares.count();
                if (gap <= 0) continue;
                res_c = r2(res_c + buy_cash_reserve_net(ctx, Shares::of(gap), lv.buy_price, bot.symbol, {}, s));
            }
        }
        return {top_up, top_cost, res_c, r2(top_cost + res_c)};
    };

    // Determine largest affordable per_grid_shares q within cash_budget (never skips empty upper slots!).
    Money unit_gross;
    for (std::size_t i = 0; i < n; ++i) {
        const Px bp = pv.grid_prices[i];
        const Px sp = pv.grid_prices[i + 1];
        if (req.top_up_initial_buy && bp >= ref_px && sp > ref_px) {
            unit_gross = unit_gross + Money::from_raw(init_buy_lim.raw());
        } else {
            unit_gross = unit_gross + Money::from_raw(bp.raw());
        }
    }
    if (!unit_gross.is_positive()) {
        throw EngineError("目前價位與新網格區間組合無法計算有效格位配置，請調整區間");
    }
    const Money max_existing_credit = notional_2dp(core::max_of(init_buy_lim, pv.upper_price), bot.total_shares);
    const Money eff_numerator = r2(cash_budget + max_existing_credit);
    const std::int64_t fee_mul = Ratio::kScale + buy_fee_rate.raw();
    const Money unit_with_fee = Money::from_raw(
        core::mul_div_or_throw(unit_gross.raw(), fee_mul, Ratio::kScale, core::Round::Floor));
    std::int64_t q = unit_with_fee.is_positive() ? (eff_numerator.raw() / unit_with_fee.raw()) + 1 : 0;
    while (q > 0) {
        if (ctx.profile().tw() && q > 1000 && (q % 1000) != 0) q = (q / 1000) * 1000;
        const auto [tu, tc, rc, need] = cash_need_for(q);
        if (need <= cash_budget) {
            pv.new_per_grid_shares = Shares::of(q);
            pv.top_up_shares = tu;
            pv.top_up_cost_usd = tc;
            pv.reserve_buy_cost_usd = rc;
            pv.required_cash_usd = need;
            pv.required_total_budget_usd = r2(bot.total_cost_basis + need);
            break;
        }
        q = (ctx.profile().tw() && q > 1000) ? (q - 1000) : (q - 1);
    }
    if (!pv.new_per_grid_shares.is_positive()) {
        const auto [tu1, tc1, rc1, need1] = cash_need_for(1);
        (void)tu1; (void)tc1; (void)rc1;
        pv.required_cash_usd = need1;
        pv.required_total_budget_usd = r2(bot.total_cost_basis + need1);
        pv.warnings.push_back("新總投資額扣除現有持倉成本後，不足以配置全區間空網格每格至少 1 股（最低總預算約需 " +
                              std::string(ctx.profile().cur()) + fmt2(pv.required_total_budget_usd) + "）");
    }

    const Shares eff_q = pv.new_per_grid_shares.is_positive() ? pv.new_per_grid_shares : Shares::of(1);
    bool has_r = false;
    for (std::size_t i = 0; i < n; ++i) {
        const Px bp = pv.grid_prices[i];
        const Px sp = pv.grid_prices[i + 1];
        const Money cost = r2(notional_2dp(bp, eff_q) + estimate_edit_fee(ctx, core::Action::Buy, eff_q, bp, bot.symbol, s));
        const Money net = r2(notional_2dp(sp, eff_q) - estimate_edit_fee(ctx, core::Action::Sell, eff_q, sp, bot.symbol, s) - cost);
        const Ratio pct = cost.is_positive()
                              ? Ratio::from_raw(core::mul_div_or_throw(net.raw(), 100 * Ratio::kScale, cost.raw(), core::Round::HalfEven))
                              : Ratio{};
        if (!has_r) { pv.min_profit_pct = pv.max_profit_pct = pct; has_r = true; }
        else { if (pct < pv.min_profit_pct) pv.min_profit_pct = pct; if (pct > pv.max_profit_pct) pv.max_profit_pct = pct; }
    }
    if (!pv.min_profit_pct.is_positive()) {
        pv.warnings.push_back("部分新網格扣除手續費與交易稅後單格淨利潤率 <= 0%，建議放寬價格區間或減少格數");
    }

    // Preview share remapping (CRO-P1-03: block lowering upper_price <= ref_px while holding shares so apply never liquidates at market)
    const bool upper_below_ref_with_shares = bot.total_shares.is_positive() && pv.upper_price <= ref_px;
    if (pv.new_per_grid_shares.is_positive() && bot.total_shares.is_positive()) {
        const RemapOutcome rm = remap_levels(pv.grid_prices, pv.new_per_grid_shares, bot.total_shares,
                                             bot.total_cost_basis, bot.avg_cost, ref_px);
        pv.mapped_holding_grids = rm.mapped_holding_grids;
        pv.overflow_shares = rm.overflow_shares;
        if (upper_below_ref_with_shares) {
            pv.warnings.push_back("目前仍持有 " + std::to_string(bot.total_shares.count()) + " 股，禁止將新網格上限（" +
                                  std::string(ctx.profile().cur()) + fmt2(pv.upper_price) + "）設於目前市價（" +
                                  std::string(ctx.profile().cur()) + fmt2(ref_px) +
                                  "）以下，以免套用後觸發市價清倉；請先手動賣出持股或提高網格上限");
        } else if (pv.overflow_shares.is_positive()) {
            pv.warnings.push_back("既有 " + std::to_string(bot.total_shares.count()) + " 股已全數對應至新格位，其中超出單格股數之 " +
                                  std::to_string(pv.overflow_shares.count()) + " 股併入最接近現價之賣格（零孤兒股）");
        }
    } else if (upper_below_ref_with_shares) {
        pv.warnings.push_back("目前仍持有 " + std::to_string(bot.total_shares.count()) +
                              " 股，禁止將新網格上限設於目前市價以下，請先手動賣出持股或提高網格上限");
    }

    if (pv.new_per_grid_shares.is_positive() && pv.required_cash_usd > pv.available_cash_usd) {
        pv.warnings.push_back("目前可用資金（含撤銷本機舊買單釋放後共 " + std::string(ctx.profile().cur()) +
                              fmt2(pv.available_cash_usd) + "）低於新網格所需現金（" +
                              std::string(ctx.profile().cur()) + fmt2(pv.required_cash_usd) + "）");
    }
    if (open_snap.has_corrupt || open_snap.any_unclear) {
        pv.warnings.push_back("此機器人尚有狀態不明、撤單確認中或損毀的委託紀錄，請待結算確認後再修改結構參數");
    }
    if (req.top_up_initial_buy && bot.buy_paused) {
        pv.warnings.push_back("機器人目前已停止加碼，請先解除停止加碼或取消勾選「自動補買差額底倉」");
    }
    if (req.top_up_initial_buy && !ctrl.trigger_activated) {
        pv.warnings.push_back("機器人尚未達觸發價格，補買底倉將於觸價啟動後執行");
    }
    if (req.top_up_initial_buy && bot.is_paused && bot.pause_reason.value_or("") != kEditWaitCancelReason) {
        pv.warnings.push_back("機器人目前為手動暫停狀態，補買底倉將於恢復運行後執行");
    }

    pv.can_apply = !cg.exit_active && !open_snap.has_corrupt && !open_snap.any_unclear &&
                   !upper_below_ref_with_shares &&
                   pv.new_per_grid_shares.is_positive() && pv.min_profit_pct.is_positive() &&
                   pv.required_cash_usd <= pv.available_cash_usd &&
                   !(req.top_up_initial_buy && bot.buy_paused);
    return pv;
}

Json edit_preview_to_json(const ClassicGridEditPreview& p, const std::string& sym) {
    Json prices = Json::array();
    for (const auto px : p.grid_prices) prices.push_back(px_json(px));
    Json j = Json::object();
    j["symbol"] = sym;
    j["is_structural"] = p.is_structural;
    j["will_immediately_activate"] = p.will_immediately_activate;
    j["activate_buy_shares"] = p.activate_buy_shares.count();
    j["activate_buy_cost_usd"] = money_json(p.activate_buy_cost_usd);
    j["reference_price"] = px_json(p.reference_price);
    j["old_lower_price"] = px_json(p.old_lower_price); j["old_upper_price"] = px_json(p.old_upper_price);
    j["old_grid_count"] = p.old_grid_count;
    j["lower_price"] = px_json(p.lower_price);
    j["upper_price"] = px_json(p.upper_price);
    j["grid_count"] = p.grid_count;
    j["grid_mode"] = std::string(storage::enum_name(p.grid_mode));
    j["old_budget_usd"] = money_json(p.old_budget_usd);
    j["new_budget_usd"] = money_json(p.new_budget_usd);
    j["budget_delta_usd"] = money_json(p.budget_delta_usd);
    j["existing_cost_basis_usd"] = money_json(p.existing_cost_basis_usd);
    j["existing_shares"] = p.existing_shares.count();
    j["old_per_grid_shares"] = p.old_per_grid_shares.count();
    j["new_per_grid_shares"] = p.new_per_grid_shares.count();
    j["buy_grid_count"] = p.buy_grid_count;
    j["sell_grid_count"] = p.sell_grid_count;
    j["mapped_holding_grids"] = p.mapped_holding_grids;
    j["overflow_shares"] = p.overflow_shares.count();
    j["top_up_shares"] = p.top_up_shares.count();
    j["top_up_cost_usd"] = money_json(p.top_up_cost_usd);
    j["reserve_buy_cost_usd"] = money_json(p.reserve_buy_cost_usd);
    j["required_cash_usd"] = money_json(p.required_cash_usd);
    j["required_total_budget_usd"] = money_json(p.required_total_budget_usd);
    j["available_cash_usd"] = money_json(p.available_cash_usd);
    j["own_open_buy_reserved_usd"] = money_json(p.own_open_buy_reserved_usd);
    j["open_orders_to_cancel"] = p.open_orders_to_cancel;
    j["min_profit_pct"] = ratio2_json(p.min_profit_pct);
    j["max_profit_pct"] = ratio2_json(p.max_profit_pct);
    j["can_apply"] = p.can_apply;
    j["grid_prices"] = std::move(prices);
    j["warnings"] = p.warnings;
    return j;
}

bool compute_is_structural(EngineContext& ctx, const storage::BotConfig& bot, const ClassicGridEditParams& req) {
    const auto& cg = *bot.classic_grid;
    const Px lo = req.lower_price ? snap_edit_px(ctx, *req.lower_price, bot.symbol) : cg.lower_price;
    const Px hi = req.upper_price ? snap_edit_px(ctx, *req.upper_price, bot.symbol) : cg.upper_price;
    const std::int64_t cnt = req.grid_count.value_or(cg.grid_count);
    const auto mode = req.grid_mode.value_or(cg.grid_mode);
    const Money bud = req.budget_usd ? r2(*req.budget_usd) : bot.budget_usd;
    return lo != cg.lower_price || hi != cg.upper_price || cnt != cg.grid_count || mode != cg.grid_mode ||
           bud != bot.budget_usd || req.top_up_initial_buy;
}

}  // namespace

Json preview_edit_classic_grid_bot(EngineContext& ctx, const std::string& bot_id, const ClassicGridEditParams& req) {
    const auto bot = ctx.db().get_bot(bot_id);
    if (!bot || bot->strategy_type != storage::StrategyType::ClassicGrid || !bot->classic_grid) {
        throw EngineError("找不到普通網格機器人");
    }
    const storage::AppSettings s = ctx.settings();
    const Px ref_px = resolve_edit_ref_price(ctx, *bot, req.current_price, !ctx.profile().paper);
    const bool is_structural = compute_is_structural(ctx, *bot, req);
    const Px req_lo = req.lower_price.value_or(bot->classic_grid->lower_price);
    const Px req_hi = req.upper_price.value_or(bot->classic_grid->upper_price);
    const auto prices = compute_classic_grid_prices(req_lo, req_hi, req.grid_count.value_or(bot->classic_grid->grid_count),
                                                    req.grid_mode.value_or(bot->classic_grid->grid_mode),
                                                    ctx.market(), bot->symbol);
    const ResolvedControls ctrl = resolve_and_validate_controls(ctx, *bot, req, prices.front(), prices.back(), ref_px);
    const BotOpenSnapshot open_snap = inspect_bot_open_orders(ctx, *bot, s);
    const ClassicGridEditPreview pv = build_edit_preview(ctx, *bot, req, s, ref_px, open_snap, ctrl, is_structural);
    return edit_preview_to_json(pv, bot->symbol);
}

Json edit_classic_grid_bot(EngineContext& ctx, OrderGateway& gw, const std::string& bot_id,
                           const ClassicGridEditParams& req) {
    if (!ctx.recovery_complete()) throw EngineError("系統啟動復原尚未完成，請稍候再操作");
    if (req.idempotency_key.empty() || !storage::is_valid_idempotency_key(req.idempotency_key)) {
        throw EngineError("修改普通網格參數必須提供有效的 X-Idempotency-Key");
    }
    if (const auto prev = storage::get_idempotency_result(ctx.db(), "grid_edit:" + req.idempotency_key)) {
        if (prev->is_object() && prev->value("kind", std::string()) == "classic_grid_edit") {
            if (prev->value("bot_id", std::string()) != bot_id) {
                throw EngineError("此冪等識別鍵已用於其他普通網格機器人修改，請勿重複跨機器人使用");
            }
            if (auto b = ctx.db().get_bot(bot_id)) {
                Json out = Json::object();
                out["applied"] = true;
                out["pending_cancel"] = false;
                out["idempotent_replay"] = true;
                out["bot"] = bot_json(*b);
                return out;
            }
        }
    }

    auto bot = ctx.db().get_bot(bot_id);
    if (!bot || bot->strategy_type != storage::StrategyType::ClassicGrid || !bot->classic_grid) {
        throw EngineError("找不到普通網格機器人");
    }
    if (bot->classic_grid->exit_active) {
        throw EngineError("此普通網格正在執行止盈／止損／清倉出場，禁止修改參數");
    }

    const storage::AppSettings s = ctx.settings();
    const bool is_structural = compute_is_structural(ctx, *bot, req);
    const Px ref_px = resolve_edit_ref_price(ctx, *bot, req.current_price, !ctx.profile().paper);
    const Px req_lo = req.lower_price.value_or(bot->classic_grid->lower_price);
    const Px req_hi = req.upper_price.value_or(bot->classic_grid->upper_price);
    const auto prices = compute_classic_grid_prices(req_lo, req_hi, req.grid_count.value_or(bot->classic_grid->grid_count),
                                                    req.grid_mode.value_or(bot->classic_grid->grid_mode),
                                                    ctx.market(), bot->symbol);
    const ResolvedControls ctrl = resolve_and_validate_controls(ctx, *bot, req, prices.front(), prices.back(), ref_px);
    const bool trigger_just_cleared = !bot->classic_grid->trigger_activated && ctrl.trigger_activated;
    // P1-06: block BOTH structural edits AND clearing an untriggered trigger_price while kill_switch is engaged!
    if ((is_structural || trigger_just_cleared) && (ctx.kill().latched() || ctx.kill().is_active(s.kill_switch))) {
        throw EngineError("全域急停（Kill Switch）已開啟，禁止修改普通網格結構參數或解除觸發價立即啟動");
    }
    const BotOpenSnapshot pre_snap = inspect_bot_open_orders(ctx, *bot, s);
    const ClassicGridEditPreview pre_pv = build_edit_preview(ctx, *bot, req, s, ref_px, pre_snap, ctrl, is_structural);

    if (!is_structural) {
        if (!pre_pv.can_apply) {
            throw EngineError(pre_pv.warnings.empty() ? "目前狀態不允許套用此控制參數異動" : pre_pv.warnings.front());
        }
        // Tier A: Control / risk-only edit (no order cancel, no level rebuild).
        const std::string now = ctx.now_iso();
        ctx.db().atomic([&] {
            auto fresh = ctx.db().get_bot(bot_id);
            if (!fresh || !fresh->classic_grid) throw EngineError("找不到普通網格機器人");
            if (fresh->classic_grid->exit_active) throw EngineError("機器人已進入出場流程，禁止修改參數");
            fresh->name = ctrl.name;
            fresh->slippage_limit_pct = ctrl.slippage;
            fresh->classic_grid->trailing_up_enabled = ctrl.trailing_up;
            fresh->classic_grid->trailing_up_cap_price = ctrl.trailing_up_cap_price;
            fresh->classic_grid->trigger_price = ctrl.trigger_price;
            fresh->classic_grid->trigger_activated = ctrl.trigger_activated;
            fresh->classic_grid->trigger_direction_down = ctrl.trigger_direction_down;
            fresh->classic_grid->take_profit_price = ctrl.take_profit_price;
            fresh->classic_grid->stop_loss_price = ctrl.stop_loss_price;
            bot = ctx.db().save_bot(*fresh, now);
            storage::save_idempotency_result(
                ctx.db(), "grid_edit:" + req.idempotency_key,
                Json{{"kind", "classic_grid_edit"}, {"bot_id", bot->id}}, now);
        });
        ctx.touch();
        bool init_unk = false;
        if (trigger_just_cleared && !bot->is_paused) {
            const auto evs = evaluate_classic_grid_bot(ctx, gw, bot->id);
            if (auto fb = ctx.db().get_bot(bot->id)) bot = std::move(*fb);
            init_unk = classic_grid_has_unknown_order(ctx, bot->id, evs);
        }
        Json out = {{"applied", true}, {"pending_cancel", false}, {"idempotent_replay", false},
                    {"initial_order_unknown", init_unk}, {"unknown", init_unk},
                    {"bot", bot_json(*bot)}, {"preview", edit_preview_to_json(pre_pv, bot->symbol)}};
        if (init_unk) out["message"] = "⚠️ 參數已套用，但啟動底倉／掛單送出結果不明，請先核對委託狀態，切勿重複送出！";
        return out;
    }
    if (!pre_pv.can_apply) throw EngineError(pre_pv.warnings.empty() ? "新網格參數不符合安全修改條件" : pre_pv.warnings.front());
    for (const auto& o : pre_snap.orders) {
        if (o.status == core::OrderStatus::Submitted || o.status == core::OrderStatus::PartiallyFilled) {
            (void)request_cancel_order(ctx, o.id, "普通網格修改區間／參數，撤銷舊格位掛單");
        }
    }
    bot = ctx.db().get_bot(bot_id);
    if (!bot || !bot->classic_grid) throw EngineError("找不到普通網格機器人");
    const BotOpenSnapshot post_snap = inspect_bot_open_orders(ctx, *bot, s);
    if (post_snap.has_corrupt || !post_snap.orders.empty()) {
        if (!bot->is_paused || bot->pause_reason.value_or("") == "auto_reject_cooldown") {
            bot->is_paused = true;
            if (core::can_transition(bot->status, core::BotStatus::Paused)) bot->status = core::BotStatus::Paused;
            bot->pause_reason = kEditWaitCancelReason;
            bot->auto_resume_at.reset();
            bot = ctx.db().save_bot(*bot, ctx.now_iso());
            notify_local_buy_reservation_released(ctx);
            ctx.touch();
        }
        return Json{{"applied", false}, {"pending_cancel", true},
                    {"pending_cancel_count", static_cast<std::int64_t>(post_snap.orders.size())},
                    {"bot", bot_json(*bot)},
                    {"message", "已暫停本機器人並送出 " + std::to_string(post_snap.orders.size()) +
                                    " 筆舊格位撤單，請待數秒券商確認撤單完成後再按一次「套用並恢復」切換至新網格"}};
    }

    // Re-compute exact preview & cash check against post-cancel fresh bot state (in case a late fill occurred during cancel).
    const ClassicGridEditPreview final_pv =
        build_edit_preview(ctx, *bot, req, s, ref_px, post_snap, ctrl, true);
    if (!final_pv.can_apply) {
        throw EngineError(final_pv.warnings.empty() ? "撤單後最新資金／持倉條件不足以套用新網格參數" : final_pv.warnings.front());
    }

    const RemapOutcome remapped = remap_levels(final_pv.grid_prices, final_pv.new_per_grid_shares, bot->total_shares,
                                               bot->total_cost_basis, bot->avg_cost, ref_px);
    const bool was_wait_cancel_pause = (bot->is_paused && bot->pause_reason.value_or("") == kEditWaitCancelReason);
    const std::string now = ctx.now_iso();
    ctx.db().atomic([&] {
        auto fresh = ctx.db().get_bot(bot_id);
        if (!fresh || !fresh->classic_grid) throw EngineError("找不到普通網格機器人");
        if (fresh->classic_grid->exit_active) throw EngineError("機器人已進入出場流程，禁止修改參數");
        auto& cg = *fresh->classic_grid;
        fresh->name = ctrl.name;
        fresh->budget_usd = final_pv.new_budget_usd;
        fresh->slippage_limit_pct = ctrl.slippage;
        fresh->reference_high = final_pv.upper_price;
        cg.lower_price = final_pv.lower_price;
        cg.upper_price = final_pv.upper_price;
        cg.grid_count = final_pv.grid_count;
        cg.grid_mode = final_pv.grid_mode;
        cg.per_grid_shares = final_pv.new_per_grid_shares;
        cg.grid_prices = final_pv.grid_prices;
        cg.levels = remapped.levels;
        cg.trailing_up_enabled = ctrl.trailing_up;
        cg.trailing_up_cap_price = ctrl.trailing_up_cap_price;
        cg.trigger_price = ctrl.trigger_price;
        cg.trigger_activated = ctrl.trigger_activated;
        cg.trigger_direction_down = ctrl.trigger_direction_down;
        cg.take_profit_price = ctrl.take_profit_price;
        cg.stop_loss_price = ctrl.stop_loss_price;
        // Option A: default keeps existing shares without auto market buy; opt-in top_up_initial_buy arms kInitialBuyLegIndex.
        // If trigger_price has not fired yet and bot is flat, preserve original initial_buy_enabled readiness.
        if (req.top_up_initial_buy && final_pv.top_up_shares.is_positive()) {
            cg.initial_buy_enabled = true;
            cg.initial_buy_done = false;
        } else if (!ctrl.trigger_activated && !fresh->total_shares.is_positive()) {
            cg.initial_buy_done = !cg.initial_buy_enabled;
        } else {
            cg.initial_buy_done = true;
        }
        if (was_wait_cancel_pause) {
            fresh->is_paused = false;
            fresh->pause_reason.reset();
            const auto next_st = fresh->total_shares.is_positive() ? core::BotStatus::Holding : core::BotStatus::Monitoring;
            if (core::can_transition(fresh->status, next_st)) fresh->status = next_st;
        }
        bot = ctx.db().save_bot(*fresh, now);
        storage::save_idempotency_result(
            ctx.db(), "grid_edit:" + req.idempotency_key,
            Json{{"kind", "classic_grid_edit"}, {"bot_id", bot->id}}, now);
    });
    notify_local_buy_reservation_released(ctx);
    ctx.touch();

    // Immediately re-evaluate if active; P1-4: surface SubmitKind::Unknown explicitly so UI keeps idempotency key.
    bool init_unk = false;
    if (!bot->is_paused) {
        const auto evs = evaluate_classic_grid_bot(ctx, gw, bot->id);
        if (auto fb = ctx.db().get_bot(bot->id)) bot = std::move(*fb);
        init_unk = classic_grid_has_unknown_order(ctx, bot->id, evs);
    }
    Json out = {{"applied", true}, {"pending_cancel", false}, {"idempotent_replay", false},
                {"initial_order_unknown", init_unk}, {"unknown", init_unk},
                {"bot", bot_json(*bot)}, {"preview", edit_preview_to_json(final_pv, bot->symbol)}};
    if (init_unk) out["message"] = "⚠️ 參數已套用，但補買底倉／新掛單送出結果不明，請先核對委託狀態，切勿重複送出！";
    return out;
}

}  // namespace gt::engine
