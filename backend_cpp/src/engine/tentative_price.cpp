// GridTrader route C - M4-A tentative fill price correction (see tentative_price.hpp).
#include "engine/sync_slices.hpp"
#include "engine/tentative_deals.hpp"
#include "engine/owner_replay.hpp"
#include "storage/execution_order.hpp"
#include "engine/tentative_price.hpp"
#include "core/text.hpp"

#include "engine/bot_legs.hpp"
#include "engine/close_out.hpp"
#include "engine/etf/fills_etf.hpp"
#include "engine/fills.hpp"
#include "engine/order_updates.hpp"
#include "engine/us_fee_timeline.hpp"
#include "storage/codec_common.hpp"
#include "storage/fill_attribution.hpp"

#include <algorithm>
#include <map>

namespace gt::engine {
namespace {

Px avg_from_principal(Money gross, Shares shares) {
    return core::max_of(per_share_2dp(gross, shares.count()), Px::from_raw(100));
}

Px recompute_classic_avg(const storage::BotConfig& bot, const std::map<std::int64_t, Money>& lv_basis) {
    if (!bot.classic_grid) return bot.avg_cost;
    Shares tot;
    Money weighted;
    for (std::size_t i = 0; i < bot.classic_grid->levels.size(); ++i) {
        const auto& lv = bot.classic_grid->levels[i];
        if (!lv.holding_shares.is_positive()) continue;
        const auto it = lv_basis.find(static_cast<std::int64_t>(i));
        const Money b = (it != lv_basis.end() && it->second.is_positive()) ? it->second : core::notional(lv.entry_price, lv.holding_shares);
        if (!b.is_positive()) continue;
        tot = tot + lv.holding_shares;
        weighted = weighted + b;
    }
    if (!tot.is_positive()) return Px{};
    return core::max_of(per_share_2dp(weighted, tot.count()), Px::from_raw(100));
}

}  // namespace

// R6-P1-06 + H21: applies exact per-sell-order cumulative skim adjustments triggered by a buy price correction's
// realized P&L deltas (runs even when offsetting multi-sell deltas sum to $0!).
Money apply_buy_replay_skim(EngineContext& ctx, storage::BotConfig& bot, storage::AccountPools& pools,
                            const BuyReplaySplit& split, CorrectionCapture* corr_cap = nullptr) {
    const bool has_sell_delta = std::any_of(split.sell_order_deltas.begin(), split.sell_order_deltas.end(),
                                            [](const auto& kv) { return !kv.second.is_zero(); });
    if (split.realized_pnl_diff.is_zero() && !has_sell_delta) return Money{};
    const bool skimmable =
        bot.strategy_type != storage::StrategyType::ClassicGrid && bot.skim_ratio_pct.is_positive();
    Money total_skim;
    if (!split.sell_order_deltas.empty()) {
        for (const auto& [sell_oid, delta_realized] : split.sell_order_deltas) {
            if (delta_realized.is_zero()) continue;
            auto so = ctx.db().get_order_by_id(sell_oid);
            if (!so) continue;
            const Money pre_r = so->booked_realized_profit_usd;
            const Money pre_s = so->booked_skimmed_profit_usd;
            const Money new_total = r2(so->booked_realized_profit_usd + delta_realized);
            Money delta_skim;
            if (skimmable) {
                const Money target_skim = pct_of_2dp(max_money(new_total, Money{}), bot.skim_ratio_pct);
                const Money desired = r2(target_skim - so->booked_skimmed_profit_usd);
                delta_skim = desired;
                if (desired.is_negative()) {
                    const Money clawback = min_money(min_money(bot.skimmed_profit_usd, pools.skimmed_cash_pool_usd),
                                                     max_money(so->booked_skimmed_profit_usd, Money{}));
                    delta_skim = -r2(min_money(abs_money(desired), max_money(clawback, Money{})));
                }
            }
            so->booked_realized_profit_usd = new_total;
            so->booked_skimmed_profit_usd = r2(max_money(so->booked_skimmed_profit_usd + delta_skim, Money{}));
            ctx.db().save_order(*so);
            if (corr_cap != nullptr &&
                (so->booked_realized_profit_usd != pre_r || so->booked_skimmed_profit_usd != pre_s)) {
                corr_cap->affected_sell_orders.emplace_back(
                    so->id, pre_r, pre_s, so->booked_realized_profit_usd, so->booked_skimmed_profit_usd);
            }
            bot.skimmed_profit_usd = r2(max_money(bot.skimmed_profit_usd + delta_skim, Money{}));
            pools.skimmed_cash_pool_usd = r2(max_money(pools.skimmed_cash_pool_usd + delta_skim, Money{}));
            total_skim = r2(total_skim + delta_skim);
        }
        return total_skim;
    }
    if (!skimmable) return Money{};
    const Money desired = pct_of_2dp(split.realized_pnl_diff, bot.skim_ratio_pct);
    Money delta_skim = desired;
    if (desired.is_negative()) {
        const Money clawback = min_money(bot.skimmed_profit_usd, pools.skimmed_cash_pool_usd);
        delta_skim = -r2(min_money(abs_money(desired), max_money(clawback, Money{})));
    }
    bot.skimmed_profit_usd = r2(max_money(bot.skimmed_profit_usd + delta_skim, Money{}));
    pools.skimmed_cash_pool_usd = r2(max_money(pools.skimmed_cash_pool_usd + delta_skim, Money{}));
    return delta_skim;
}

namespace {
// H18: sums ONLY ClassicGrid grid-tier sell P&L deltas (TpTier && leg_index >= 0), excluding manual/stop-loss exits!
Money compute_grid_sell_pnl_delta(EngineContext& ctx, const storage::OrderRecord& buy_order, const BuyReplaySplit& split) {
    Money grid_d;
    if (!split.sell_order_deltas.empty()) {
        for (const auto& [sell_oid, d_real] : split.sell_order_deltas) {
            if (d_real.is_zero()) continue;
            const auto so = ctx.db().get_order_by_id(sell_oid);
            if (so && so->leg_type == storage::LegType::TpTier && so->leg_index >= 0) {
                grid_d = r2(grid_d + d_real);
            }
        }
        return grid_d;
    }
    if (buy_order.leg_type == storage::LegType::Tranche && buy_order.leg_index >= 0 &&
        ctx.db().list_order_fills(buy_order.id).empty()) {
        return split.realized_pnl_diff;
    }
    return Money{};
}

}  // namespace

bool booked_fills_match(const storage::OrderRecord& order, const std::vector<storage::OrderFill>& rows) {
    if (rows.empty()) return !order.filled_quantity.is_positive() || order.legacy_without_fills;
    Money gross, fees;
    Shares qty;
    try {
        for (const auto& row : rows) {
            qty = qty + row.delta_qty;
            gross += row.notional_usd;
            fees += row.fee_usd;
            if (row.order_id != order.id || row.symbol != order.symbol || core::text::ascii_upper(row.action) != core::to_string(order.action) ||
                !row.delta_qty.is_positive() || row.cum_filled_qty != qty || !storage::valid_attribution(row) ||
                row.notional_usd.is_negative() || row.fee_usd.is_negative()) return false;
        }
    } catch (const std::exception&) {
        return false;
    }
    return qty == order.filled_quantity && gross == order.notional_usd && fees == order.booked_fee_usd;
}

bool within_limit(const storage::OrderRecord& order, Px price, Shares qty,
                  std::optional<Money> value, std::optional<Money> gross, std::optional<Ratio> exact) {
    if (order.order_type != storage::OrderKind::Lmt || !order.limit_price.is_positive()) return true;
    try {
        const bool buy = order.action == core::Action::Buy;
        const auto allowed = [buy](auto v, auto limit) { return buy ? v <= limit : v >= limit; };
        if (price.is_positive() && !allowed(price, order.limit_price)) return false;
        if (exact && exact->is_positive() &&
            !allowed(exact->raw(), core::checked_mul(order.limit_price.raw(), Ratio::kScale / Px::kScale))) return false;
        if (qty.is_positive()) {
            const auto bound = notional_4dp(order.limit_price, qty);
            if (value && !allowed(*value, bound)) return false;
            if (gross && !allowed(*gross, r2(bound))) return false;
        }
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

// Check the entire report before committing even its earliest slice. Legacy
// time-of-day offsets have no calendar date and cannot timestamp a booking.
static bool matching_deal_session(EngineContext& ctx, const storage::OrderRecord& order,
                                  const std::vector<broker::BrokerDeal>& deals, std::string_view report_day) {
    if (deals.empty()) return true;
    auto session = core::parse_iso_date(order.effective_et_date.value_or(""));
    if (!session) session = core::parse_iso_date(order.submitted_et_date.value_or(""));
    if (!session && !is_day_tif(order.tif)) return true;
    if (!session) session = core::parse_iso_date(report_day);
    if (!session) session = order_session_date(ctx, order);
    if (!session) return true;
    for (const auto& d : deals) {
        if (!d.ts_utc_ms || *d.ts_utc_ms < core::kMsPerDay) continue;
        const auto day = ctx.profile().tw() ? core::to_taipei(*d.ts_utc_ms).local.date
                                            : core::to_new_york(*d.ts_utc_ms).local.date;
        if (day != *session) return false;
    }
    return true;
}

std::string execution_evidence_error(EngineContext& ctx, const storage::OrderRecord& order, const broker::BrokerTradeStatus& u) {
    if (!matching_deal_session(ctx, order, u.deals, u.trade_date_ymd))
        return "成交時間與委託交易日不符，未變更帳款。系統將重新核對券商明細。";
    return u.message.empty() ? "券商成交明細衝突或數值異常，已鎖定待人工核對" : u.message;
}

bool valid_execution_evidence(EngineContext& ctx, const storage::OrderRecord& order, const broker::BrokerTradeStatus& u) {
    const auto& extreme = order.action == core::Action::Buy ? u.deal_max_price : u.deal_min_price;
    return !u.deal_data_anomaly && (!extreme || (extreme->is_positive() && within_limit(order, {}, {}, {}, {}, extreme))) &&
           within_limit(order, u.avg_fill_price.value_or(Px{}), u.filled_qty,
                        u.exact_cum_value, u.exact_cum_gross, u.exact_avg_fill_price) &&
           (!u.sdk_deal_avg || within_limit(order, Px{}, Shares{}, {}, {}, u.sdk_deal_avg)) &&
           valid_deal_evidence(ctx, order, u.deals, u.trade_date_ymd);
}

bool valid_deal_evidence(EngineContext& ctx, const storage::OrderRecord& order,
                         const std::vector<broker::BrokerDeal>& deals, std::string_view report_day) {
    if (deals.empty()) return true;
    try {
        if (!matching_deal_session(ctx, order, deals, report_day)) return false;
        if (order.order_type == storage::OrderKind::Lmt && order.limit_price.is_positive()) {
            const auto limit = core::checked_mul(order.limit_price.raw(), Ratio::kScale / Px::kScale);
            for (const auto& deal : deals) {
                const auto price = deal.exact_price.raw();
                if (deal_qty_e8(deal) <= 0 || price <= 0 ||
                    (order.action == core::Action::Buy ? price > limit : price < limit)) return false;
            }
        }
        const auto marker = ctx.db().get_kv("confirmed_fill_prefix:" + order.id);
        if (!marker) return true;
        std::size_t end = 0;
        const auto qty = std::stoll(*marker, &end);
        if (end != marker->size() || qty <= 0 || qty > order.filled_quantity.count()) return false;
        auto rows = ctx.db().list_order_fills(order.id);
        std::size_t n = 0;
        std::int64_t total = 0;
        while (n < rows.size() && total < qty) {
            const auto& row = rows[n++];
            total = core::checked_add(total, row.delta_qty.count());
            if (row.cum_filled_qty.count() != total) return false;
        }
        if (total != qty) return false;
        rows.resize(n);
        const auto chunks = slice_deals_for_chunks(deals, rows);
        if (chunks.size() != n) return false;
        for (std::size_t i = 0; i < n; ++i) {
            if (chunks[i].second != rows[i].notional_usd || chunks[i].first != rows[i].fill_price) return false;
        }
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

std::optional<PrefixDealCost> prefix_deals_cost(const std::vector<broker::BrokerDeal>& deals, Shares prefix_qty) {
    if (!prefix_qty.is_positive() || deals.empty()) return std::nullopt;
    std::int64_t rem_e8 = core::checked_mul(prefix_qty.count(), core::Ratio::kScale);
    core::I128 sum_e16;
    for (const auto& d : deals) {
        const std::int64_t qe8 = deal_qty_e8(d);
        if (qe8 <= 0 || !d.exact_price.is_positive()) return std::nullopt;
        const std::int64_t take_e8 = std::min(rem_e8, qe8);
        core::I128 prod;
        if (!core::I128::mul(core::I128::from_i64(d.exact_price.raw()), core::I128::from_i64(take_e8), prod) ||
            !core::I128::add(sum_e16, prod, sum_e16)) {
            return std::nullopt;
        }
        rem_e8 -= take_e8;
        if (rem_e8 == 0) break;
    }
    if (rem_e8 != 0) return std::nullopt;
    const auto cents = core::narrow(sum_e16, 100'000'000'000'000LL, core::Round::HalfEven);
    const auto val4 = core::narrow(sum_e16, 1'000'000'000'000LL, core::Round::HalfEven);
    if (!cents || !val4) return std::nullopt;
    const Money exact_gross = Money::from_raw(core::checked_mul(*cents, 100));
    const Money exact_cum = Money::from_raw(*val4);
    const Px avg_px = per_share_4dp(exact_cum, prefix_qty.count());
    const auto avg = core::narrow(sum_e16, core::checked_mul(prefix_qty.count(), Ratio::kScale), core::Round::HalfEven);
    if (!avg) return std::nullopt;
    return PrefixDealCost{avg_px, exact_cum, exact_gross, Ratio::from_raw(*avg)};
}

Money exact_cum_value(const broker::BrokerTradeStatus& upd, Px cum_avg, Shares qty, bool allow_direct_cum) {
    if (allow_direct_cum && upd.filled_qty == qty && upd.deals_qty == qty) {
        if (upd.exact_cum_value && upd.exact_cum_value->is_positive()) return *upd.exact_cum_value;
        if (upd.exact_cum_gross && upd.exact_cum_gross->is_positive()) return *upd.exact_cum_gross;
    }
    if (upd.exact_avg_fill_price && upd.exact_avg_fill_price->is_positive()) {
        return Money::from_raw(core::mul_div_or_throw(upd.exact_avg_fill_price->raw(), qty.count(),
                                                      Ratio::kScale / Money::kScale, core::Round::HalfEven));
    }
    return notional_4dp(cum_avg, qty);
}

void update_buy_post_snap_on_terminal(EngineContext& ctx, const storage::OrderRecord& order) {
    if (!ctx.profile().paper && ctx.market() != core::Market::TW && order.action == core::Action::Buy &&
        order.filled_quantity.is_positive()) {
        const Money snap_gross = r2(order.notional_usd);
        const Money snap_net = r2(order.notional_usd + order.booked_fee_usd);
        const std::int64_t now_m = ctx.mono_ms();
        if (auto* ps = ctx.balance().find(order.id); ps != nullptr) {
            ps->est_gross = snap_gross;
            ps->est_net = snap_net;
            ps->remaining_qty = Shares{};
            ps->submit_mono_ms = now_m;  // M10 + AG-P2-03: grant full 60s post-fill protection window!
            ps->closed_pending_drop = true;
        } else {
            ctx.balance().post_snap.emplace_back(
                order.id, PostSnapBuy{snap_gross, snap_net, Shares{}, now_m, ctx.balance().last_observed_avail, true});
        }
    } else {
        ctx.balance().erase(order.id);
    }
}

bool deals_diverge_from_order_fills(EngineContext& ctx, const std::string& order_id,
                                    const std::vector<broker::BrokerDeal>& deals) {
    if (deals.empty()) return false;
    const auto rows = ctx.db().list_order_fills(order_id);
    if (rows.empty()) return false;  // R7-08: also check 1-row avg-only fills against arriving deals[]!
    if (timing_changed(rows, deals)) return true;
    const auto chunks = slice_deals_for_chunks(deals, rows);
    if (chunks.size() != rows.size()) return false;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (chunks[i].second != r2(rows[i].notional_usd) || chunks[i].first != rows[i].fill_price) return true;
    }
    return false;
}

std::optional<EngineEvent> apply_tentative_price_correction(
    EngineContext& ctx, storage::OrderRecord& order, Px confirmed, const storage::AppSettings* settings_in, bool emit_now,
    std::optional<Money> fee_override, bool keep_tentative, std::optional<Money> exact_cum_override,
    std::optional<Money> exact_gross_override, const std::vector<broker::BrokerDeal>* deals, CorrectionCapture* corr_cap,
    bool* out_aborted_unreconstructible, bool fee_only, std::optional<Ratio> exact_avg, const std::vector<Money>* model_fees) {
    if (out_aborted_unreconstructible != nullptr) *out_aborted_unreconstructible = false;
    const storage::AppSettings s = settings_in != nullptr ? *settings_in : ctx.settings();
    const AccountProfile& prof = ctx.profile();
    const std::string cur(prof.cur());
    const Px old_p = order.fill_price.value_or(order.limit_price);
    const Money old_notional = order.notional_usd;
    // A zero booking cannot fund a refund of the fee estimate in fee_usd.
    const Money old_fee = order.booked_fee_usd;
    const Shares filled = order.filled_quantity;
    // No cash delta can be based on a reservation estimate or an incomplete fill ledger.
    auto pre_rows = ctx.db().list_order_fills(order.id);
    if ((!fee_only && !within_limit(order, confirmed, filled, exact_cum_override, exact_gross_override, exact_avg)) ||
        !filled.is_positive() || !booked_fills_match(order, pre_rows) || (deals && !valid_deal_evidence(ctx, order, *deals))) {
        if (out_aborted_unreconstructible) *out_aborted_unreconstructible = true;
        else throw UnreconstructiblePriceCorrRollback{};
        return std::nullopt;
    }
    if (fee_only) {
        keep_tentative = order.tentative_fill_price;
    } else if (!fee_override && order.fee_manually_verified) {
        fee_override = old_fee;
    } else if (!fee_override && order.manually_filled && !order.manual_fill_reversed && order.manual_fill_snapshot_json) {
        // Later broker price/deal confirmation must not replace a manually verified fee with an estimate.
        const auto snap = Json::parse(*order.manual_fill_snapshot_json, nullptr, false);
        if (snap.is_object() && snap.value("fee_only_manual", false)) fee_override = order.booked_fee_usd;
    }
    const Money target_cum = fee_only ? order.cum_filled_value_usd : exact_cum_override && exact_cum_override->is_positive() ? *exact_cum_override
                                                                                     : notional_4dp(confirmed, filled);
    const Money target_gross = fee_only ? old_notional : exact_gross_override && exact_gross_override->is_positive() ? r2(*exact_gross_override)
                                                                                           : r2(target_cum);
    Money eff_fee = fee_override ? r2(*fee_override) : old_fee;
    if (!fee_override && (prof.tw() || pre_rows.empty())) {
        FeeArgs fa;
        fa.order_type = to_core_order_type(order.order_type, order.tif);
        fa.tif = to_core_tif(order.tif);
        if (prof.tw()) fa.actual_lot = tw_lot_for(order.quantity);
        else fa.as_of_order_id = order.id;  // Legacy opening balance without a slice.
        fa.gross_override = target_gross;
        eff_fee = ctx.calc_fees(order.action, filled, confirmed, order.symbol, fa, &s).total_fees;
    }
    const bool buy = order.action == core::Action::Buy;
    Money total_cash_delta;
    const std::string now = ctx.now_iso();
    const std::string label = model_fees ? "月累計成交額手續費校正" : fee_only ? "人工修正手續費" : "成交均價明細校正 (" + cur + fmt4(old_p) + "→" + cur + fmt4(confirmed) + ")";
    bool aborted_unreconstructible = false;
    try {
    ctx.db().atomic([&] {
        if (!buy && pre_rows.empty() && (target_gross != old_notional || eff_fee != old_fee))
            throw UnreconstructiblePriceCorrRollback{};
        auto history = fee_only ? UsFeeHistory{} : us_fee_history(ctx, pre_rows);
        const bool resliced = !fee_only && deals && reslice_booked_fills(ctx, order, pre_rows, *deals, history);
        // P1-07 + R9-03 + R12-01: snapshot pre-correction per-fill notionals, lock confirmed prefix when deals[] absent,
        // and verify ClassicGrid mixed allocs BEFORE any DB write!
        std::vector<std::pair<Px, Money>> chunk_ov =
            (deals != nullptr && !deals->empty()) ? slice_deals_for_chunks(*deals, pre_rows) : std::vector<std::pair<Px, Money>>{};
        std::vector<Money> fee_ov;
        if (fee_only) {
            if (model_fees) fee_ov = *model_fees;
            else if (eff_fee == old_fee) for (const auto& f : pre_rows) fee_ov.push_back(f.fee_usd);
        } else {
            std::vector<std::pair<Px, Money>> prefix_chunks;
            if (!build_confirmed_prefix_overrides(ctx, order, pre_rows, target_cum, target_gross, eff_fee, prefix_chunks, fee_ov))
                throw UnreconstructiblePriceCorrRollback{};
            if (!chunk_ov.empty()) {
                Money total;
                for (const auto& chunk : chunk_ov) total += chunk.second;
                if (total != target_gross) throw UnreconstructiblePriceCorrRollback{};
            } else chunk_ov = std::move(prefix_chunks);
        }
        if (!history.empty() && !fee_override) {
            auto plan = corrected_us_fees(ctx, order, pre_rows, resliced ? us_fee_history(ctx, pre_rows) : history,
                                          target_gross, chunk_ov, s, resliced);
            eff_fee = plan.total;
            fee_ov = std::move(plan.marginal);
        }
        Money cash_delta;
        if (buy) {
            cash_delta = r2(r2(old_notional + old_fee) - r2(target_gross + eff_fee));  // positive when cheaper
        } else {
            cash_delta = r2(r2(target_gross - eff_fee) - r2(old_notional - old_fee));
        }
        Money fee_diff = r2(eff_fee - old_fee);
        Money gross_diff = r2(target_gross - old_notional);
        total_cash_delta = cash_delta;
        const auto cg_alloc = (buy && order.bot_id && order.leg_type == storage::LegType::ManualBot && order.leg_index == -1)
                                  ? load_cg_init_alloc(ctx, order.id)
                                  : std::map<std::int64_t, std::int64_t>{};
        std::optional<CgFillAllocMap> resolved_cg_fills;
        if (!cg_alloc.empty()) {
            resolved_cg_fills = resolve_cg_init_fill_allocs(ctx, order, cg_alloc, pre_rows, !chunk_ov.empty());
            if (!resolved_cg_fills) throw UnreconstructiblePriceCorrRollback{};
        }
        if (!fee_only) order.fill_price = confirmed;
        order.cum_filled_value_usd = target_cum;
        order.notional_usd = target_gross;
        order.fee_usd = eff_fee;
        order.booked_fee_usd = eff_fee;
        order.tentative_fill_price = keep_tentative;
        if (!fee_only && !keep_tentative) order.pricing_requires_deals = false;
        order.updated_at = now;
        order.note += fee_only ? " | " + label : " | 明細均價校正(" + cur + fmt4(old_p) + "→" + cur + fmt4(confirmed) + ")";
        ctx.db().save_order(order);
        if (!fee_only && !keep_tentative) {
            ctx.db().delete_kv("confirmed_fill_prefix:" + order.id);
            ctx.db().delete_kv("confirmed_fill_prefix_cum:" + order.id);
        }
        if (!fee_only && !keep_tentative && exact_gross_override && exact_gross_override->is_positive() &&
            (pre_rows.size() <= 1U || (deals != nullptr && !deals->empty() && !chunk_ov.empty()))) {
            ctx.db().delete_kv("deals_gross_pending:" + order.id);
        }
        ctx.db().adjust_order_fills_for_price_correction(order.id, confirmed, target_gross, eff_fee, chunk_ov, fee_ov, fee_only);
        std::map<std::string, std::pair<Money, Money>> per_fill_diffs;
        Money excess_gross, excess_fee;
        std::map<std::string, FillAmounts> per_fill_amounts;
        if (!pre_rows.empty()) {
            const auto post_rows = ctx.db().list_order_fills(order.id);
            if (post_rows.size() != pre_rows.size() || !booked_fills_match(order, post_rows))
                throw UnreconstructiblePriceCorrRollback{};
            for (std::size_t i = 0; i < pre_rows.size(); ++i) {
                const auto& f = pre_rows[i];
                const auto& updated = post_rows[i];
                if (f.id != updated.id || f.owned_qty != updated.owned_qty || f.excess_qty != updated.excess_qty)
                    throw UnreconstructiblePriceCorrRollback{};
                // Older sales have no proof of the portion earned on held shares.
                if (!buy && !f.owned_qty && (f.notional_usd != updated.notional_usd || f.fee_usd != updated.fee_usd))
                    throw UnreconstructiblePriceCorrRollback{};
                if (!buy && f.excess_qty.is_positive()) {
                    const auto portion = [&](Money m) { return storage::excess_part(m, f.excess_qty, f.delta_qty); };
                    excess_gross += portion(updated.notional_usd) - portion(f.notional_usd);
                    excess_fee += portion(updated.fee_usd) - portion(f.fee_usd);
                }
                per_fill_amounts.emplace(pre_rows[i].id, FillAmounts{pre_rows[i].notional_usd, post_rows[i].notional_usd,
                                                                     pre_rows[i].fee_usd, post_rows[i].fee_usd});
                // Equal order totals can move fees across a sale. Keep every slice for basis, P&L and skim replay.
                if (fee_only || !chunk_ov.empty() || !fee_ov.empty()) {
                    const Money g_d = r2(post_rows[i].notional_usd - pre_rows[i].notional_usd);
                    const Money f_d = r2(post_rows[i].fee_usd - pre_rows[i].fee_usd);
                    per_fill_diffs.emplace(pre_rows[i].id, std::make_pair(r2(g_d + f_d), g_d));
                }
            }
        }
        storage::AccountPools pools = ctx.pools();
        // Credit the entire change, but send only the owned part into owner P&L and skim calculations.
        if (!excess_gross.is_zero() || !excess_fee.is_zero()) {
            const Money unowned = excess_gross - excess_fee;
            pools.broker_cash_usd += unowned;
            cash_delta -= unowned;
            gross_diff -= excess_gross;
            fee_diff -= excess_fee;
            storage::CashflowEntry cf;
            cf.id = new_id("cf-", 8); cf.bot_id = order.bot_id.value_or("spot");
            cf.bot_name = order.bot_name.value_or("手動現股交易"); cf.symbol = order.symbol;
            cf.cycle_count = order.cycle_count.value_or(1); cf.tier_label = "超額賣出校正";
            cf.sell_price = confirmed; cf.gross_proceeds_usd = excess_gross; cf.fee_usd = excess_fee;
            cf.principal_returned_usd = unowned; cf.created_at = now;
            ctx.db().save_ledger_entry(cf);
            if (corr_cap) corr_cap->cashflows.push_back(cf);
        }
        const etf::PriceCorrection pc{cash_delta, gross_diff, fee_diff, old_p, confirmed, per_fill_diffs, per_fill_amounts, fee_only};
        // M4-Fix-1 P1-12: custom-ETF legs and ETF-bot orders are corrected exactly like Python (never a no-op)
        const bool etf_leg = order.leg_type == storage::LegType::CustomEtf && order.bot_id && !order.bot_id->empty();
        std::optional<storage::BotConfig> bot = (order.bot_id && !etf_leg) ? ctx.db().get_bot(*order.bot_id) : std::nullopt;
        const auto save_cf = [&](storage::CashflowEntry e) {
            ctx.db().save_ledger_entry(e);
            if (corr_cap != nullptr) corr_cap->cashflows.push_back(std::move(e));
        };
        if (etf_leg) {
            etf::apply_custom_etf_price_correction(ctx, order, pools, pc, corr_cap);
        } else if (bot && bot->custom_etf_id) {
            etf::apply_etf_bot_price_correction(ctx, *bot, order, pools, pc,
                                                fee_only ? label : "成交均價明細校正 " + order.symbol + " (" + cur + fmt4(old_p) + "→" + cur + fmt4(confirmed) + ")",
                                                corr_cap);
        } else if (order.bot_id && bot) {
            bot->fees_paid_usd = r2(bot->fees_paid_usd + fee_diff);
            if (buy) {
                // R6-P1-04: NEVER let a finished past cycle's buy correction pollute the active cycle's cost/avg/TP!
                const bool same_cycle = !order.cycle_count || *order.cycle_count == bot->cycle_count;
                const Money cost_diff = r2(-cash_delta);
                const auto edited = same_cycle && fee_only && bot->classic_grid
                    ? replay_edited_grid_fees(ctx, *bot, order, per_fill_amounts, fee_diff) : std::nullopt;
                if (edited) {
                    (void)apply_buy_replay_skim(ctx, *bot, pools, *edited, corr_cap);
                    pools.broker_cash_usd += cash_delta;
                    bot->total_cost_basis += edited->held_cost_diff;
                    bot->realized_profit_usd += edited->realized_pnl_diff;
                    bot->classic_grid->realized_grid_profit_usd += compute_grid_sell_pnl_delta(ctx, order, *edited);
                    if (!edited->realized_pnl_diff.is_zero()) {
                        auto cf = cashflow_row(ctx, *bot, label + "（已實現成本分攤）");
                        cf.realized_profit_usd = cf.profit_compounded_usd = edited->realized_pnl_diff;
                        save_cf(std::move(cf));
                    }
                } else if (bot->strategy_type == storage::StrategyType::ClassicGrid && bot->classic_grid &&
                    order.leg_type == storage::LegType::Tranche && order.leg_index >= 0 &&
                    static_cast<std::size_t>(order.leg_index) < bot->classic_grid->levels.size()) {
                    // R6-P1-03 + R7-09: ClassicGrid per-level replay + sync affected sell orders!
                    auto& cg = *bot->classic_grid;
                    auto& lv = cg.levels[static_cast<std::size_t>(order.leg_index)];
                    const Shares lv_end = same_cycle ? lv.holding_shares : Shares{};
                    BuyReplaySplit split = compute_buy_cost_replay(
                        ctx, order, lv_end, cost_diff, gross_diff, fee_diff, storage::LedgerDb::OwnerFillScope::RegularBot,
                        per_fill_diffs, order.leg_index, &per_fill_amounts);
                    if (split.unreconstructible) throw UnreconstructiblePriceCorrRollback{};
                    // R11-16: NEVER treat genuine 0-cent realized HalfEven delta from a completed replay as missing replay!
                    if (same_cycle && !split.replayed && lv.holding_shares < order.filled_quantity &&
                        order.filled_quantity.is_positive() && per_fill_diffs.empty() && split.sell_order_deltas.empty()) {
                        const Shares lv_held = min_shares(lv.holding_shares, order.filled_quantity);
                        split.held_gross_diff = mul_frac_2dp(gross_diff, lv_held.count(), order.filled_quantity.count());
                        split.held_fee_diff = mul_frac_2dp(fee_diff, lv_held.count(), order.filled_quantity.count());
                        split.held_cost_diff = r2(split.held_gross_diff + split.held_fee_diff);
                        split.realized_pnl_diff = r2(-(cost_diff - split.held_cost_diff));
                    }
                    (void)apply_buy_replay_skim(ctx, *bot, pools, split, corr_cap);  // R7-09: updates affected sell orders!
                    pools.broker_cash_usd = r2(pools.broker_cash_usd + cash_delta);
                    auto lv_basis = load_cg_lv_basis(ctx, bot->id);
                    if (same_cycle && lv.holding_shares.is_positive()) {
                        const Money prev_b = lv_basis.count(order.leg_index) ? lv_basis[order.leg_index]
                                                                             : notional_2dp(lv.entry_price, lv.holding_shares);
                        lv_basis[order.leg_index] = r2(max_money(prev_b + split.held_gross_diff, Money{}));
                        if (!fee_only) lv.entry_price = per_share_2dp(lv_basis[order.leg_index], lv.holding_shares.count());
                        lv.entry_fee_usd = r2(max_money(lv.entry_fee_usd + split.held_fee_diff, Money{}));
                        save_cg_lv_basis(ctx, bot->id, lv_basis);
                    }
                    if (same_cycle && bot->total_shares.is_positive()) {
                        if (corr_cap) corr_cap->held_gross_delta += split.held_gross_diff;
                        bot->pure_cost = held_gross(*bot) + split.held_gross_diff;
                        bot->total_cost_basis = r2(max_money(bot->total_cost_basis + split.held_cost_diff, Money{}));
                        if (!fee_only) bot->avg_cost = recompute_classic_avg(*bot, lv_basis);
                    }
                    if (!split.realized_pnl_diff.is_zero()) {
                        bot->realized_profit_usd = r2(bot->realized_profit_usd + split.realized_pnl_diff);
                        const Money grid_d = compute_grid_sell_pnl_delta(ctx, order, split);
                        if (!grid_d.is_zero()) cg.realized_grid_profit_usd = r2(cg.realized_grid_profit_usd + grid_d);
                        storage::CashflowEntry e = cashflow_row(ctx, *bot, label + "（已實現成本分攤）");
                        if (order.cycle_count) e.cycle_count = *order.cycle_count;
                        e.realized_profit_usd = split.realized_pnl_diff;
                        e.profit_compounded_usd = split.realized_pnl_diff;
                        save_cf(std::move(e));
                    }
                } else if (!cg_alloc.empty() && bot->strategy_type == storage::StrategyType::ClassicGrid && bot->classic_grid) {
                    // R7-09 + R8-03 + R8-05 + R9-03 + R9-10: descending exact per-fill per-level replay + conservation!
                    auto& cg = *bot->classic_grid;
                    auto lv_basis = load_cg_lv_basis(ctx, bot->id);
                    std::int64_t alloc_sum = 0;
                    for (const auto& [idx, q] : cg_alloc) {
                        if (static_cast<std::size_t>(idx) < cg.levels.size()) alloc_sum += q;
                    }
                    Money tot_held_g, tot_held_c, tot_real, tot_grid, prev_c, prev_g, prev_f;
                    std::int64_t cum_q = 0;
                    for (auto it = cg_alloc.rbegin(); it != cg_alloc.rend(); ++it) {
                        const std::int64_t idx = it->first, q = it->second;
                        if (static_cast<std::size_t>(idx) >= cg.levels.size() || alloc_sum <= 0) continue;
                        cum_q += q;
                        const Money tc = cum_q == alloc_sum ? cost_diff : mul_frac_2dp(cost_diff, cum_q, alloc_sum);
                        const Money tg = cum_q == alloc_sum ? gross_diff : mul_frac_2dp(gross_diff, cum_q, alloc_sum);
                        const Money tf = cum_q == alloc_sum ? fee_diff : mul_frac_2dp(fee_diff, cum_q, alloc_sum);
                        const Money lc = r2(tc - prev_c), lg = r2(tg - prev_g), lf = r2(tf - prev_f);
                        prev_c = tc; prev_g = tg; prev_f = tf;
                        auto& lv = cg.levels[static_cast<std::size_t>(idx)];
                        BuyReplaySplit lsp = replay_cg_init_level(ctx, order, idx, q, same_cycle ? lv.holding_shares : Shares{},
                                                                  lc, lg, lf, *resolved_cg_fills, per_fill_amounts);
                        if (same_cycle && !lsp.replayed && lv.holding_shares < Shares::of(q) && q > 0 &&
                            resolved_cg_fills->empty() && per_fill_diffs.empty() && lsp.sell_order_deltas.empty()) {
                            const Shares lh = min_shares(lv.holding_shares, Shares::of(q));
                            lsp.held_gross_diff = mul_frac_2dp(lg, lh.count(), q);
                            lsp.held_fee_diff = mul_frac_2dp(lf, lh.count(), q);
                            lsp.held_cost_diff = r2(lsp.held_gross_diff + lsp.held_fee_diff);
                            lsp.realized_pnl_diff = r2(-(lc - lsp.held_cost_diff));
                        }
                        (void)apply_buy_replay_skim(ctx, *bot, pools, lsp, corr_cap);
                        if (same_cycle && lv.holding_shares.is_positive()) {
                            const Money prev_b = lv_basis.count(idx) ? lv_basis[idx] : notional_2dp(lv.entry_price, lv.holding_shares);
                            lv_basis[idx] = r2(max_money(prev_b + lsp.held_gross_diff, Money{}));
                            if (!fee_only) lv.entry_price = per_share_2dp(lv_basis[idx], lv.holding_shares.count());
                            lv.entry_fee_usd = r2(max_money(lv.entry_fee_usd + lsp.held_fee_diff, Money{}));
                        }
                        tot_held_g += lsp.held_gross_diff;
                        tot_held_c = r2(tot_held_c + lsp.held_cost_diff);
                        tot_real = r2(tot_real + lsp.realized_pnl_diff);
                        tot_grid = r2(tot_grid + compute_grid_sell_pnl_delta(ctx, order, lsp));
                    }
                    save_cg_lv_basis(ctx, bot->id, lv_basis);
                    pools.broker_cash_usd = r2(pools.broker_cash_usd + cash_delta);
                    if (same_cycle && bot->total_shares.is_positive()) {
                        if (corr_cap) corr_cap->held_gross_delta += tot_held_g;
                        bot->pure_cost = held_gross(*bot) + tot_held_g;
                        bot->total_cost_basis = r2(max_money(bot->total_cost_basis + tot_held_c, Money{}));
                        if (!fee_only) bot->avg_cost = recompute_classic_avg(*bot, lv_basis);
                    }
                    if (!tot_real.is_zero()) {
                        bot->realized_profit_usd = r2(bot->realized_profit_usd + tot_real);
                        if (!tot_grid.is_zero()) cg.realized_grid_profit_usd = r2(cg.realized_grid_profit_usd + tot_grid);
                        storage::CashflowEntry e = cashflow_row(ctx, *bot, label + "（已實現成本分攤）");
                        if (order.cycle_count) e.cycle_count = *order.cycle_count;
                        e.realized_profit_usd = tot_real; e.profit_compounded_usd = tot_real;
                        save_cf(std::move(e));
                    }
                } else {
                    const Shares end_sh = same_cycle ? bot->total_shares : Shares{};
                    const BuyReplaySplit split = compute_buy_cost_replay(
                        ctx, order, end_sh, cost_diff, gross_diff, fee_diff, storage::LedgerDb::OwnerFillScope::RegularBot,
                        per_fill_diffs, std::nullopt, &per_fill_amounts);
                    if (split.unreconstructible) throw UnreconstructiblePriceCorrRollback{};
                    // R6-P1-06 + H21: compute exact per-sell-order realized profit skim (even when aggregate P&L diff == $0!)
                    const Money delta_skim = apply_buy_replay_skim(ctx, *bot, pools, split, corr_cap);
                    pools.broker_cash_usd = r2(pools.broker_cash_usd + cash_delta - delta_skim);
                    if (same_cycle && bot->total_shares.is_positive()) {
                        if (corr_cap) corr_cap->held_gross_delta += split.held_gross_diff;
                        bot->pure_cost = split.exact_remaining_gross.value_or(r2(held_gross(*bot) + split.held_gross_diff));
                        bot->total_cost_basis = r2(max_money(bot->total_cost_basis + split.held_cost_diff, Money{}));
                        if (!fee_only) bot->avg_cost = avg_from_principal(*bot->pure_cost, bot->total_shares);
                        if (bot->strategy_type == storage::StrategyType::WideGrid) refresh_tp_tiers(ctx, *bot);  // P2-19
                    }
                    if (!split.realized_pnl_diff.is_zero() || !delta_skim.is_zero()) {
                        bot->realized_profit_usd = r2(bot->realized_profit_usd + split.realized_pnl_diff);
                        // H18: initial ManualBot buys sold via grid TpTier also update ClassicGrid realized_grid_profit_usd!
                        if (bot->strategy_type == storage::StrategyType::ClassicGrid && bot->classic_grid) {
                            const Money grid_d = compute_grid_sell_pnl_delta(ctx, order, split);
                            if (!grid_d.is_zero()) {
                                bot->classic_grid->realized_grid_profit_usd =
                                    r2(bot->classic_grid->realized_grid_profit_usd + grid_d);
                            }
                        }
                        storage::CashflowEntry e = cashflow_row(ctx, *bot, label + "（已實現成本分攤）");
                        if (order.cycle_count) e.cycle_count = *order.cycle_count;
                        e.realized_profit_usd = split.realized_pnl_diff;
                        e.profit_skimmed_usd = delta_skim;
                        e.profit_compounded_usd = r2(split.realized_pnl_diff - delta_skim);
                        save_cf(std::move(e));
                    }
                    if (same_cycle && bot->strategy_type == storage::StrategyType::ClassicGrid && bot->classic_grid &&
                        order.leg_type == storage::LegType::ManualBot && order.leg_index == -1) {
                        auto& cg = *bot->classic_grid;
                        std::int64_t held_sum = 0;
                        for (const auto& lv : cg.levels) held_sum += lv.holding_shares.count();
                        if (held_sum > 0) {
                            std::int64_t cum_h = 0;
                            auto lv_basis = load_cg_lv_basis(ctx, bot->id);
                            Money booked_g, booked_f;
                            for (std::size_t i = 0; i < cg.levels.size(); ++i) {
                                auto& lv = cg.levels[i];
                                if (!lv.holding_shares.is_positive()) continue;
                                cum_h += lv.holding_shares.count();
                                const Money tg = cum_h == held_sum ? split.held_gross_diff
                                                                   : mul_frac_2dp(split.held_gross_diff, cum_h, held_sum);
                                const Money tf = cum_h == held_sum ? split.held_fee_diff
                                                                   : mul_frac_2dp(split.held_fee_diff, cum_h, held_sum);
                                const Money lv_gross = r2(tg - booked_g), lv_fee = r2(tf - booked_f);
                                booked_g = tg; booked_f = tf;
                                const std::int64_t idx = static_cast<std::int64_t>(i);
                                const Money pb = lv_basis.count(idx) ? lv_basis[idx] : notional_2dp(lv.entry_price, lv.holding_shares);
                                lv_basis[idx] = r2(max_money(pb + lv_gross, Money{}));
                                if (!fee_only) lv.entry_price = per_share_2dp(lv_basis[idx], lv.holding_shares.count());
                                lv.entry_fee_usd = r2(max_money(lv.entry_fee_usd + lv_fee, Money{}));
                            }
                            save_cg_lv_basis(ctx, bot->id, lv_basis);
                            if (!fee_only) bot->avg_cost = recompute_classic_avg(*bot, lv_basis);
                        }
                    }
                }
            } else {
                // P1-15 / P1-6: the order's own realized total decides the skim (never another trade's)
                const Money delta_realized = cash_delta;
                const Money new_total = r2(order.booked_realized_profit_usd + delta_realized);
                const Money target_skim = pct_of_2dp(max_money(new_total, Money{}), bot->skim_ratio_pct);
                const Money desired = bot->strategy_type == storage::StrategyType::ClassicGrid || delta_realized.is_zero()
                    ? Money{} : r2(target_skim - order.booked_skimmed_profit_usd);
                Money delta_skim = desired;
                if (desired.is_negative()) {
                    const Money clawback = min_money(min_money(bot->skimmed_profit_usd, pools.skimmed_cash_pool_usd),
                                                     max_money(order.booked_skimmed_profit_usd, Money{}));
                    delta_skim = -r2(min_money(abs_money(desired), max_money(clawback, Money{})));
                }
                const Money compounded = r2(delta_realized - delta_skim);
                order.booked_realized_profit_usd = new_total;
                order.booked_skimmed_profit_usd = r2(max_money(order.booked_skimmed_profit_usd + delta_skim, Money{}));
                ctx.db().save_order(order);
                pools.broker_cash_usd = r2(pools.broker_cash_usd + compounded);
                pools.skimmed_cash_pool_usd = r2(max_money(pools.skimmed_cash_pool_usd + delta_skim, Money{}));
                bot->realized_profit_usd = r2(bot->realized_profit_usd + delta_realized);
                bot->skimmed_profit_usd = r2(max_money(bot->skimmed_profit_usd + delta_skim, Money{}));
                if (bot->strategy_type == storage::StrategyType::ClassicGrid && bot->classic_grid &&
                    order.leg_type == storage::LegType::TpTier && order.leg_index >= 0) {
                    bot->classic_grid->realized_grid_profit_usd = r2(bot->classic_grid->realized_grid_profit_usd + delta_realized);
                }
                storage::CashflowEntry e = cashflow_row(ctx, *bot, label);
                if (order.cycle_count) e.cycle_count = *order.cycle_count;
                e.sell_price = confirmed;
                e.gross_proceeds_usd = gross_diff;
                e.fee_usd = fee_diff;
                e.realized_profit_usd = delta_realized;
                e.profit_skimmed_usd = delta_skim;
                e.profit_compounded_usd = compounded;
                save_cf(std::move(e));
            }
            ctx.db().save_bot(*bot, now);
        } else if (order.bot_id) {
            pools.broker_cash_usd = r2(pools.broker_cash_usd + cash_delta);
        } else {
            pools.broker_cash_usd = r2(pools.broker_cash_usd + cash_delta);
            auto pos = ctx.db().get_manual_position(order.symbol);
            if (!pre_rows.empty() && ctx.db().get_kv("spot_seed:" + order.symbol) &&
                !ctx.db().get_kv("manual_transfer_ckpt:" + order.symbol)) {
                if (!replay_spot(ctx, order, {}, corr_cap)) throw UnreconstructiblePriceCorrRollback{};
            } else if (buy) {
                // P1-07 + R6-P2-01: chronologically allocate buy cost correction & compute order-independent avg_cost!
                const Shares cur_sh = pos ? pos->shares : Shares{};
                const BuyReplaySplit split = compute_buy_cost_replay(
                    ctx, order, cur_sh, r2(-cash_delta), gross_diff, fee_diff,
                    storage::LedgerDb::OwnerFillScope::ManualSpot, per_fill_diffs, std::nullopt, &per_fill_amounts);
                if (split.unreconstructible) throw UnreconstructiblePriceCorrRollback{};
                if (pos && pos->shares.is_positive()) {
                    if (corr_cap) corr_cap->held_gross_delta += split.held_gross_diff;
                    pos->pure_cost = split.exact_remaining_gross.value_or(r2(held_gross(*pos) + split.held_gross_diff));
                    pos->total_cost_basis = r2(max_money(pos->total_cost_basis + split.held_cost_diff, Money{}));
                    if (!fee_only) pos->avg_cost = avg_from_principal(*pos->pure_cost, pos->shares);
                    if (!split.realized_pnl_diff.is_zero()) {
                        pos->realized_pnl_usd = r2(pos->realized_pnl_usd + split.realized_pnl_diff);
                    }
                    ctx.db().save_manual_position(*pos, now);
                }
                if (!split.realized_pnl_diff.is_zero()) {
                    storage::ManualRealizedPnl row;
                    row.id = new_id("mpnl-", 8); row.order_id = order.id; row.symbol = order.symbol;
                    row.avg_cost = confirmed; row.realized_pnl_usd = split.realized_pnl_diff; row.created_at = now;
                    ctx.db().save_manual_realized_pnl(row);
                    if (corr_cap != nullptr) {
                        corr_cap->manual_realized_pnl_delta = r2(corr_cap->manual_realized_pnl_delta + split.realized_pnl_diff);
                    }
                }
            } else {
                if (pos) {
                    pos->realized_pnl_usd = r2(pos->realized_pnl_usd + cash_delta);
                    ctx.db().save_manual_position(*pos, now);
                }
                storage::ManualRealizedPnl row;
                row.id = new_id("mpnl-", 8); row.order_id = order.id; row.symbol = order.symbol;
                row.sell_price = confirmed; row.gross_proceeds_usd = gross_diff; row.fee_usd = fee_diff;
                row.realized_pnl_usd = cash_delta; row.created_at = now;
                ctx.db().save_manual_realized_pnl(row);
                if (corr_cap != nullptr) {
                    corr_cap->manual_realized_pnl_delta = r2(corr_cap->manual_realized_pnl_delta + cash_delta);
                }
            }
        }
        ctx.save_pools(pools);
        if (fee_only) ctx.db().delete_kv("us_fee_review:" + order.id);
        if (!history.empty()) {
            if (corr_cap && corr_cap->defer_cascade) {
                corr_cap->fee_history.merge(history);
            } else cascade_us_fees(ctx, order.id, history, s, nullptr, resliced);
        }
    });
    } catch (const UnreconstructiblePriceCorrRollback&) {
        aborted_unreconstructible = true;
        if (auto fresh = ctx.db().get_order_by_id(order.id)) order = std::move(*fresh);
    }
    if (aborted_unreconstructible) {
        if (out_aborted_unreconstructible != nullptr) *out_aborted_unreconstructible = true;
        return std::nullopt;
    }
    Json p = Json::object();
    p["order"] = order_json(order); p["old_price"] = px_json(old_p);
    p["new_price"] = px_json(confirmed); p["cash_delta_usd"] = money_json(total_cash_delta);
    if (fee_only) p["fee_only"] = true;
    EngineEvent ev = make_event("order_price_corrected", std::move(p));
    if (emit_now) { ctx.touch(); ctx.emit(ev); }
    return ev;
}

}  // namespace gt::engine
