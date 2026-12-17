// GridTrader Stage 2.2 - Pionex-style Intraday Classic Grid Trailing Up (1A steady limit + 2A budget-safe share step-down).
// Zero binary floats: all price, budget, fee, and integer-share arithmetic uses exact fixed-point types.
#include "engine/classic_grid.hpp"

#include "core/fixed.hpp"
#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/order_cancel.hpp"
#include "engine/us_fee_timeline.hpp"
#include "market/tick_size.hpp"
#include "storage/codec_common.hpp"

#include <algorithm>
#include <map>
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

    // R11-02 (P0): defer trailing-up while any order for this bot still awaits price finalization!
    if (!pending_price_finalization_orders(ctx, bot.id, bot.symbol, false).empty()) return out;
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
        const auto res = ctx.db().list_reserved_orders_safe(true);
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
        if (!fresh || !fresh->classic_grid || fresh->total_shares.is_positive() || fresh->classic_grid->exit_active ||
            !pending_price_finalization_orders(ctx, fresh->id, fresh->symbol, false).empty()) return;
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
        ctx.db().delete_kv("cg_lv_basis:" + fresh->id);
        std::int64_t max_rid = 0;
        for (const auto& rf : ctx.db().list_owner_fills_chronological(
                 fresh->symbol, fresh->id, fresh->cycle_count, storage::LedgerDb::OwnerFillScope::RegularBot)) {
            if (rf.rowid > max_rid) max_rid = rf.rowid;
        }
        save_cg_edit_checkpoint(ctx, fresh->id, fresh->cycle_count, max_rid, cg.levels, {});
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

// R7-09 + R8-03 + R8-05 + R9-03 + R9-10: ClassicGrid per-level basis, per-fill allocation & descending exact replay.
namespace {

std::map<std::int64_t, std::int64_t> load_cg_map(EngineContext& ctx, const std::string& key) {
    std::map<std::int64_t, std::int64_t> out;
    const auto raw = ctx.db().get_kv(key);
    if (!raw || raw->empty()) return out;
    try {
        const Json j = storage::codec::parse_json(*raw);
        if (!j.is_object()) return out;
        for (const auto& [k, v] : j.items()) {
            if (!v.is_number_integer()) continue;
            const std::int64_t idx = std::stoll(k), qty = v.get<std::int64_t>();
            if (idx >= 0 && qty > 0) out[idx] = qty;
        }
    } catch (...) {
    }
    return out;
}

void record_cg_map(EngineContext& ctx, const std::string& key, const std::map<std::int64_t, std::int64_t>& alloc) {
    auto cur = load_cg_map(ctx, key);
    for (const auto& [k, v] : alloc) {
        if (k >= 0 && v > 0) cur[k] += v;
    }
    Json j = Json::object();
    for (const auto& [k, v] : cur) j[std::to_string(k)] = v;
    ctx.db().set_kv(key, storage::codec::python_json_dumps(j), ctx.now_iso());
}

CgFillAllocMap load_cg_fills(EngineContext& ctx, const std::string& key) {
    CgFillAllocMap out;
    const auto raw = ctx.db().get_kv(key);
    if (!raw || raw->empty()) return out;
    try {
        const Json j = storage::codec::parse_json(*raw);
        if (!j.is_object()) return out;
        for (const auto& [ck, mv] : j.items()) {
            if (!mv.is_object()) continue;
            const std::int64_t cum = std::stoll(ck);
            if (cum <= 0) continue;
            auto& m = out[cum];
            for (const auto& [lk, qv] : mv.items()) {
                if (!qv.is_number_integer()) continue;
                const std::int64_t idx = std::stoll(lk), qty = qv.get<std::int64_t>();
                if (idx >= 0 && qty > 0) m[idx] = qty;
            }
        }
    } catch (...) {
    }
    return out;
}

void record_cg_fill(EngineContext& ctx, const std::string& key, Shares cum_qty,
                    const std::map<std::int64_t, std::int64_t>& alloc) {
    if (!cum_qty.is_positive() || alloc.empty()) return;
    auto cur = load_cg_fills(ctx, key);
    auto& slot = cur[cum_qty.count()];
    for (const auto& [k, v] : alloc) {
        if (k >= 0 && v > 0) slot[k] += v;
    }
    Json j = Json::object();
    for (const auto& [ck, m] : cur) {
        Json mj = Json::object();
        for (const auto& [lk, qv] : m) mj[std::to_string(lk)] = qv;
        j[std::to_string(ck)] = std::move(mj);
    }
    ctx.db().set_kv(key, storage::codec::python_json_dumps(j), ctx.now_iso());
}

Money slice_desc_amt(Money total_amt, std::int64_t prev_higher_q, std::int64_t part_q, std::int64_t fill_tot) {
    if (part_q <= 0 || fill_tot <= 0 || total_amt.is_zero()) return Money{};
    const std::int64_t cur_q = prev_higher_q + part_q;
    const Money hi = (cur_q == fill_tot) ? total_amt : mul_frac_2dp(total_amt, cur_q, fill_tot);
    const Money lo = (prev_higher_q == 0) ? Money{} : mul_frac_2dp(total_amt, prev_higher_q, fill_tot);
    return r2(hi - lo);
}

}  // namespace

std::map<std::int64_t, std::int64_t> load_cg_init_alloc(EngineContext& ctx, const std::string& order_id) {
    return load_cg_map(ctx, "cg_init_alloc:" + order_id);
}
void record_cg_init_alloc(EngineContext& ctx, const std::string& order_id, const std::map<std::int64_t, std::int64_t>& alloc) {
    record_cg_map(ctx, "cg_init_alloc:" + order_id, alloc);
}
std::map<std::int64_t, std::int64_t> load_cg_sell_alloc(EngineContext& ctx, const std::string& order_id) {
    return load_cg_map(ctx, "cg_sell_alloc:" + order_id);
}
void record_cg_sell_alloc(EngineContext& ctx, const std::string& order_id, const std::map<std::int64_t, std::int64_t>& alloc) {
    record_cg_map(ctx, "cg_sell_alloc:" + order_id, alloc);
}
void record_cg_init_fill_alloc(EngineContext& ctx, const std::string& order_id, Shares cum_qty,
                               const std::map<std::int64_t, std::int64_t>& alloc) {
    record_cg_fill(ctx, "cg_init_fills:" + order_id, cum_qty, alloc);
}
CgFillAllocMap load_cg_init_fill_allocs(EngineContext& ctx, const std::string& order_id) {
    return load_cg_fills(ctx, "cg_init_fills:" + order_id);
}
void record_cg_sell_fill_alloc(EngineContext& ctx, const std::string& order_id, Shares cum_qty,
                               const std::map<std::int64_t, std::int64_t>& alloc) {
    record_cg_fill(ctx, "cg_sell_fills:" + order_id, cum_qty, alloc);
}
CgFillAllocMap load_cg_sell_fill_allocs(EngineContext& ctx, const std::string& order_id) {
    return load_cg_fills(ctx, "cg_sell_fills:" + order_id);
}

std::map<std::int64_t, Money> load_cg_lv_basis(EngineContext& ctx, const std::string& bot_id) {
    std::map<std::int64_t, Money> out;
    const auto raw = ctx.db().get_kv("cg_lv_basis:" + bot_id);
    if (!raw || raw->empty()) return out;
    try {
        const Json j = storage::codec::parse_json(*raw);
        if (!j.is_object()) return out;
        for (const auto& [k, v] : j.items()) {
            const std::int64_t idx = std::stoll(k);
            if (idx < 0 || !v.is_string()) continue;
            if (const auto m = core::parse_money(v.get_ref<const std::string&>()); m && !m->is_negative()) out[idx] = r2(*m);
        }
    } catch (...) {
    }
    return out;
}

void save_cg_lv_basis(EngineContext& ctx, const std::string& bot_id, const std::map<std::int64_t, Money>& basis) {
    Json j = Json::object();
    for (const auto& [idx, m] : basis) {
        if (idx >= 0 && m.is_positive()) j[std::to_string(idx)] = core::to_string(r2(m));
    }
    if (j.empty()) ctx.db().delete_kv("cg_lv_basis:" + bot_id);
    else ctx.db().set_kv("cg_lv_basis:" + bot_id, storage::codec::python_json_dumps(j), ctx.now_iso());
}

void save_cg_edit_checkpoint(EngineContext& ctx, const std::string& bot_id, std::int64_t cycle_count,
                             std::int64_t cutoff_rowid, const std::vector<storage::ClassicGridLevel>& levels,
                             const std::map<std::int64_t, Money>& lv_basis) {
    Json lvs = Json::object();
    for (const auto& lv : levels) {
        if (!lv.holding_shares.is_positive()) continue;
        const auto bit = lv_basis.find(lv.index);
        const Money b = bit != lv_basis.end() ? bit->second : notional_2dp(lv.entry_price, lv.holding_shares);
        lvs[std::to_string(lv.index)] = Json{
            {"shares", lv.holding_shares.count()},
            {"basis", core::to_string(r2(b))},
            {"fee", core::to_string(r2(lv.entry_fee_usd))},
        };
    }
    Json payload{{"cycle_count", cycle_count}, {"cutoff_rowid", cutoff_rowid}, {"levels", std::move(lvs)}};
    save_grid_remap(ctx, bot_id, payload);
    ctx.db().set_kv("cg_edit_ckpt:" + bot_id, storage::codec::python_json_dumps(payload), ctx.now_iso());
}

std::optional<CgEditCheckpoint> load_cg_edit_checkpoint(EngineContext& ctx, const std::string& bot_id,
                                                        std::optional<std::int64_t> cycle_count) {
    const auto raw = ctx.db().get_kv("cg_edit_ckpt:" + bot_id);
    if (!raw || raw->empty()) return std::nullopt;
    try {
        const Json j = storage::codec::parse_json(*raw);
        if (!j.is_object() || !j.contains("cutoff_rowid") || !j["cutoff_rowid"].is_number_integer()) return std::nullopt;
        CgEditCheckpoint ck;
        ck.cycle_count = j.contains("cycle_count") && j["cycle_count"].is_number_integer() ? j["cycle_count"].get<std::int64_t>() : 0;
        if (cycle_count && ck.cycle_count != *cycle_count) return std::nullopt;
        ck.cutoff_rowid = j["cutoff_rowid"].get<std::int64_t>();
        if (j.contains("levels") && j["levels"].is_object()) {
            for (const auto& [k, v] : j["levels"].items()) {
                if (!v.is_object()) continue;
                const std::int64_t idx = std::stoll(k);
                if (idx < 0) continue;
                CgEditLevelStart st;
                if (v.contains("shares") && v["shares"].is_number_integer()) {
                    st.shares = std::max<std::int64_t>(0, v["shares"].get<std::int64_t>());
                }
                if (v.contains("basis") && v["basis"].is_string()) {
                    if (const auto m = core::parse_money(v["basis"].get_ref<const std::string&>()); m && !m->is_negative()) st.basis = r2(*m);
                }
                if (v.contains("fee") && v["fee"].is_string()) {
                    if (const auto m = core::parse_money(v["fee"].get_ref<const std::string&>()); m && !m->is_negative()) st.fee = r2(*m);
                }
                ck.levels[idx] = st;
            }
        }
        return ck;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

void delete_cg_edit_checkpoint(EngineContext& ctx, const std::string& bot_id) {
    ctx.db().delete_kv("cg_edit_ckpt:" + bot_id);
}

std::optional<CgEditLevelStart> filter_cg_level_fills(
    EngineContext& ctx, const storage::OrderRecord& order, std::int64_t lv_idx,
    std::vector<storage::LedgerDb::OwnerFillChronRow>& fills, bool* before_edit) {
    std::optional<CgEditLevelStart> start;
    bool prior = false;
    if (const auto ckpt = select_cg_fills(ctx, order, fills, prior)) {
        const auto lit = ckpt->levels.find(lv_idx);
        start = (lit != ckpt->levels.end()) ? lit->second : CgEditLevelStart{};
    }
    if (before_edit) *before_edit = prior;
    else if (prior) throw UnreconstructiblePriceCorrRollback{};
    std::map<std::string, std::pair<std::int64_t, std::int64_t>> stot, btot, sprog, bprog;
    std::map<std::string, std::map<std::int64_t, std::int64_t>> salloc, ialloc;
    std::map<std::string, CgFillAllocMap> sfill, ifill;
    for (const auto& f : fills) {
        if (!f.delta_qty.is_positive()) continue;
        auto& t = (f.action == "SELL") ? stot[f.order_id] : btot[f.order_id];
        ++t.first; t.second += f.delta_qty.count();
    }
    for (const auto& [oid, _] : stot) { salloc.emplace(oid, load_cg_sell_alloc(ctx, oid)); sfill.emplace(oid, load_cg_sell_fill_allocs(ctx, oid)); }
    for (const auto& [oid, _] : btot) { ialloc.emplace(oid, load_cg_init_alloc(ctx, oid)); ifill.emplace(oid, load_cg_init_fill_allocs(ctx, oid)); }
    auto prorate = [](std::int64_t total_lv, std::int64_t row_q, std::pair<std::int64_t, std::int64_t> tot,
                      std::pair<std::int64_t, std::int64_t>& pr) {
        ++pr.first;
        const std::int64_t p = (pr.first == tot.first || tot.second <= 0) ? (total_lv - pr.second) : ((total_lv * row_q) / tot.second);
        pr.second += p; return p;
    };
    std::vector<storage::LedgerDb::OwnerFillChronRow> out;
    for (auto& f : fills) {
        if (f.action == "SELL" && f.delta_qty.is_positive()) {
            if (const auto sfit = sfill.find(f.order_id); sfit != sfill.end()) {
                if (const auto cit = sfit->second.find(f.cum_filled_qty.count()); cit != sfit->second.end()) {
                    const auto lit = cit->second.find(lv_idx);
                    if (lit != cit->second.end() && lit->second > 0) { f.delta_qty = Shares::of(lit->second); out.push_back(std::move(f)); }
                    continue;
                }
            }
            if (const auto ait = salloc.find(f.order_id); ait != salloc.end() && !ait->second.empty()) {
                const auto lit = ait->second.find(lv_idx);
                if (lit == ait->second.end() || lit->second <= 0) continue;
                const std::int64_t pq = prorate(lit->second, f.delta_qty.count(), stot[f.order_id], sprog[f.order_id]);
                if (pq > 0) { f.delta_qty = Shares::of(pq); out.push_back(std::move(f)); }
                continue;
            }
        } else if (f.action == "BUY" && f.delta_qty.is_positive() && (!f.leg_index || *f.leg_index != lv_idx)) {
            if (const auto bfit = ifill.find(f.order_id); bfit != ifill.end()) {
                if (const auto cit = bfit->second.find(f.cum_filled_qty.count()); cit != bfit->second.end()) {
                    std::int64_t tot = 0, prev_h = 0, sh = 0;
                    for (const auto& [k, q] : cit->second) { if (k > lv_idx) prev_h += q; if (k == lv_idx) sh = q; tot += q; }
                    if (sh > 0 && tot > 0) {
                        f.notional_usd = slice_desc_amt(f.notional_usd, prev_h, sh, tot);
                        f.fee_usd = slice_desc_amt(f.fee_usd, prev_h, sh, tot);
                        f.delta_qty = Shares::of(sh); out.push_back(std::move(f));
                    }
                    continue;
                }
            }
            if (const auto ait = ialloc.find(f.order_id); ait != ialloc.end() && !ait->second.empty()) {
                const auto lit = ait->second.find(lv_idx);
                if (lit != ait->second.end() && lit->second > 0) {
                    const std::int64_t pq = prorate(lit->second, f.delta_qty.count(), btot[f.order_id], bprog[f.order_id]);
                    if (pq > 0 && f.delta_qty.is_positive()) {
                        f.notional_usd = mul_frac_2dp(f.notional_usd, pq, f.delta_qty.count());
                        f.fee_usd = mul_frac_2dp(f.fee_usd, pq, f.delta_qty.count());
                        f.delta_qty = Shares::of(pq); out.push_back(std::move(f));
                    }
                }
            }
            continue;
        }
        if (f.leg_index && *f.leg_index == lv_idx) out.push_back(std::move(f));
    }
    fills = std::move(out); return start;
}

std::optional<CgFillAllocMap> resolve_cg_init_fill_allocs(EngineContext& ctx, const storage::OrderRecord& order,
                                                          const std::map<std::int64_t, std::int64_t>& cg_alloc,
                                                          const std::vector<storage::OrderFill>& pre_rows,
                                                          bool has_per_fill_chunks) {
    CgFillAllocMap out;
    if (cg_alloc.empty() || pre_rows.empty()) return out;
    const CgFillAllocMap self_fills = load_cg_init_fill_allocs(ctx, order.id);
    std::map<std::int64_t, std::int64_t> rem = cg_alloc;
    std::vector<const storage::OrderFill*> untracked;
    std::int64_t untracked_sh = 0;
    for (const auto& r : pre_rows) {
        if (!r.delta_qty.is_positive()) continue;
        const auto sfit = self_fills.find(r.cum_filled_qty.count());
        if (sfit != self_fills.end() && !sfit->second.empty()) {
            std::int64_t sum = 0;
            for (const auto& [lv, q] : sfit->second) {
                sum += q; auto rit = rem.find(lv);
                if (rit == rem.end() || rit->second < q) return std::nullopt;
                rit->second -= q;
            }
            if (sum != r.delta_qty.count()) return std::nullopt;
            out[r.cum_filled_qty.count()] = sfit->second;
        } else { untracked.push_back(&r); untracked_sh += r.delta_qty.count(); }
    }
    std::int64_t rem_sh = 0;
    for (auto it = rem.begin(); it != rem.end();) {
        if (it->second <= 0) it = rem.erase(it); else { rem_sh += it->second; ++it; }
    }
    if (untracked.empty()) return rem_sh == 0 ? std::optional<CgFillAllocMap>(std::move(out)) : std::nullopt;
    if (rem_sh != untracked_sh) return (self_fills.empty() && !has_per_fill_chunks) ? std::optional<CgFillAllocMap>(CgFillAllocMap{}) : std::nullopt;
    if (untracked.size() == 1U) { out[untracked[0]->cum_filled_qty.count()] = std::move(rem); return out; }
    if (rem.size() == 1U) {
        const std::int64_t only_lv = rem.begin()->first;
        for (const auto* u : untracked) out[u->cum_filled_qty.count()] = {{only_lv, u->delta_qty.count()}};
        return out;
    }
    if (!self_fills.empty() || has_per_fill_chunks) return std::nullopt;
    return CgFillAllocMap{};
}

BuyReplaySplit replay_cg_init_level(EngineContext& ctx, const storage::OrderRecord& order, std::int64_t lv_idx,
                                    std::int64_t alloc_sh, Shares lv_end, Money cost_diff, Money gross_diff, Money fee_diff,
                                    const CgFillAllocMap& resolved_fills,
                                    const std::map<std::string, FillAmounts>& per_fill_amounts) {
    BuyReplaySplit out{cost_diff, gross_diff, fee_diff, Money{}, std::nullopt, {}};
    auto all_fills = ctx.db().list_owner_fills_chronological(order.symbol, order.bot_id, order.cycle_count,
                                                             storage::LedgerDb::OwnerFillScope::RegularBot);
    // R10-04: honor structural-edit replay checkpoint so pre-edit fills on recycled level indices NEVER contaminate!
    bool prior = false;
    const auto ckpt = select_cg_fills(ctx, order, all_fills, prior);
    if (prior) lv_end = {};
    std::int64_t order_rows = 0, order_qty = 0;
    std::map<std::string, std::pair<std::int64_t, std::int64_t>> sell_totals, buy_totals;
    for (const auto& f : all_fills) {
        if (!f.delta_qty.is_positive()) continue;
        if (f.action == "BUY") {
            auto& bt = buy_totals[f.order_id];
            ++bt.first; bt.second += f.delta_qty.count();
            if (f.order_id == order.id) { ++order_rows; order_qty += f.delta_qty.count(); }
        } else if (f.action == "SELL") {
            auto& st = sell_totals[f.order_id];
            ++st.first; st.second += f.delta_qty.count();
        }
    }
    if (order_rows == 0 || order_qty <= 0) {
        if (!lv_end.is_positive()) {
            out.held_cost_diff = out.held_gross_diff = out.held_fee_diff = Money{};
            out.realized_pnl_diff = r2(-cost_diff);
        }
        return out;
    }
    const CgFillAllocMap self_fills = resolved_fills.empty() ? load_cg_init_fill_allocs(ctx, order.id) : resolved_fills;
    std::map<std::string, std::map<std::int64_t, std::int64_t>> sell_allocs, init_allocs;
    std::map<std::string, CgFillAllocMap> sell_fill_allocs, init_fill_allocs;
    for (const auto& [oid, _] : sell_totals) {
        sell_allocs.emplace(oid, load_cg_sell_alloc(ctx, oid));
        sell_fill_allocs.emplace(oid, load_cg_sell_fill_allocs(ctx, oid));
    }
    for (const auto& [oid, _] : buy_totals) {
        if (oid != order.id) {
            init_allocs.emplace(oid, load_cg_init_alloc(ctx, oid));
            init_fill_allocs.emplace(oid, load_cg_init_fill_allocs(ctx, oid));
        }
    }
    auto sell_lv_qty = [&](const storage::LedgerDb::OwnerFillChronRow& f,
                           std::map<std::string, std::pair<std::int64_t, std::int64_t>>& prog) -> std::int64_t {
        if (const auto sfit = sell_fill_allocs.find(f.order_id); sfit != sell_fill_allocs.end()) {
            if (const auto cit = sfit->second.find(f.cum_filled_qty.count()); cit != sfit->second.end()) {
                const auto lit = cit->second.find(lv_idx);
                return lit != cit->second.end() ? lit->second : 0;
            }
        }
        const auto ait = sell_allocs.find(f.order_id);
        if (ait != sell_allocs.end() && !ait->second.empty()) {
            const auto lit = ait->second.find(lv_idx);
            const std::int64_t total_lv = lit != ait->second.end() ? lit->second : 0;
            if (total_lv <= 0) return 0;
            const auto [tot_rows, tot_q] = sell_totals[f.order_id];
            auto& pr = prog[f.order_id];
            ++pr.first;
            const std::int64_t part = (pr.first == tot_rows || tot_q <= 0)
                                          ? (total_lv - pr.second)
                                          : ((total_lv * f.delta_qty.count()) / tot_q);
            pr.second += part;
            return part;
        }
        return (f.leg_index && *f.leg_index == lv_idx) ? f.delta_qty.count() : 0;
    };
    auto other_buy_lv = [&](const storage::LedgerDb::OwnerFillChronRow& f,
                            std::map<std::string, std::pair<std::int64_t, std::int64_t>>& prog,
                            Money& out_g, Money& out_f) -> std::int64_t {
        out_g = Money{}; out_f = Money{};
        if (f.leg_index && *f.leg_index == lv_idx) {
            out_g = f.notional_usd; out_f = f.fee_usd;
            return f.delta_qty.count();
        }
        if (const auto bfit = init_fill_allocs.find(f.order_id); bfit != init_fill_allocs.end()) {
            if (const auto cit = bfit->second.find(f.cum_filled_qty.count()); cit != bfit->second.end()) {
                std::int64_t tot = 0, prev_h = 0, sh = 0;
                for (const auto& [k, q] : cit->second) {
                    if (k > lv_idx) prev_h += q;
                    if (k == lv_idx) sh = q;
                    tot += q;
                }
                if (sh > 0 && tot > 0) {
                    out_g = slice_desc_amt(f.notional_usd, prev_h, sh, tot);
                    out_f = slice_desc_amt(f.fee_usd, prev_h, sh, tot);
                }
                return sh;
            }
        }
        const auto ait = init_allocs.find(f.order_id);
        if (ait != init_allocs.end() && !ait->second.empty()) {
            const auto lit = ait->second.find(lv_idx);
            const std::int64_t total_lv = lit != ait->second.end() ? lit->second : 0;
            if (total_lv <= 0) return 0;
            const auto [tot_rows, tot_q] = buy_totals[f.order_id];
            auto& pr = prog[f.order_id];
            ++pr.first;
            const std::int64_t part = (pr.first == tot_rows || tot_q <= 0)
                                          ? (total_lv - pr.second)
                                          : ((total_lv * f.delta_qty.count()) / tot_q);
            pr.second += part;
            if (part > 0 && f.delta_qty.is_positive()) {
                out_g = mul_frac_2dp(f.notional_usd, part, f.delta_qty.count());
                out_f = mul_frac_2dp(f.fee_usd, part, f.delta_qty.count());
            }
            return part;
        }
        return 0;
    };
    std::int64_t net_fills = alloc_sh;
    {
        std::map<std::string, std::pair<std::int64_t, std::int64_t>> sp, bp;
        for (const auto& f : all_fills) {
            if (f.order_id == order.id || !f.delta_qty.is_positive()) continue;
            Money dg, df;
            if (f.action == "BUY") net_fills += other_buy_lv(f, bp, dg, df);
            else if (f.action == "SELL") net_fills -= sell_lv_qty(f, sp);
        }
    }
    std::int64_t init_held = std::max<std::int64_t>(0, lv_end.count() - net_fills);
    Money start_g, start_f;
    bool has_start_basis = (init_held == 0);
    if (ckpt) {
        const auto lit = ckpt->levels.find(lv_idx);
        init_held = lit != ckpt->levels.end() ? lit->second.shares : 0;
        start_g = lit != ckpt->levels.end() ? lit->second.basis : Money{};
        start_f = lit != ckpt->levels.end() ? lit->second.fee : Money{};
        has_start_basis = true;
    }
    // R10-11: dual exact old/new replay eliminates HalfEven 1-cent partial-sell rounding drift!
    bool use_dual = has_start_basis && !per_fill_amounts.empty();
    if (use_dual) {
        for (const auto& f : all_fills) {
            if (f.order_id == order.id && f.action == "BUY" && f.delta_qty.is_positive()) {
                if (self_fills.find(f.cum_filled_qty.count()) == self_fills.end() ||
                    per_fill_amounts.find(f.fill_id) == per_fill_amounts.end()) {
                    use_dual = false;
                    break;
                }
            }
        }
    }
    std::int64_t held = init_held;
    Money rem_c, rem_g, rem_f, sold_c, inj_c, inj_g, inj_f;
    Money old_rem_g = start_g, new_rem_g = start_g, old_rem_f = start_f, new_rem_f = start_f;
    std::int64_t seen = 0, inj_sh = 0;
    std::map<std::string, std::size_t> sell_idx;
    std::map<std::string, std::pair<std::int64_t, std::int64_t>> s_prog, b_prog;
    for (const auto& f : all_fills) {
        if (f.order_id == order.id && f.action == "BUY" && f.delta_qty.is_positive()) {
            ++seen;
            const auto sfit = self_fills.find(f.cum_filled_qty.count());
            const auto fait = per_fill_amounts.find(f.fill_id);
            std::int64_t part_sh = 0;
            Money pc, pg, pf;
            if (sfit != self_fills.end() && !sfit->second.empty()) {
                std::int64_t fill_alloc_tot = 0, prev_higher_q = 0;
                for (const auto& [k, q] : sfit->second) {
                    if (k > lv_idx) prev_higher_q += q;
                    fill_alloc_tot += q;
                }
                const auto lit = sfit->second.find(lv_idx);
                part_sh = lit != sfit->second.end() ? lit->second : 0;
                if (part_sh > 0 && fill_alloc_tot > 0) {
                    if (fait != per_fill_amounts.end()) {
                        const auto& fa = fait->second;
                        const Money og = slice_desc_amt(fa.old_gross, prev_higher_q, part_sh, fill_alloc_tot);
                        const Money ng = slice_desc_amt(fa.new_gross, prev_higher_q, part_sh, fill_alloc_tot);
                        const Money of = slice_desc_amt(fa.old_fee, prev_higher_q, part_sh, fill_alloc_tot);
                        const Money nf = slice_desc_amt(fa.new_fee, prev_higher_q, part_sh, fill_alloc_tot);
                        old_rem_g = r2(old_rem_g + og); new_rem_g = r2(new_rem_g + ng);
                        old_rem_f = r2(old_rem_f + of); new_rem_f = r2(new_rem_f + nf);
                        pg = r2(ng - og); pf = r2(nf - of); pc = r2(pg + pf);
                    } else {
                        const std::int64_t nxt = inj_sh + part_sh, den = std::max<std::int64_t>(alloc_sh, 1);
                        const Money tg = (nxt >= alloc_sh) ? gross_diff : mul_frac_2dp(gross_diff, nxt, den);
                        const Money tf = (nxt >= alloc_sh) ? fee_diff : mul_frac_2dp(fee_diff, nxt, den);
                        pg = r2(tg - inj_g); pf = r2(tf - inj_f); pc = r2(pg + pf);
                    }
                }
            } else {
                part_sh = seen == order_rows ? (alloc_sh - inj_sh) : ((alloc_sh * f.delta_qty.count()) / order_qty);
                pg = seen == order_rows ? r2(gross_diff - inj_g) : mul_frac_2dp(gross_diff, f.delta_qty.count(), order_qty);
                pf = seen == order_rows ? r2(fee_diff - inj_f) : mul_frac_2dp(fee_diff, f.delta_qty.count(), order_qty);
                pc = r2(pg + pf);
            }
            inj_sh += part_sh;
            inj_c = r2(inj_c + pc); inj_g = r2(inj_g + pg); inj_f = r2(inj_f + pf);
            rem_c = r2(rem_c + pc); rem_g = r2(rem_g + pg); rem_f = r2(rem_f + pf);
            held += part_sh;
        } else if (f.action == "BUY" && f.delta_qty.is_positive()) {
            Money og, of;
            const std::int64_t osh = other_buy_lv(f, b_prog, og, of);
            if (osh > 0) {
                old_rem_g = r2(old_rem_g + og); new_rem_g = r2(new_rem_g + og);
                old_rem_f = r2(old_rem_f + of); new_rem_f = r2(new_rem_f + of);
                held += osh;
            }
        } else if (f.action == "SELL" && f.delta_qty.is_positive()) {
            const std::int64_t lv_sold_req = sell_lv_qty(f, s_prog);
            if (lv_sold_req <= 0) continue;
            const std::int64_t sold = std::min(lv_sold_req, held);
            if (sold > 0 && held > 0) {
                Money oc;
                if (use_dual) {
                    const Money old_og = (sold == held) ? old_rem_g : mul_frac_2dp(old_rem_g, sold, held);
                    const Money new_og = (sold == held) ? new_rem_g : mul_frac_2dp(new_rem_g, sold, held);
                    const Money old_of = (sold == held) ? old_rem_f : mul_frac_2dp(old_rem_f, sold, held);
                    const Money new_of = (sold == held) ? new_rem_f : mul_frac_2dp(new_rem_f, sold, held);
                    old_rem_g = r2(old_rem_g - old_og); new_rem_g = r2(new_rem_g - new_og);
                    old_rem_f = r2(old_rem_f - old_of); new_rem_f = r2(new_rem_f - new_of);
                    oc = r2(r2(new_og + new_of) - r2(old_og + old_of));
                } else if (!rem_c.is_zero() || !rem_g.is_zero() || !rem_f.is_zero()) {
                    const Money og = (sold == held) ? rem_g : mul_frac_2dp(rem_g, sold, held);
                    const Money of = (sold == held) ? rem_f : mul_frac_2dp(rem_f, sold, held);
                    oc = r2(og + of);
                    rem_c = r2(rem_c - oc); rem_g = r2(rem_g - og); rem_f = r2(rem_f - of);
                }
                sold_c = r2(sold_c + oc);
                if (!oc.is_zero() && !f.order_id.empty()) {
                    const auto sit = sell_idx.find(f.order_id);
                    if (sit == sell_idx.end()) {
                        sell_idx.emplace(f.order_id, out.sell_order_deltas.size());
                        out.sell_order_deltas.emplace_back(f.order_id, r2(-oc));
                    } else {
                        out.sell_order_deltas[sit->second].second = r2(out.sell_order_deltas[sit->second].second - oc);
                    }
                }
            }
            held -= sold;
        }
    }
    if (use_dual) {
        out.held_gross_diff = r2(new_rem_g - old_rem_g); out.held_fee_diff = r2(new_rem_f - old_rem_f);
        out.held_cost_diff = r2(out.held_gross_diff + out.held_fee_diff);
    } else { out.held_cost_diff = rem_c; out.held_gross_diff = rem_g; out.held_fee_diff = rem_f; }
    out.realized_pnl_diff = r2(-sold_c); out.replayed = true;
    if (prior && (!out.held_fee_diff.is_zero() || !out.held_gross_diff.is_zero()))
        throw UnreconstructiblePriceCorrRollback{};
    return out;
}

}  // namespace gt::engine
