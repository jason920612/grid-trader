#include "storage/execution_order.hpp"
#include "storage/codec_common.hpp"
#include "engine/sync_slices.hpp"

#include "core/civil_time.hpp"
#include "engine/downstream_snapshot.hpp"
#include "engine/order_cancel.hpp"
#include "engine/owner_replay.hpp"
#include "engine/working_evidence.hpp"
#include "engine/tentative_price.hpp"

#include <algorithm>
#include <cstddef>
#include <set>
#include <string_view>
#include <utility>

namespace gt::engine {
namespace {
using Update = broker::BrokerTradeStatus;
using Deal = broker::BrokerDeal;

struct Advance {
    const Update* report;
    std::string id;
    Shares booked;
    std::vector<Deal> deals;
    std::size_t first{};
    Shares overlap{};
    // Proof from the complete report, shared by every slice cut from it.
    bool corroborated{false};
    bool terminal_confirmed{false};
};

struct Slice {
    const Advance* advance;
    std::size_t index;
    Shares previous;
    const Deal& deal() const { return advance->deals[index]; }
    Shares delta() const { return index == advance->first ? deal().qty - advance->overlap : deal().qty; }
};

// Some legacy feeds supply only a time-of-day or a sequence offset.
// These can sort deals within an order but cannot identify a UTC trading date.
bool dated(const Deal& d) {
    return d.ts_utc_ms && *d.ts_utc_ms >= core::kMsPerDay;
}

bool reconstruct(Advance& a, bool tentative_prefix = false) {
    const auto& u = *a.report;
    if (u.deals.empty() || u.price_is_tentative || u.avg_price_is_fallback || u.deal_conflict || u.deal_data_anomaly || u.unpriced_deals_present ||
        (u.deals_qty.is_positive() && u.deals_qty != u.filled_qty) ||
        (!u.priced_filled_qty.is_zero() && u.priced_filled_qty != Ratio::from_units(u.filled_qty.count())) ||
        u.has_fractional_fill || (u.exact_filled_qty && *u.exact_filled_qty != Ratio::from_units(u.filled_qty.count())))
        return false;
    for (const auto& d : u.deals) {
        if (!dated(d) || !d.exact_price.is_positive() || !d.qty.is_positive() ||
            (!d.exact_qty.is_zero() && d.exact_qty != Ratio::from_units(d.qty.count()))) return false;
    }
    a.deals = u.deals;
    storage::sort_deals(a.deals);
    Shares total;
    for (const auto& d : a.deals) {
        if (d.qty > u.filled_qty - total) return false;
        if (total + d.qty <= a.booked) ++a.first;
        else if (total < a.booked) {
            // A consolidated deal may refine a provisional boundary only.
            // An already confirmed execution needs its own matching prefix.
            if (!tentative_prefix) return false;
            a.overlap = a.booked - total;
        }
        total = total + d.qty;
    }
    if (total != u.filled_qty) return false;
    const auto cost = prefix_deals_cost(a.deals, total);
    return cost && (!u.exact_avg_fill_price || cost->exact_avg == u.exact_avg_fill_price) &&
           (!u.exact_cum_gross || cost->exact_gross == u.exact_cum_gross) &&
           (!u.exact_cum_value || cost->exact_cum == u.exact_cum_value);
}

Update prefix_report(const Slice& slice) {
    const auto& a = *slice.advance;
    Update sub = *a.report;
    sub.deals.assign(a.deals.begin(), a.deals.begin() + static_cast<std::ptrdiff_t>(slice.index + 1));
    sub.filled_qty = sub.deals_qty = slice.previous + slice.delta();
    sub.exact_filled_qty = sub.priced_filled_qty = Ratio::from_units(sub.filled_qty.count());
    const auto cost = prefix_deals_cost(sub.deals, sub.filled_qty).value();
    sub.exact_cum_gross = cost.exact_gross;
    sub.exact_cum_value = cost.exact_cum;
    sub.exact_avg_fill_price = cost.exact_avg;
    sub.avg_fill_price = Px::from_raw(core::div_round_or_throw(
        cost.exact_avg.raw(), Ratio::kScale / Px::kScale, core::Round::HalfEven));
    sub.price_is_tentative = sub.avg_price_is_fallback = false;
    if (slice.index + 1 < a.deals.size()) {
        sub.status = broker::TradeStatus::PartiallyFilled;
        sub.unverified_cancel = sub.unproven_working = false;
        sub.price_corroborated = a.corroborated;
        sub.status_detail.clear();
        sub.message.clear();
        sub.raw_avg_fill_price.reset();
        sub.sdk_deal_avg.reset();
        sub.deal_min_price.reset();
        sub.deal_max_price.reset();
    }
    return sub;
}

std::optional<storage::OrderRecord> advancing_order(EngineContext& ctx, const Update& u) {
    if (!u.filled_qty.is_positive() || u.identity_conflict || u.deal_conflict ||
        u.price_conflict || u.cancel_evidence_conflict || u.deal_data_anomaly) return {};
    auto match = match_broker_order(ctx, u);
    if (!match.order || match.ambiguous || match.date_contradiction) return {};
    const auto& o = *match.order;
    if (u.filled_qty <= o.filled_quantity || u.filled_qty > o.quantity ||
        !broker_order_fields_match(o, u, ctx.profile().tw()) ||
        (!ctx.profile().paper && !broker_trade_affirmatively_owns_order(ctx, o, u)) ||
        !booked_fills_match(o, ctx.db().list_order_fills(o.id)) || !valid_execution_evidence(ctx, o, u) ||
        Ratio::from_units(u.filled_qty.count()) < cancel_fill_floor(ctx, o)) return {};
    return std::move(match.order);
}

// True when the complete report settles the price or cancellation dispute locking this order.
// advancing_order() and reconstruct() have already rejected conflicting or tentative evidence.
bool settles_locks(EngineContext& ctx, const storage::OrderRecord& o, const Update& u) {
    return !u.unverified_cancel && !u.unproven_working && !o.last_fractional_qty && !o.manual_fill_reversed &&
           (broker::is_terminal(u.status) || is_affirmatively_working_trade(u)) &&
           (ctx.profile().paper || broker_trade_affirmatively_owns_order(ctx, o, u, true)) &&
           proven_fill_price(u, o.pricing_requires_deals);
}

std::optional<Advance> timed_advance(EngineContext& ctx, const storage::OrderRecord& o, const Update& u) {
    Advance a{&u, o.id, o.filled_quantity, {}};
    if (!reconstruct(a, o.tentative_fill_price)) return std::nullopt;
    const bool settled = settles_locks(ctx, o, u);
    a.corroborated = settled && u.price_corroborated;
    a.terminal_confirmed = settled && broker::is_terminal(u.status);
    return a;
}

// Gross a cumulative report adds to the booked amount, rounded like the settlement itself.
Money batch_delta_gross(const storage::OrderRecord& o, const Update& u) {
    const Px avg = u.avg_fill_price.value_or(o.fill_price.value_or(o.limit_price));
    const auto direct = exact_direct_gross(u, u.filled_qty);
    // A fallback price applies to the new shares only. It is not a cumulative average.
    if (!direct && (!u.avg_fill_price || u.avg_price_is_fallback)) return r2(notional_4dp(avg, u.filled_qty - o.filled_quantity));
    const Money total = direct.value_or(r2(exact_cum_value(u, avg, u.filled_qty, true)));
    return o.filled_quantity.is_positive() ? max_money(r2(total - o.notional_usd), Money{}) : total;
}
}  // namespace

bool all_dated(const std::vector<Deal>& deals) {
    return !deals.empty() && std::all_of(deals.begin(), deals.end(), dated);
}

// A final deal vector can arrive without a separate aggregate from the
// adapter. Only certify whole-share reports with a complete, consistent clock.
bool complete_timed_confirmation(Update& u) {
    if (u.price_is_tentative || u.avg_price_is_fallback || u.has_fractional_fill ||
        u.deal_conflict || u.deal_data_anomaly || u.unpriced_deals_present || u.price_conflict ||
        u.cancel_evidence_conflict || !all_dated(u.deals)) return true;
    for (const auto& d : u.deals)
        if (!d.exact_qty.is_zero() && d.exact_qty.raw() % Ratio::kScale) return true;
    Advance a{&u, {}, {}, {}};
    if (!reconstruct(a)) return false;
    auto complete = prefix_report({&a, a.deals.size() - 1, u.filled_qty - a.deals.back().qty});
    if (u.avg_fill_price) complete.avg_fill_price = u.avg_fill_price;
    if (!proven_fill_price(complete, true)) return false;
    u = std::move(complete);
    return true;
}

static std::optional<EngineEvent> settle_slice(EngineContext& ctx, const Slice& slice, std::optional<Money> fee = {},
                                               const CaptureDeltas* target = nullptr) {
    CaptureDeltas capture;
    if (target) {
        capture.target_order_id = target->target_order_id;
        capture.pre_fetched_quote_px = target->pre_fetched_quote_px;
    }
    capture.fill_created_at_override = core::format_iso_utc(*slice.deal().ts_utc_ms);
    if (!slice.deal().seq.empty()) capture.fill_deal_seq_override = slice.deal().seq;
    capture.sync_report_qty = slice.advance->report->filled_qty;
    capture.terminal_confirmed = slice.advance->terminal_confirmed;
    auto report = prefix_report(slice);
    return process_single_order_update(ctx, report, fee, &capture);
}

bool apply_timed_update(EngineContext& ctx, const Update& u, std::optional<Money> fee, std::optional<EngineEvent>& result,
                        const CaptureDeltas* target) {
    const auto o = advancing_order(ctx, u);
    if (!o || (target && target->target_order_id != o->id)) return false;
    const auto advance = timed_advance(ctx, *o, u);
    if (!advance) return false;
    const Advance& a = *advance;
    Shares previous = a.booked;
    for (std::size_t i = a.first; i < a.deals.size(); ++i) {
        const Slice slice{&a, i, previous};
        const auto next = previous + slice.delta();
        auto cumulative_fee = fee;
        if (fee) cumulative_fee = o->booked_fee_usd + mul_frac_2dp(*fee - o->booked_fee_usd,
            (next - a.booked).count(), (u.filled_qty - a.booked).count());
        result = settle_slice(ctx, slice, cumulative_fee, target);
        previous = next;
        const auto current = ctx.db().get_order_by_id(a.id);
        if (!current || current->filled_quantity != previous) break;
    }
    return true;
}

using Fills = std::vector<storage::OrderFill>;

// Preserve each billing interval and allocate integer shares in the original
// grid direction (bottom-position buys consume high levels first).
void reslice_grid_allocations(EngineContext& ctx, const std::string& id, const Fills& rows, const Fills& pieces,
                              bool initial, std::size_t level_count) {
    const auto expected = initial ? load_cg_init_alloc(ctx, id) : load_cg_sell_alloc(ctx, id);
    const auto by_fill = initial ? load_cg_init_fill_allocs(ctx, id) : load_cg_sell_fill_allocs(ctx, id);
    if (!initial && by_fill.empty() && expected.empty()) return;  // single-level legacy sale
    if ((!by_fill.empty() && by_fill.size() != rows.size()) || (initial && expected.empty() && by_fill.empty()))
        throw UnreconstructiblePriceCorrRollback{};
    auto total = expected;
    Shares cumulative;
    Json split = Json::object();
    std::map<std::int64_t, std::int64_t> assigned;
    std::size_t index = 0;
    for (const auto& row : rows) {
        cumulative = cumulative + row.delta_qty;
        if (cumulative != row.cum_filled_qty) throw UnreconstructiblePriceCorrRollback{};
        const auto slot = by_fill.find(row.cum_filled_qty.count());
        if (!by_fill.empty() && slot == by_fill.end()) throw UnreconstructiblePriceCorrRollback{};
        auto remaining = by_fill.empty() ? total : slot->second;
        while (index < pieces.size() && pieces[index].cum_filled_qty <= row.cum_filled_qty) {
            const auto& piece = pieces[index++];
            auto need = piece.delta_qty.count();
            auto& allocation = split[std::to_string(piece.cum_filled_qty.count())];
            const auto take_level = [&](auto& entry) {
                auto& [level, shares] = entry;
                if (!shares || !need) return;
                if (initial && (level < 0 || static_cast<std::size_t>(level) >= level_count))
                    throw UnreconstructiblePriceCorrRollback{};
                const auto take = std::min(need, shares);
                allocation[std::to_string(level)] = take;
                assigned[level] = core::checked_add(assigned[level], take);
                shares -= take;
                need -= take;
            };
            if (initial) {
                for (auto it = remaining.rbegin(); it != remaining.rend(); ++it) take_level(*it);
            } else {
                for (auto& entry : remaining) take_level(entry);
            }
            if (need || !piece.delta_qty.is_positive()) throw UnreconstructiblePriceCorrRollback{};
        }
        if (!index || pieces[index - 1].cum_filled_qty != cumulative) throw UnreconstructiblePriceCorrRollback{};
        if (by_fill.empty()) total = std::move(remaining);
        else if (std::any_of(remaining.begin(), remaining.end(), [](const auto& x) { return x.second != 0; }))
            throw UnreconstructiblePriceCorrRollback{};
    }
    if (index != pieces.size() || split.size() != index || (!expected.empty() && assigned != expected))
        throw UnreconstructiblePriceCorrRollback{};
    ctx.db().set_kv((initial ? "cg_init_fills:" : "cg_sell_fills:") + id, storage::codec::python_json_dumps(split), ctx.now_iso());
}

void reslice_grid_init_buys(EngineContext& ctx, const std::string& id, const Fills& rows, const Fills& pieces,
                            std::size_t level_count) {
    reslice_grid_allocations(ctx, id, rows, pieces, true, level_count);
}

void reslice_grid_sales(EngineContext& ctx, const std::string& id, const Fills& rows, const Fills& pieces) {
    reslice_grid_allocations(ctx, id, rows, pieces, false, 0);
}

bool timing_changed(const Fills& rows, const std::vector<Deal>& deals) {
    if (rows.empty() || !all_dated(deals)) return false;
    Shares cumulative;
    for (const auto& d : deals) {
        if (!d.qty.is_positive() || (!d.exact_qty.is_zero() && d.exact_qty != Ratio::from_units(d.qty.count())))
            return false;  // Fractional executions require the exact-quantity chunk path.
        cumulative = cumulative + d.qty;
    }
    if (cumulative < rows.back().cum_filled_qty) return false;
    // Only compare the booked prefix. One formal execution can span several
    // provisional bills, or straddle the boundary with the new increment.
    std::size_t index = 0;
    Shares consumed;
    for (const auto& row : rows) {
        const auto& d = deals.at(index);
        consumed = consumed + row.delta_qty;
        if (consumed > d.qty || core::parse_iso8601_utc_ms(row.created_at, core::NaiveTz::Utc) != d.ts_utc_ms ||
            storage::raw_sequence(row.deal_seq) != d.seq) return true;
        if (consumed == d.qty) { ++index; consumed = {}; }
    }
    return false;
}

// The execution clock can be provisional even when the money was exact.
// A matching formal prefix needs no rewrite. Otherwise only the transaction
// persisting the corrected fills may release the chronology guard.
bool needs_fill_time_correction(EngineContext& ctx, const storage::OrderRecord& order, const Update& report) {
    const auto key = "unverified_fill_time:" + order.id;
    if (report.deals.empty() || !ctx.db().get_kv(key)) return false;
    Advance a{&report, order.id, {}, {}};
    if (!reconstruct(a) || report.filled_qty < order.filled_quantity) return false;
    const auto rows = ctx.db().list_order_fills(order.id);
    if (rows.empty() || rows.back().cum_filled_qty != order.filled_quantity) return false;
    if (timing_changed(rows, a.deals)) return true;
    ctx.db().delete_kv(key);
    return false;
}

// Split at both original billing boundaries and actual deal boundaries. Keep
// the provisional economics exactly conserved until the normal price correction
// replaces them. New pieces inherit the rate version of their own source fill.
bool reslice_booked_fills(EngineContext& ctx, storage::OrderRecord& order, Fills& rows,
                          const std::vector<Deal>& input, UsFeeHistory& before) {
    auto deals = input;
    storage::sort_deals(deals);
    if (!timing_changed(rows, deals)) return false;
    if (order.manual_fill_snapshot_json || order.manual_fill_reversed || order.manually_filled ||
        (!order.bot_id && ctx.db().get_kv("manual_transfer_ckpt:" + order.symbol)) ||
        (order.bot_id && ctx.db().get_kv("bot_transfer_ckpt:" + *order.bot_id + ":" +
                                         std::to_string(order.cycle_count.value_or(0)))))
        throw UnreconstructiblePriceCorrRollback{};
    bool closed_sale = false, grid_sale = false;
    std::optional<std::size_t> init_levels;
    if (order.bot_id && order.leg_type != storage::LegType::CustomEtf) {
        const auto bot = ctx.db().get_bot(*order.bot_id);
        if (!bot) throw UnreconstructiblePriceCorrRollback{};
        closed_sale = order.action == core::Action::Sell && order.cycle_count && *order.cycle_count < bot->cycle_count &&
                      bot->strategy_type == storage::StrategyType::WideGrid;
        if (!closed_sale && order.cycle_count != bot->cycle_count)
            throw UnreconstructiblePriceCorrRollback{};
        if (bot->strategy_type == storage::StrategyType::ClassicGrid) {
            grid_sale = order.action == core::Action::Sell;
            if (!grid_sale && order.leg_type == storage::LegType::ManualBot && order.leg_index == -1) {
                if (!bot->classic_grid) throw UnreconstructiblePriceCorrRollback{};
                init_levels = bot->classic_grid->levels.size();
            }
            // Re-insertion assigns new rowids. Never move a pre-edit order
            // across the checkpoint by re-slicing its original fills.
            if (const auto edit = load_cg_edit_checkpoint(ctx, bot->id, order.cycle_count)) {
                const auto prior = ctx.db().list_owner_fills_chronological(order.symbol, order.bot_id, order.cycle_count,
                    storage::LedgerDb::OwnerFillScope::RegularBot);
                for (const auto& f : prior)
                    if (f.order_id == order.id && f.rowid <= edit->cutoff_rowid) throw UnreconstructiblePriceCorrRollback{};
            }
        }
    }
    Fills pieces;
    std::size_t index = 0;
    Shares consumed;
    for (const auto& old : rows) {
        if (old.excess_qty.is_positive() || (order.action == core::Action::Sell && !old.owned_qty))
            throw UnreconstructiblePriceCorrRollback{};
        Shares taken;
        Money assigned_gross, assigned_fee;
        while (taken < old.delta_qty) {
            if (index == deals.size()) throw UnreconstructiblePriceCorrRollback{};
            const auto& d = deals[index];
            if (!dated(d)) throw UnreconstructiblePriceCorrRollback{};
            auto f = old;
            if (taken.is_positive()) f.id = new_id("fill-", 10);
            f.delta_qty = min_shares(old.delta_qty - taken, d.qty - consumed);
            taken = taken + f.delta_qty;
            consumed = consumed + f.delta_qty;
            if (consumed == d.qty) { ++index; consumed = {}; }
            f.cum_filled_qty = old.cum_filled_qty - old.delta_qty + taken;
            if (f.id != old.id && !ctx.profile().tw()) {
                try {
                    const auto rate = booked_us_fee_settings(ctx, old.id, true);
                    if (!rate) throw UnreconstructiblePriceCorrRollback{};
                    save_us_fee_settings(ctx, f, *rate);
                } catch (const EngineError&) { throw UnreconstructiblePriceCorrRollback{}; }
            }
            if (f.owned_qty) f.owned_qty = f.delta_qty;
            f.created_at = core::format_iso_utc(*d.ts_utc_ms);
            f.deal_seq = d.seq.empty() ? std::nullopt : std::optional<std::string>(d.seq);
            const auto gross = mul_frac_2dp(old.notional_usd, taken.count(), old.delta_qty.count());
            const auto fee = mul_frac_2dp(old.fee_usd, taken.count(), old.delta_qty.count());
            f.notional_usd = gross - assigned_gross;
            f.fee_usd = fee - assigned_fee;
            assigned_gross = gross;
            assigned_fee = fee;
            pieces.push_back(std::move(f));
        }
    }
    if (!booked_fills_match(order, pieces)) throw UnreconstructiblePriceCorrRollback{};
    if (closed_sale) {
        // Repricing a fully attributed sale changes proceeds only. A timestamp
        // crossing a purchase would instead require reassigning historical basis.
        using Scope = storage::LedgerDb::OwnerFillScope;
        const auto prior = ctx.db().list_owner_fills_chronological(order.symbol, order.bot_id, order.cycle_count, Scope::RegularBot);
        for (const auto& buy : prior) {
            if (buy.action != "BUY") continue;
            const auto sold_before = [&](const Fills& fills) {
                Shares qty;
                for (const auto& f : fills)
                    if (storage::execution_key(f) < storage::execution_key(buy)) qty = qty + f.delta_qty;
                return qty;
            };
            if (sold_before(rows) != sold_before(pieces)) throw UnreconstructiblePriceCorrRollback{};
        }
        const auto next = ctx.db().list_owner_fills_chronological(order.symbol, order.bot_id, *order.cycle_count + 1, Scope::RegularBot);
        if (!next.empty() && storage::execution_key(pieces.back()) >= storage::execution_key(next.front()))
            throw UnreconstructiblePriceCorrRollback{};
    } else if (order.bot_id && order.action == core::Action::Buy && order.cycle_count && *order.cycle_count > 1 &&
               order.leg_type != storage::LegType::CustomEtf && order.leg_type != storage::LegType::Spot) {
        const auto previous = ctx.db().list_owner_fills_chronological(order.symbol, order.bot_id, *order.cycle_count - 1,
                                                                     storage::LedgerDb::OwnerFillScope::RegularBot);
        const auto closing = std::find_if(previous.rbegin(), previous.rend(), [](const auto& f) { return f.action == "SELL"; });
        if (closing != previous.rend() && storage::execution_key(pieces.front()) <= storage::execution_key(*closing))
            throw UnreconstructiblePriceCorrRollback{};
    }
    if (grid_sale) reslice_grid_sales(ctx, order.id, rows, pieces);
    if (init_levels) reslice_grid_init_buys(ctx, order.id, rows, pieces, *init_levels);
    before.merge(us_fee_history(ctx, pieces));
    if (ctx.db().delete_order_fills_above(order.id, Shares{}) != static_cast<std::int64_t>(rows.size()))
        throw UnreconstructiblePriceCorrRollback{};
    for (const auto& f : pieces)
        if (!ctx.db().record_order_fill(f)) throw UnreconstructiblePriceCorrRollback{};
    ctx.db().delete_kv("unverified_fill_time:" + order.id);
    if (closed_sale && rows.back().id != pieces.back().id) {
        const auto key = "cycle_close:" + *order.bot_id;
        if (const auto raw = ctx.db().get_kv(key)) {
            auto close = Json::parse(*raw, nullptr, false);
            if (close.is_object() && close.value("fill", std::string{}) == rows.back().id) {
                close["fill"] = pieces.back().id;
                ctx.db().set_kv(key, close.dump(), ctx.now_iso());
            }
        }
    }
    rows = std::move(pieces);
    if (!closed_sale && order.bot_id && order.leg_type != storage::LegType::Spot) replay_owner(ctx, order, {});
    return true;
}

bool apply_sync_batch(EngineContext& ctx, const std::vector<const Update*>& reports,
                      std::vector<EngineEvent>& events) {
    bool clean = true;
    const auto failed = [&](const Update& u, const std::exception& e) {
        clean = false;
        log_event(core::LogLevel::Error, "order_settle_failed", {{"broker_order_id", u.broker_order_id}, {"error", std::string(e.what())}});
    };
    std::vector<Advance> ordered;
    std::vector<std::pair<const Update*, std::string>> ordinary;
    std::set<std::string> undated;  // advancing orders without a usable execution clock
    Money undated_gross;
    for (const auto* u : reports) {
        try {
            const auto o = advancing_order(ctx, *u);
            if (!o) {
                ordinary.emplace_back(u, "");
            } else if (auto a = timed_advance(ctx, *o, *u)) {
                ordered.push_back(std::move(*a));
            } else {
                ordinary.emplace_back(u, o->id);
                if (undated.insert(o->id).second) undated_gross += batch_delta_gross(*o, *u);
            }
        } catch (const std::exception& e) { failed(*u, e); }
    }
    std::vector<Slice> slices;
    for (const auto& a : ordered) {
        Shares previous = a.booked;
        for (std::size_t i = a.first; i < a.deals.size(); ++i) {
            slices.push_back({&a, i, previous});
            previous = previous + slices.back().delta();
        }
    }
    std::stable_sort(slices.begin(), slices.end(), [](const Slice& x, const Slice& y) {
        return storage::deal_key(x.deal(), x.advance->id) < storage::deal_key(y.deal(), y.advance->id);
    });
    for (const auto& slice : slices) {
        const auto& a = *slice.advance;
        try {
            // Do not let a failed prefix turn the next cumulative report into a combined fill.
            const auto current = ctx.db().get_order_by_id(a.id);
            if (!current || current->filled_quantity != slice.previous) continue;
            if (auto ev = settle_slice(ctx, slice)) events.push_back(*ev);
        } catch (const std::exception& e) { failed(*a.report, e); }
    }
    // Undated US fills from one poll have no provable order. If together they cross the monthly promo
    // quota, bill each at the overflow tier until its deal timestamps arrive and re-slice the month.
    bool bill_overflow = false;
    if (undated.size() >= 2 && !ctx.profile().tw() && !ctx.profile().paper) {
        const Money cap = ctx.settings().monthly_fee_cap_usd, used = ctx.monthly_volume();
        bill_overflow = used < cap && used + undated_gross > cap;
    }
    for (const auto& [u, id] : ordinary) {
        try {
            CaptureDeltas guard;
            guard.bill_overflow_fee = bill_overflow && !id.empty();
            if (auto ev = process_single_order_update(ctx, *u, {}, guard.bill_overflow_fee ? &guard : nullptr))
                events.push_back(*ev);
        } catch (const std::exception& e) { failed(*u, e); }
    }
    return clean;
}

}  // namespace gt::engine
