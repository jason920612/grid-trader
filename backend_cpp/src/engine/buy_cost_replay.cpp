// Replay the original and corrected cost bases in chronological fill order.
#include "engine/us_fee_timeline.hpp"
#include "storage/codec_common.hpp"

#include <algorithm>

namespace gt::engine {

void save_grid_edit_basis(EngineContext& ctx, const storage::BotConfig& bot, const std::map<std::int64_t, Money>& basis) {
    const auto& levels = bot.classic_grid->levels;
    Money cost;
    Shares held;
    for (const auto& lv : levels) {
        if (!lv.holding_shares.is_positive()) continue;
        held = held + lv.holding_shares;
        const auto it = basis.find(lv.index);
        cost = r2(cost + (it != basis.end() ? it->second : Money{}) + lv.entry_fee_usd);
    }
    if (held != bot.total_shares || (held.is_positive() && cost != r2(bot.total_cost_basis)))
        throw EngineError("普通網格重新分配成本守恆驗證失敗，已中止修改並回滾");

    std::int64_t cutoff = 0;
    for (const auto& f : ctx.db().list_owner_fills_chronological(bot.symbol, bot.id, bot.cycle_count,
             storage::LedgerDb::OwnerFillScope::RegularBot)) cutoff = std::max(cutoff, f.rowid);
    save_cg_lv_basis(ctx, bot.id, basis);
    save_cg_edit_checkpoint(ctx, bot.id, bot.cycle_count, cutoff, levels, basis);
}

// Edits pool entry fees and allocate them by cumulative shares in ascending
// level order. Retain each distribution so a later fee change can cross edits.
void save_grid_remap(EngineContext& ctx, const std::string& id, Json& checkpoint) {
    const auto raw = ctx.db().get_kv("cg_edit_ckpt:" + id);
    if (!raw) return;
    const auto previous = Json::parse(*raw, nullptr, false);
    if (!previous.is_object() || previous.value("cycle_count", -1LL) != checkpoint.at("cycle_count")) return;
    auto history = previous.value("remaps", Json::array());
    if (previous.at("cutoff_rowid") != checkpoint.at("cutoff_rowid")) {
        Json shares = Json::object();
        for (const auto& [key, lv] : previous.at("levels").items()) shares[key] = lv.at("shares");
        history.push_back({{"cutoff", previous.at("cutoff_rowid")}, {"shares", std::move(shares)}});
    }
    if (!history.empty()) checkpoint["remaps"] = std::move(history);
}

namespace {
struct GridFees {
    std::int64_t shares{};
    Money old_fee{}, new_fee{};
};
using FeeGrid = std::map<std::int64_t, GridFees>;
using Allocation = std::map<std::int64_t, std::int64_t>;
using GridFill = storage::LedgerDb::OwnerFillChronRow;

Allocation grid_allocation(EngineContext& ctx, const GridFill& f) {
    const bool buy = f.action == "BUY";
    const auto rows = buy ? load_cg_init_fill_allocs(ctx, f.order_id) : load_cg_sell_fill_allocs(ctx, f.order_id);
    if (const auto it = rows.find(f.cum_filled_qty.count()); it != rows.end()) return it->second;
    const auto totals = buy ? load_cg_init_alloc(ctx, f.order_id) : load_cg_sell_alloc(ctx, f.order_id);
    if (totals.size() == 1) return {{totals.begin()->first, f.delta_qty.count()}};
    if (!totals.empty()) return totals;  // validated against the actual fill quantity below
    if (!f.leg_index || *f.leg_index < 0) throw UnreconstructiblePriceCorrRollback{};
    return {{*f.leg_index, f.delta_qty.count()}};
}

void remap_fees(FeeGrid& grid, const Allocation& shares) {
    GridFees sum;
    for (const auto& [idx, lv] : grid) {
        sum.shares += lv.shares;
        sum.old_fee += lv.old_fee;
        sum.new_fee += lv.new_fee;
    }
    grid.clear();
    std::int64_t done = 0;
    Money old_sum, new_sum;
    for (const auto& [idx, qty] : shares) {
        done += qty;
        if (qty <= 0 || done > sum.shares) throw UnreconstructiblePriceCorrRollback{};
        const auto old = mul_frac_2dp(sum.old_fee, done, sum.shares);
        const auto now = mul_frac_2dp(sum.new_fee, done, sum.shares);
        grid[idx] = {qty, old - old_sum, now - new_sum};
        old_sum = old;
        new_sum = now;
    }
    if (done != sum.shares) throw UnreconstructiblePriceCorrRollback{};
}

void grid_fee_fill(EngineContext& ctx, FeeGrid& grid, const GridFill& f, Money previous,
                   std::map<std::string, Money>& realized) {
    const auto allocation = grid_allocation(ctx, f);
    std::int64_t assigned = 0;
    Money prior, updated;
    // Initial purchases allocate to the highest price level first.
    for (auto it = allocation.rbegin(); it != allocation.rend(); ++it) {
        const auto [idx, qty] = *it;
        auto& lv = grid[idx];
        assigned += qty;
        if (qty <= 0 || assigned > f.delta_qty.count()) throw UnreconstructiblePriceCorrRollback{};
        if (f.action == "BUY") {
            const auto a = mul_frac_2dp(previous, assigned, f.delta_qty.count());
            const auto b = mul_frac_2dp(f.fee_usd, assigned, f.delta_qty.count());
            lv.old_fee += a - prior;
            lv.new_fee += b - updated;
            prior = a;
            updated = b;
            lv.shares += qty;
        } else {
            if (f.action != "SELL" || qty > lv.shares) throw UnreconstructiblePriceCorrRollback{};
            const auto a = mul_frac_2dp(lv.old_fee, qty, lv.shares);
            const auto b = mul_frac_2dp(lv.new_fee, qty, lv.shares);
            realized[f.order_id] += a - b;
            lv.old_fee -= a;
            lv.new_fee -= b;
            lv.shares -= qty;
        }
    }
    if (assigned != f.reported_qty.count()) throw UnreconstructiblePriceCorrRollback{};
}
}  // namespace

std::optional<BuyReplaySplit> replay_edited_grid_fees(EngineContext& ctx, storage::BotConfig& bot,
    const storage::OrderRecord& order, const std::map<std::string, FillAmounts>& amounts, Money fee_diff) {
    const auto edit = load_cg_edit_checkpoint(ctx, bot.id, order.cycle_count);
    if (!edit) return std::nullopt;
    const auto rows = ctx.db().list_owner_fills_chronological(order.symbol, bot.id, order.cycle_count,
        storage::LedgerDb::OwnerFillScope::RegularBot);
    if (std::none_of(rows.begin(), rows.end(), [&](const auto& f) {
            return f.order_id == order.id && f.rowid <= edit->cutoff_rowid;
        })) return std::nullopt;
    const auto key = "cg_edit_ckpt:" + bot.id;
    auto checkpoint = Json::parse(ctx.db().get_kv(key).value());
    std::map<std::int64_t, Allocation> cuts;
    const auto history = checkpoint.value("remaps", Json::array());
    for (const auto& prior : history) {
        auto& cut = cuts[prior.at("cutoff").get<std::int64_t>()];
        for (const auto& [idx, qty] : prior.at("shares").items()) cut[std::stoll(idx)] = qty.get<std::int64_t>();
    }
    auto& last = cuts[edit->cutoff_rowid];
    for (const auto& [idx, lv] : edit->levels) last[idx] = lv.shares;
    FeeGrid grid;
    const auto seed = ctx.db().get_kv("levels:bot_seed:" + bot.id + ":" + std::to_string(bot.cycle_count) + ":" + order.symbol);
    if (seed) {
        const auto initial = Json::parse(*seed);
        std::int64_t idx = 0;
        for (const auto& lv : initial) {
            const auto fee = Money::from_raw(lv.at(2).get<std::int64_t>());
            grid[idx++] = {lv.at(0).get<std::int64_t>(), fee, fee};
        }
    }
    std::map<std::string, Money> realized;
    auto next = cuts.begin();
    std::int64_t boundary = 0;
    const auto remap = [&] {
        boundary = next->first;
        remap_fees(grid, next->second);
        if (boundary == edit->cutoff_rowid) {
            for (const auto& [idx, lv] : grid) {
                if (lv.old_fee != edit->levels.at(idx).fee) throw UnreconstructiblePriceCorrRollback{};
                checkpoint["levels"][std::to_string(idx)]["fee"] = core::to_string(lv.new_fee);
            }
        }
        ++next;
    };
    for (const auto& f : rows) {
        while (next != cuts.end() && f.rowid > next->first) remap();
        if (f.rowid <= boundary || (f.order_id == order.id && !amounts.contains(f.fill_id)))
            throw UnreconstructiblePriceCorrRollback{};
        grid_fee_fill(ctx, grid, f, f.order_id == order.id ? amounts.at(f.fill_id).old_fee : f.fee_usd, realized);
    }
    while (next != cuts.end()) remap();
    BuyReplaySplit split{};
    split.replayed = true;
    for (auto& lv : bot.classic_grid->levels) {
        const auto& replay = grid[lv.index];
        if (replay.shares != lv.holding_shares.count() || replay.old_fee != lv.entry_fee_usd)
            throw UnreconstructiblePriceCorrRollback{};
        split.held_fee_diff += replay.new_fee - replay.old_fee;
        lv.entry_fee_usd = replay.new_fee;
    }
    for (const auto& [id, delta] : realized) {
        if (!delta.is_zero()) split.sell_order_deltas.emplace_back(id, delta);
        split.realized_pnl_diff += delta;
    }
    split.held_cost_diff = split.held_fee_diff;
    if (split.held_cost_diff - split.realized_pnl_diff != fee_diff) throw UnreconstructiblePriceCorrRollback{};
    ctx.db().set_kv(key, storage::codec::python_json_dumps(checkpoint), ctx.now_iso());
    return split;
}

std::optional<CgEditCheckpoint> select_cg_fills(EngineContext& ctx, const storage::OrderRecord& order,
    std::vector<storage::LedgerDb::OwnerFillChronRow>& fills, bool& before_edit) {
    before_edit = false;
    if (!order.bot_id) return std::nullopt;
    auto checkpoint = load_cg_edit_checkpoint(ctx, *order.bot_id, order.cycle_count);
    if (!checkpoint) return std::nullopt;
    bool after_edit = false;
    for (const auto& f : fills) {
        if (f.order_id != order.id) continue;
        if (f.rowid <= checkpoint->cutoff_rowid) before_edit = true;
        else after_edit = true;
    }
    if (before_edit && after_edit) throw UnreconstructiblePriceCorrRollback{};
    std::erase_if(fills, [&](const auto& f) { return (f.rowid <= checkpoint->cutoff_rowid) != before_edit; });
    // Checkpoint levels describe the new grid only. A closed level must
    // reconcile against its original sales, even when its index was reused.
    return before_edit ? std::nullopt : checkpoint;
}

BuyReplaySplit compute_buy_cost_replay(
    EngineContext& ctx, const storage::OrderRecord& order, Shares current_shares, Money cost_diff, Money gross_diff,
    Money fee_diff, storage::LedgerDb::OwnerFillScope scope,
    const std::map<std::string, std::pair<Money, Money>>& per_fill_diffs,
    std::optional<std::int64_t> filter_leg_index, const std::map<std::string, FillAmounts>* per_fill_amounts) {
    BuyReplaySplit out{cost_diff, gross_diff, fee_diff, Money{}, std::nullopt, {}, false};
    auto fills = ctx.db().list_owner_fills_chronological(order.symbol, order.bot_id, order.cycle_count, scope);
    std::optional<CgEditLevelStart> ckpt_start;
    bool before_edit = false;
    if (filter_leg_index) {
        ckpt_start = filter_cg_level_fills(ctx, order, *filter_leg_index, fills, &before_edit);
        if (before_edit) current_shares = {};
    } else if (const auto tr_ckpt = apply_owner_transfer_checkpoint(ctx, order, scope, fills)) {
        if (!tr_ckpt->valid) {
            out.unreconstructible = true;
            return out;
        }
        ckpt_start = CgEditLevelStart{tr_ckpt->shares, tr_ckpt->gross, tr_ckpt->fee};
    }
    std::int64_t order_fill_rows = 0;
    std::int64_t order_fill_qty = 0;
    std::int64_t net_fills = 0;
    bool seen_order_fill = false;
    bool has_sell_after_order = false;
    for (const auto& f : fills) {
        if (f.action == "BUY") net_fills += f.delta_qty.count();
        else if (f.action == "SELL") {
            net_fills -= f.delta_qty.count();
            if (seen_order_fill && f.delta_qty.is_positive()) has_sell_after_order = true;
        }
        if (f.order_id == order.id && f.action == "BUY" && f.delta_qty.is_positive()) {
            ++order_fill_rows;
            order_fill_qty += f.delta_qty.count();
            seen_order_fill = true;
        }
    }
    if (order_fill_rows == 0 || order_fill_qty <= 0) {
        if (before_edit) throw UnreconstructiblePriceCorrRollback{};
        if (!current_shares.is_positive()) {
            out.held_cost_diff = out.held_gross_diff = out.held_fee_diff = Money{};
            out.realized_pnl_diff = r2(-cost_diff);
        }
        return out;
    }
    out.replayed = true;
    const bool ckpt_consistent = ckpt_start.has_value() && (ckpt_start->shares + net_fills == current_shares.count());
    if (ckpt_start && !ckpt_consistent) {
        if (!filter_leg_index) {
            out.unreconstructible = true;
            return out;
        }
        ckpt_start.reset();
    }
    const std::int64_t init_held = ckpt_start ? ckpt_start->shares : std::max<std::int64_t>(0, current_shares.count() - net_fills);
    const Money start_g = ckpt_start ? ckpt_start->basis : Money{};
    const Money start_f = ckpt_start ? ckpt_start->fee : Money{};
    // R12-11: nonzero opening holdings + intervening sell without a reconstructible transfer checkpoint cannot be
    // HalfEven-replayed accurately -> flag unreconstructible so apply_tentative_price_correction rolls back & quarantines!
    if (per_fill_amounts != nullptr && !per_fill_amounts->empty() && init_held > 0 && !ckpt_start.has_value() &&
        has_sell_after_order) {
        out.unreconstructible = true;
        return out;
    }
    bool use_dual = (per_fill_amounts != nullptr && !per_fill_amounts->empty() && (init_held == 0 || ckpt_start.has_value()));
    if (use_dual) {
        for (const auto& f : fills) {
            if (f.order_id == order.id && f.action == "BUY" && f.delta_qty.is_positive() &&
                per_fill_amounts->find(f.fill_id) == per_fill_amounts->end()) {
                use_dual = false;
                break;
            }
        }
    }
    const bool split_gf = filter_leg_index.has_value();  // ClassicGrid rounds gross & fee separately; others round combined basis!
    std::int64_t held = init_held;
    Money rem_cost, rem_gross, rem_fee, sold_cost, exact_held_gross = start_g;
    Money old_rem_g = start_g, new_rem_g = start_g, old_rem_f = start_f, new_rem_f = start_f;
    Money old_rem_c = r2(start_g + start_f), new_rem_c = r2(start_g + start_f);
    bool exact_gross_valid = (init_held == 0 || ckpt_start.has_value());
    Money injected_cost, injected_gross, injected_fee;
    std::int64_t seen_rows = 0;
    std::map<std::string, std::size_t> sell_idx;
    for (const auto& f : fills) {
        if (f.action == "BUY") {
            if (f.order_id == order.id && f.delta_qty.is_positive()) {
                ++seen_rows;
                Money part_c, part_g, part_f;
                if (use_dual) {
                    const auto& fa = per_fill_amounts->at(f.fill_id);
                    old_rem_g = r2(old_rem_g + fa.old_gross); new_rem_g = r2(new_rem_g + fa.new_gross);
                    old_rem_f = r2(old_rem_f + fa.old_fee); new_rem_f = r2(new_rem_f + fa.new_fee);
                    old_rem_c = r2(old_rem_c + r2(fa.old_gross + fa.old_fee));
                    new_rem_c = r2(new_rem_c + r2(fa.new_gross + fa.new_fee));
                    part_g = r2(fa.new_gross - fa.old_gross); part_f = r2(fa.new_fee - fa.old_fee); part_c = r2(part_g + part_f);
                } else if (const auto dit = per_fill_diffs.find(f.fill_id); dit != per_fill_diffs.end()) {
                    part_c = dit->second.first; part_g = dit->second.second; part_f = r2(part_c - part_g);
                } else {
                    part_c = seen_rows == order_fill_rows ? r2(cost_diff - injected_cost) : mul_frac_2dp(cost_diff, f.delta_qty.count(), order_fill_qty);
                    part_g = seen_rows == order_fill_rows ? r2(gross_diff - injected_gross) : mul_frac_2dp(gross_diff, f.delta_qty.count(), order_fill_qty);
                    part_f = seen_rows == order_fill_rows ? r2(fee_diff - injected_fee) : mul_frac_2dp(fee_diff, f.delta_qty.count(), order_fill_qty);
                }
                injected_cost = r2(injected_cost + part_c); injected_gross = r2(injected_gross + part_g); injected_fee = r2(injected_fee + part_f);
                rem_cost = r2(rem_cost + part_c); rem_gross = r2(rem_gross + part_g); rem_fee = r2(rem_fee + part_f);
            } else if (use_dual && f.delta_qty.is_positive()) {
                old_rem_g = r2(old_rem_g + f.notional_usd); new_rem_g = r2(new_rem_g + f.notional_usd);
                old_rem_f = r2(old_rem_f + f.fee_usd); new_rem_f = r2(new_rem_f + f.fee_usd);
                const Money fc = r2(f.notional_usd + f.fee_usd);
                old_rem_c = r2(old_rem_c + fc); new_rem_c = r2(new_rem_c + fc);
            }
            if (exact_gross_valid) {
                if (f.notional_usd.is_positive()) exact_held_gross = r2(exact_held_gross + f.notional_usd);
                else exact_gross_valid = false;
            }
            held += f.delta_qty.count();
        } else if (f.action == "SELL") {
            const std::int64_t sold = std::min(f.delta_qty.count(), held);
            if (sold > 0 && held > 0) {
                Money out_c;
                if (use_dual) {
                    const Money old_og = (sold == held) ? old_rem_g : mul_frac_2dp(old_rem_g, sold, held);
                    const Money new_og = (sold == held) ? new_rem_g : mul_frac_2dp(new_rem_g, sold, held);
                    const Money old_of = (sold == held) ? old_rem_f : mul_frac_2dp(old_rem_f, sold, held);
                    const Money new_of = (sold == held) ? new_rem_f : mul_frac_2dp(new_rem_f, sold, held);
                    old_rem_g = r2(old_rem_g - old_og); new_rem_g = r2(new_rem_g - new_og);
                    old_rem_f = r2(old_rem_f - old_of); new_rem_f = r2(new_rem_f - new_of);
                    if (split_gf) {
                        out_c = r2(r2(new_og + new_of) - r2(old_og + old_of));
                    } else {
                        const Money old_oc = (sold == held) ? old_rem_c : mul_frac_2dp(old_rem_c, sold, held);
                        const Money new_oc = (sold == held) ? new_rem_c : mul_frac_2dp(new_rem_c, sold, held);
                        old_rem_c = r2(old_rem_c - old_oc); new_rem_c = r2(new_rem_c - new_oc);
                        out_c = r2(new_oc - old_oc);
                    }
                } else if (!rem_cost.is_zero() || !rem_gross.is_zero() || !rem_fee.is_zero()) {
                    out_c = mul_frac_2dp(rem_cost, sold, held);
                    const Money out_g = mul_frac_2dp(rem_gross, sold, held);
                    const Money out_f = mul_frac_2dp(rem_fee, sold, held);
                    rem_cost = r2(rem_cost - out_c); rem_gross = r2(rem_gross - out_g); rem_fee = r2(rem_fee - out_f);
                }
                sold_cost = r2(sold_cost + out_c);
                if (!out_c.is_zero() && !f.order_id.empty()) {
                    const Money pnl_d = r2(-out_c);
                    const auto sit = sell_idx.find(f.order_id);
                    if (sit == sell_idx.end()) {
                        sell_idx.emplace(f.order_id, out.sell_order_deltas.size());
                        out.sell_order_deltas.emplace_back(f.order_id, pnl_d);
                    } else {
                        out.sell_order_deltas[sit->second].second = r2(out.sell_order_deltas[sit->second].second + pnl_d);
                    }
                }
                if (exact_gross_valid) {
                    const Money g_out = mul_frac_2dp(exact_held_gross, sold, held);
                    exact_held_gross = r2(max_money(exact_held_gross - g_out, Money{}));
                }
            }
            held -= sold;
        }
    }
    if (use_dual) {
        out.held_gross_diff = r2(new_rem_g - old_rem_g);
        out.held_fee_diff = r2(new_rem_f - old_rem_f);
        out.held_cost_diff = split_gf ? r2(out.held_gross_diff + out.held_fee_diff) : r2(new_rem_c - old_rem_c);
    } else {
        out.held_cost_diff = rem_cost;
        out.held_gross_diff = rem_gross;
        out.held_fee_diff = rem_fee;
    }
    out.realized_pnl_diff = r2(-sold_cost);
    if (before_edit && (!out.held_fee_diff.is_zero() || !out.held_gross_diff.is_zero() || sold_cost != cost_diff))
        throw UnreconstructiblePriceCorrRollback{};
    if (use_dual && held == current_shares.count() && held > 0 && new_rem_g.is_positive()) {
        out.exact_remaining_gross = new_rem_g;
    } else if (exact_gross_valid && held == current_shares.count() && held > 0 && exact_held_gross.is_positive()) {
        out.exact_remaining_gross = exact_held_gross;
    }
    return out;
}

}  // namespace gt::engine
