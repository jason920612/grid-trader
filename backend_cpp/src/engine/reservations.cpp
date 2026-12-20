// GridTrader route C - M4-A reservation ledger (see reservations.hpp).
#include "engine/reservations.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/bot_legs.hpp"
#include "engine/cash_gate.hpp"
#include "engine/classic_grid.hpp"
#include "engine/close_out.hpp"
#include "engine/etf/etf_bot_plan.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_gateway.hpp"
#include "engine/t1_lock.hpp"
#include "engine/tw_settlement_fills.hpp"
#include "engine/us_fee_timeline.hpp"
#include "market/lot.hpp"

#include <algorithm>
#include <limits>

namespace gt::engine {
namespace {

using core::OrderStatus;
using storage::LegType;

bool in(OrderStatus s, std::initializer_list<OrderStatus> set) {
    return std::find(set.begin(), set.end(), s) != set.end();
}

Px px_with_pct_2dp(Px p, Ratio pct) {
    constexpr std::int64_t k100 = 100 * Ratio::kScale;
    const std::int64_t cents = core::mul_div_or_throw(p.raw(), core::checked_add(k100, pct.raw()), core::checked_mul(k100, 100),
                                                      core::Round::HalfEven);
    return Px::from_raw(core::checked_mul(cents, 100));
}

std::vector<storage::QueuedCompensationOrder> active_comps(EngineContext& ctx, std::initializer_list<const char*> statuses) {
    std::vector<storage::QueuedCompensationOrder> out;
    for (const char* st : statuses) {
        // P1-23: fail-closed when any active (queued/processing/resting_limit) compensation row is corrupt so
        // buy cash & sell share reservations NEVER silently drop to zero!
        auto safe = ctx.db().list_compensation_orders_safe(std::string(st));
        if (!safe.corrupt.empty()) {
            throw storage::codec::CodecError("corrupt active compensation_queue row (" + safe.corrupt.front().id + "): " +
                                             safe.corrupt.front().error);
        }
        out.insert(out.end(), std::make_move_iterator(safe.valid.begin()), std::make_move_iterator(safe.valid.end()));
    }
    return out;
}

std::int64_t start_of_tw_day_ms(EngineContext& ctx) {
    const auto local = core::to_taipei(ctx.now_ms()).local;
    return core::from_taipei(core::CivilDateTime{local.date, core::CivilTime{}});
}

// The bot's reserved SELL shares: `today` (orders + in-flight tiers without an order + today/processing comps),
// `future` (TW queued SELL comps with target_et_date > today, consuming T+0-locked shares first), `total` (today+future),
// `orders` (its reserved SELL orders) and - M5-Fix P1-B - `stale` (its prior-day vanished Tier-3 exit rows, part of today/orders).
struct BotSellReserve {
    Shares total;
    Shares today;
    Shares future;
    Shares orders;
    Shares stale;
};

BotSellReserve bot_sell_reserve(EngineContext& ctx, const std::string& bot_id, const std::string& exclude_order_id,
                                const std::string& exclude_comp_id, bool track_stale) {
    BotSellReserve r;
    const bool tw = ctx.market() == core::Market::TW;
    const std::string today_str = tw ? tw_today(ctx) : std::string();
    std::set<std::string> tracked;
    std::set<std::int64_t> tiers_with_orders;
    for (const auto& o : ctx.db().list_reserved_orders(/*include_unbooked=*/true)) {
        if (!o.broker_order_id.empty()) tracked.insert(o.broker_order_id);
        tracked.insert(o.id);
        const bool mine = o.bot_id.value_or("") == bot_id && o.action == core::Action::Sell;
        if (mine && o.leg_type == LegType::TpTier) tiers_with_orders.insert(o.leg_index);
        if (o.id == exclude_order_id || !mine) continue;
        r.orders = r.orders + reserved_quantity(ctx, o);
        if (track_stale && stale_exit_review_row(ctx, o)) r.stale = r.stale + remaining(o);
    }
    r.today = r.orders;
    if (const auto bot = ctx.db().get_bot(bot_id)) {
        for (const auto& t : bot->tp_tiers) {
            const auto st = t.status;
            if (st != core::TierStatus::Staged && st != core::TierStatus::Submitted && st != core::TierStatus::CancelPending &&
                st != core::TierStatus::Unknown) {
                continue;
            }
            if (t.staged_order_id && tracked.count(*t.staged_order_id) != 0) continue;
            if (tiers_with_orders.count(t.tier) != 0) continue;  // red-team P2-5: never counted twice
            r.today = r.today + max_shares(t.planned_shares - t.filled_shares, Shares{});
        }
    }
    for (const auto& c : active_comps(ctx, {"queued", "resting_limit", "processing"})) {
        if (!exclude_comp_id.empty() && c.id == exclude_comp_id) continue;
        if (c.source == storage::CompSource::Bot && c.bot_id.value_or("") == bot_id && c.action == core::Action::Sell) {
            const Shares q = max_shares(c.quantity, Shares{});
            const bool is_future_tw = tw && c.status == core::CompStatus::Queued && c.target_et_date &&
                                      c.target_et_date->size() >= 10 && c.target_et_date->substr(0, 10) > today_str;
            if (is_future_tw) r.future = r.future + q;
            else r.today = r.today + q;
        }
    }
    r.total = r.today + r.future;
    return r;
}

// M5-Fix P1-B: every OTHER local holder of `sym` (bots, ETF-bot constituent rows, the manual position, custom-ETF
// constituents - reconcile.cpp's book); nullopt when any of those tables has an unreadable row (unknown holdings).
std::optional<Shares> others_held(EngineContext& ctx, const std::string& bot_id, const std::string& sym) {
    Shares n;
    const auto add = [&](const std::string& s, Shares q) {
        if (q.is_positive() && core::text::ascii_upper(s) == sym) n = n + q;
    };
    const auto bots = ctx.db().list_bots_safe();
    const auto manual = ctx.db().list_manual_positions_safe();
    const auto etfs = ctx.db().list_custom_etfs_safe();
    if (!bots.corrupt.empty() || !manual.corrupt.empty() || !etfs.corrupt.empty()) return std::nullopt;
    for (const auto& b : bots.valid) {
        if (b.id == bot_id) continue;
        if (!b.custom_etf_id) {
            add(b.symbol, b.total_shares);
            continue;
        }
        for (const auto& c : b.etf_constituents) add(c.symbol, c.shares);
    }
    for (const auto& mp : manual.valid) add(mp.symbol, mp.shares);
    for (const auto& etf : etfs.valid) {
        for (const auto& c : etf.constituents) add(c.symbol, c.shares);
    }
    return n;
}

// M5-Fix P1-B: what the broker's yd verifiably leaves for THIS bot today:
//   yd - today's SELL fills of the symbol (every owner) - the bot's live reserved SELL orders
//      - what every other local holder still holds from before today (its shares - its buys today).
// A vanished sell that DID fill overnight is already missing from yd (never sold twice), and another holder's
// yesterday shares are never sold for this bot.  nullopt = cannot verify (no yd for the symbol from 08:00 Taipei, the
// pure odd-lot yd truncation pattern, an unreadable holder row): the stale rows then keep reserving (fail closed).
std::optional<Shares> stale_exit_cap(EngineContext& ctx, const storage::BotConfig& bot, Shares live_orders, Shares bot_t0, Shares free_live) {
    if (ctx.market() != core::Market::TW) return std::nullopt;
    const std::string sym = core::text::ascii_upper(bot.symbol);
    const auto others = others_held(ctx, bot.id, sym);
    if (!others) return std::nullopt;
    const Shares others_t0 = max_shares(t0_locked(ctx, T0Owner{std::nullopt, false, std::nullopt, sym}) - bot_t0, Shares{});
    const Shares others_old = max_shares(*others - others_t0, Shares{});
    Shares fills;
    try {
        for (const auto& f : ctx.db().list_fills_since(core::format_iso_utc(start_of_tw_day_ms(ctx)), std::string("SELL"))) {
            if (core::text::ascii_upper(f.symbol) == sym) fills = fills + f.qty;
        }
    } catch (const std::exception&) {
        return std::nullopt;  // M05: fail closed (keep stale rows reserving) on DB read error
    }
    const auto cap_with = [&](bool force) -> std::optional<Shares> {
        const auto& m = tw_yd_map(ctx, force);
        if (!m) return std::nullopt;
        const auto it = m->find(sym);
        if (it == m->end() || !it->second) return std::nullopt;
        Shares yd = *it->second;
        if (const auto ov = tw_verified_odd_lot_yd_override(ctx, sym, yd)) {
            yd = *ov;
        } else if (!yd.is_positive() && odd_lot_yd_truncation_suspect(ctx, sym, free_live)) {
            return std::nullopt;
        }
        return max_shares(yd - fills - live_orders - others_old, Shares{});
    };
    auto cap = cap_with(false);
    auto& c = ctx.yd();
    const std::int64_t now_m = ctx.mono_ms();
    if (cap && *cap < free_live && (!c.refetch_mono_ms || now_m - *c.refetch_mono_ms >= 60'000)) {
        c.refetch_mono_ms = now_m;  // a cap below our books may be a stale cache: re-verify once (60 s throttle, = t1_cap)
        if (auto refreshed = cap_with(true)) cap = refreshed;  // M05: never erase confirmed low cap on failed refresh
    }
    return cap;
}

}  // namespace

std::string tw_today(EngineContext& ctx) { return core::to_iso(core::to_taipei(ctx.now_ms()).local.date); }

std::optional<Px> buy_reserve_unit_price(EngineContext& ctx, const storage::OrderRecord& o) {
    if (o.limit_price.is_positive()) return o.limit_price;
    Px best;
    // the pre-write notional (gateway: estimate at the reservation price) / quantity; once filled it is the booked gross
    const Shares basis_qty = o.filled_quantity.is_positive() ? o.filled_quantity : o.quantity;
    if (o.notional_usd.is_positive() && basis_qty.is_positive()) {
        best = Px::from_raw(core::div_round_or_throw(o.notional_usd.raw(), basis_qty.count(), core::Round::Ceil));
    }
    if (o.fill_price && o.fill_price->is_positive()) best = core::max_of(best, *o.fill_price);
    Px ref;
    try {
        ref = ctx.market() == core::Market::TW ? tw_mkt_buy_reserve_price(ctx, o.symbol) : Px{};
        if (!ref.is_positive()) ref = ctx.broker().get_quote(o.symbol).price;
    } catch (const std::exception&) { ref = Px{}; }
    best = core::max_of(best, ref);
    if (!best.is_positive()) return std::nullopt;
    return best;
}

namespace {
std::optional<Px> resolve_reserved_unit_price(EngineContext& ctx, const storage::OrderRecord& o, const std::map<std::string, Px>* pre) {
    if (o.limit_price.is_positive() || pre == nullptr) return buy_reserve_unit_price(ctx, o);
    const auto it = pre->find(o.id);
    return (it != pre->end() && it->second.is_positive()) ? std::optional<Px>(it->second) : std::nullopt;
}
}  // namespace

Money tw_remaining_buy_reserve(EngineContext& ctx, const storage::OrderRecord& o, Px price,
                               const storage::AppSettings& s, Money* out_gross) {
    const auto pending = notional_2dp(price, reserved_quantity(ctx, o));
    if (out_gross) *out_gross = pending;
    FeeArgs fa;
    fa.actual_lot = tw_lot_for(o.quantity);
    // Before any execution the gateway stores the entire estimate in notional_usd.
    const Money booked = o.filled_quantity.is_positive() ? o.notional_usd : Money{};
    fa.gross_override = booked + pending;
    const auto full = buy_cash_reserve_net(ctx, o.quantity, price, o.symbol, fa, s);
    return max_money(pending, full - booked - o.booked_fee_usd);
}

Money tw_open_buy_filled_fee_overlap(EngineContext& ctx, const storage::AppSettings& s, const ReservationExclusions& ex) {
    return ctx.profile().tw() ? buy_reservations(ctx, s, ex, true).tw_overlap.all : Money{};
}

BuyReservations buy_reservations(EngineContext& ctx, const storage::AppSettings& s, const ReservationExclusions& ex,
                                 bool read_only, UsBuyBook* us_book, const std::map<std::string, Px>* pre_unit_prices) {
    BuyReservations r;
    std::vector<PendingUsBuy> pending;
    Money running;
    const auto open_orders = ctx.db().list_reserved_orders(/*include_unbooked=*/true);
    const std::int64_t now_m = ctx.mono_ms();
    auto& bal = ctx.balance();
    if (!read_only && !bal.post_snap.empty()) {  // drop stale post-snapshot entries
        std::set<std::string> open_ids;
        for (const auto& o : open_orders) open_ids.insert(o.id);
        std::vector<std::pair<std::string, PostSnapBuy>> kept;
        for (auto& [oid, meta] : bal.post_snap) {
            const bool stale = (!meta.closed_pending_drop && open_ids.count(oid) == 0) ||
                               (meta.closed_pending_drop && now_m - meta.submit_mono_ms >= 60'000);
            if (!stale) kept.emplace_back(oid, meta);
        }
        bal.post_snap = std::move(kept);
    }
    std::set<std::string> post_snap_ids;
    for (const auto& [oid, meta] : bal.post_snap) {
        if (!meta.closed_pending_drop) post_snap_ids.insert(oid);
    }
    std::set<std::string> tracked;
    for (const auto& o : open_orders) {
        if (!o.broker_order_id.empty()) tracked.insert(o.broker_order_id);
        tracked.insert(o.id);
        if (!ex.order_id.empty() && (o.id == ex.order_id || o.broker_order_id == ex.order_id)) continue;
        if (o.action != core::Action::Buy) continue;
        const Shares rem = reserved_quantity(ctx, o);
        if (!rem.is_positive()) continue;
        const std::optional<Px> unit = resolve_reserved_unit_price(ctx, o, pre_unit_prices);
        if (!unit) {
            ++r.unpriced_buys;  // P0-1: never reserved at 0 -> the cash gate fails closed
            continue;
        }
        const bool post = post_snap_ids.contains(o.id);
        const bool confirmed = !post && in(o.status, {OrderStatus::Submitted, OrderStatus::PartiallyFilled, OrderStatus::CancelPending});
        const bool unconfirmed = post || core::is_terminal(o.status) ||
            in(o.status, {OrderStatus::PendingSubmit, OrderStatus::Unknown, OrderStatus::NeedsReview});
        if (!ctx.profile().tw()) {
            PendingUsBuy buy{notional_2dp(*unit, rem), unconfirmed, confirmed};
            if (o.filled_quantity.is_positive()) {
                buy.booked = o.notional_usd;
                buy.paid = o.booked_fee_usd;
                buy.promo = booked_us_promo(ctx, o, s.monthly_fee_cap_usd);
            }
            pending.push_back(buy);
            continue;
        }
        Money gross;
        const Money net = tw_remaining_buy_reserve(ctx, o, *unit, s, &gross);
        running += gross;
        r.all += net;
        Money overlap;
        if (ctx.profile().tw() && o.filled_quantity.is_positive()) {
            const auto statutory = tw_settlement_commission(o.quantity, o.notional_usd);
            overlap = max_money(min_money(net, statutory - o.booked_fee_usd), Money{});
            r.tw_overlap.all += overlap;
        }
        if (confirmed) r.broker_open += net;
        if (unconfirmed) {
            r.unconfirmed += net;
            r.tw_overlap.unconfirmed += overlap;
        }
    }
    // V-14: fail closed if any bots row is corrupt (never silently drop a bot's buy reservations)
    const auto bots_safe = ctx.db().list_bots_safe();
    if (!bots_safe.corrupt.empty()) {
        throw storage::codec::CodecError("bots 資料表存在損毀列（" + bots_safe.corrupt.front().id + "），無法安全計算買進圈存");
    }
    for (const auto& b : bots_safe.valid) {
        if (b.custom_etf_id) continue;  // covered by its child orders and queue rows
        for (const auto& tr : b.tranches) {
            const auto st = tr.status;
            if (st != core::TrancheStatus::Staged && st != core::TrancheStatus::Submitted &&
                st != core::TrancheStatus::CancelPending && st != core::TrancheStatus::Unknown) {
                continue;
            }
            if (ex.staged_bot_leg && ex.staged_bot_leg->first == b.id && ex.staged_bot_leg->second == tr.index) continue;
            if (tr.staged_order_id && tracked.count(*tr.staged_order_id) != 0) continue;
            const Shares rem = max_shares(tr.planned_shares - tr.filled_shares, Shares{});
            if (!rem.is_positive()) continue;
            Money gross;
            const bool local = st == core::TrancheStatus::Staged || st == core::TrancheStatus::Unknown;
            if (!ctx.profile().tw()) {
                pending.push_back({notional_2dp(tr.trigger_price, rem), local, false});
                continue;
            }
            const Money net = buy_cash_reserve_net(ctx, rem, tr.trigger_price, b.symbol, {}, s, &gross);
            running += gross;
            r.all += net;
            if (local) r.unconfirmed += net;
        }
    }
    // P2-04: include legacy resting_limit comps and fail closed on unpriced active buy comps.
    auto comps = active_comps(ctx, {"queued", "processing", "resting_limit"});
    std::sort(comps.begin(), comps.end(), [](const auto& a, const auto& b) {
        return a.created_at != b.created_at ? a.created_at < b.created_at : a.id < b.id;
    });
    for (const auto& c : comps) {
        // V-P1-02: Processing buy comps MUST unconditionally reserve cash even if an old flag lingered.
        if (ex.comp_ids.count(c.id) != 0 || (c.status != core::CompStatus::Processing && c.cash_deferred)) continue;
        if (c.action != core::Action::Buy || !c.quantity.is_positive()) continue;
        Money amt;
        if (c.budget_cap_usd.is_positive()) {
            amt = c.budget_cap_usd;
            Money est_gross = amt;
            if (c.original_trigger_price.is_positive()) {
                Px est_px = px_with_pct_2dp(c.original_trigger_price, core::max_of(c.slippage_limit_pct, Ratio{}));
                if (c.max_buy_limit_price && c.max_buy_limit_price->is_positive()) {
                    est_px = core::min_of(est_px, r2(*c.max_buy_limit_price));
                }
                est_gross = min_money(notional_2dp(est_px, c.quantity), amt);
            }
            running += max_money(est_gross, Money{});
        } else if (c.original_trigger_price.is_positive()) {
            Money gross;
            if (!ctx.profile().tw()) {
                pending.push_back({notional_2dp(c.original_trigger_price, c.quantity), true, false});
                continue;
            }
            amt = buy_cash_reserve_net(ctx, c.quantity, c.original_trigger_price, c.symbol, {}, s, &gross);
            running += gross;
        } else {
            ++r.unpriced_buys;
            continue;
        }
        r.all += amt;
        r.unconfirmed += amt;
    }
    r.all = r2(r.all);
    r.unconfirmed = r2(r.unconfirmed);
    r.broker_open = r2(r.broker_open);
    r.open_buy_gross = r2(running);
    if (!ctx.profile().tw()) reserve_us_buys(ctx, s, pending, r, us_book);
    return r;
}

Money free_local_cash(EngineContext& ctx, const storage::AppSettings& s, const ReservationExclusions& ex) {
    const auto pools = ctx.pools();
    return r2(max_money(pools.broker_cash_usd - buy_reservations(ctx, s, ex, true).all, Money{}));
}

bool has_unabsorbed_filled_post_snap(EngineContext& ctx) {
    for (const auto& [oid, meta] : ctx.balance().post_snap) {
        (void)meta;
        const auto ord = ctx.db().get_order_by_id(oid);
        if (!ord || ord->filled_quantity.is_positive()) return true;
    }
    return false;
}

Money buy_cash_reserve_net(EngineContext& ctx, Shares qty, Px unit_price, const std::string& symbol,
                           const FeeArgs& fa, const storage::AppSettings& s, Money* out_gross) {
    if (!ctx.profile().tw() || !qty.is_positive() || !unit_price.is_positive()) {
        const auto f = ctx.calc_fees(core::Action::Buy, qty, unit_price, symbol, fa, &s);
        if (out_gross) *out_gross = f.gross;
        return f.net_settlement;
    }
    Money gross, net;
    const auto add = [&](Shares quantity, const FeeArgs& args) {
        const auto f = ctx.calc_fees(core::Action::Buy, quantity, unit_price, symbol, args, &s);
        gross += f.gross;
        net += market::tw_buy_leg_reserve(quantity, f.gross, f.total_fees);
    };
    if (fa.actual_lot) {
        add(qty, fa);
    } else {
        const auto parts = market::split_tw_common_odd(qty);
        FeeArgs args = fa;
        if (parts.size() > 1) args.gross_override.reset();
        for (const auto& part : parts) {
            args.actual_lot = part.lot;
            add(part.quantity, args);
        }
    }
    if (out_gross) *out_gross = gross;
    return r2(net);
}

Money active_bots_waiting_reserve(EngineContext& ctx, const storage::AppSettings& s) {
    const auto bots_safe = ctx.db().list_bots_safe();
    if (!bots_safe.corrupt.empty()) {
        throw storage::codec::CodecError("bots 資料表存在損毀列（" + bots_safe.corrupt.front().id + "），無法安全計算運行中機器人預留資金");
    }
    const auto orders_safe = ctx.db().list_reserved_orders_safe(true);
    if (!orders_safe.corrupt.empty()) {
        throw storage::codec::CodecError("orders 資料表存在損毀列（" + orders_safe.corrupt.front().id + "），無法安全計算運行中機器人預留資金");
    }
    const std::optional<Money> monthly =
        ctx.market() == core::Market::US ? std::optional<Money>(ctx.monthly_volume()) : std::nullopt;
    const auto comp_amt = [&](const storage::QueuedCompensationOrder& c) -> Money {
        if (c.budget_cap_usd.is_positive()) return c.budget_cap_usd;
        if (c.original_trigger_price.is_positive() && c.quantity.is_positive()) {
            FeeArgs fa;
            fa.monthly_base = monthly;
            return buy_cash_reserve_net(ctx, c.quantity, c.original_trigger_price, c.symbol, fa, s);
        }
        return Money{};
    };
    std::map<std::pair<std::string, std::int64_t>, Money> comp_tranche_res;
    std::map<std::pair<std::string, std::int64_t>, Money> deferred_comp_res;
    for (const auto& c : active_comps(ctx, {"queued", "processing", "resting_limit"})) {
        if (c.action != core::Action::Buy || !c.quantity.is_positive()) continue;
        if ((c.source != storage::CompSource::Bot && c.source != storage::CompSource::CustomEtf) ||
            !c.bot_id || c.leg_type != storage::LegType::Tranche) {
            continue;
        }
        const auto key = std::make_pair(*c.bot_id, c.leg_index);
        const Money amt = comp_amt(c);
        if (c.status != core::CompStatus::Processing && c.cash_deferred) {
            deferred_comp_res[key] = r2(deferred_comp_res[key] + amt);
        } else {
            comp_tranche_res[key] = r2(comp_tranche_res[key] + amt);
        }
    }
    std::set<std::string> open_order_ids;
    struct BuyCoverage {
        Money cash;
        Shares unbooked;
        Money unbooked_cash;
    };
    std::map<std::pair<std::string, std::int64_t>, BuyCoverage> open_tranche_buy_res;
    std::map<std::string, std::int64_t> cycles;
    for (const auto& b : bots_safe.valid) cycles.emplace(b.id, b.cycle_count);
    for (const auto& o : orders_safe.valid) {
        if (!o.broker_order_id.empty()) open_order_ids.insert(o.broker_order_id);
        open_order_ids.insert(o.id);
        if (o.action != core::Action::Buy || !o.bot_id || o.bot_id->empty()) continue;
        if (o.leg_type != storage::LegType::Tranche) continue;
        const auto cycle = cycles.find(*o.bot_id);
        if (cycle == cycles.end() || (o.cycle_count && *o.cycle_count != cycle->second)) continue;
        const Shares rem = reserved_quantity(ctx, o);
        if (!rem.is_positive()) continue;
        const auto unit = buy_reserve_unit_price(ctx, o);
        if (!unit) continue;
        FeeArgs fa;
        fa.monthly_base = monthly;
        const auto gross = notional_2dp(*unit, rem);
        const Money net = ctx.profile().tw() ? tw_remaining_buy_reserve(ctx, o, *unit, s)
            : o.filled_quantity.is_positive() ? gross + next_fill_fee(ctx, o, rem, *unit, gross, s)
                                             : buy_cash_reserve_net(ctx, rem, *unit, o.symbol, fa, s);
        auto& slot = open_tranche_buy_res[std::make_pair(*o.bot_id, o.leg_index)];
        slot.cash = r2(slot.cash + net);
        if (core::is_terminal(o.status)) {
            slot.unbooked = slot.unbooked + rem;
            slot.unbooked_cash = r2(slot.unbooked_cash + net);
        }
    }
    Money reserve;
    for (const auto& b : bots_safe.valid) {
        if (b.is_paused || b.buy_paused || b.status == core::BotStatus::Paused || bot_exit_active(b)) continue;
        if (b.strategy_type == storage::StrategyType::ClassicGrid) {
            reserve = r2(reserve + classic_grid_waiting_buy_reserve(ctx, s, b));
            continue;
        }
        for (const auto& tr : b.tranches) {
            const auto key = std::make_pair(b.id, tr.index);
            const auto oit = open_tranche_buy_res.find(key);
            const auto covered = oit != open_tranche_buy_res.end() ? oit->second : BuyCoverage{};
            const Money open_res = covered.cash;
            const auto cit = comp_tranche_res.find(key);
            const Money comp_res = cit != comp_tranche_res.end() ? cit->second : Money{};
            const auto dit = deferred_comp_res.find(key);
            const Money def_res = dit != deferred_comp_res.end() ? dit->second : Money{};
            Money need;
            if (b.custom_etf_id) {
                if (tr.status != core::TrancheStatus::Waiting && tr.status != core::TrancheStatus::Submitted) continue;
                if (tr.status == core::TrancheStatus::Submitted) {
                    bool has_active_leg = false;
                    for (const auto& lg : tr.etf_legs) {
                        if (lg.filled_shares < lg.planned_shares &&
                            (lg.halt_reason.empty() || etf::is_resumable_halt(lg.halt_reason))) {
                            has_active_leg = true;
                            break;
                        }
                    }
                    if (!has_active_leg && !def_res.is_positive()) continue;
                }
                Money already = r2(open_res + comp_res);
                for (const auto& lg : tr.etf_legs) {
                    if (lg.filled_value_usd.is_positive()) already = r2(already + lg.filled_value_usd);
                }
                need = max_money(r2(max_money(tr.allocated_usd - already, Money{})), def_res);
            } else if (tr.status == core::TrancheStatus::Waiting) {
                const Shares rem = max_shares(tr.planned_shares - tr.filled_shares - covered.unbooked, Shares{});
                if (!rem.is_positive() && !def_res.is_positive()) continue;
                Money res_net;
                if (rem.is_positive() && tr.trigger_price.is_positive()) {
                    FeeArgs fa;
                    fa.monthly_base = monthly;
                    res_net = buy_cash_reserve_net(ctx, rem, tr.trigger_price, b.symbol, fa, s);
                }
                // The price of the missing shares can differ from the observed fill.
                // Subtract its cash only from the allocation, never again from the reduced share estimate.
                const auto working = open_res - covered.unbooked_cash;
                need = res_net - working;
                if (!tr.filled_shares.is_positive()) need = max_money(need, tr.allocated_usd - open_res);
                need = max_money(r2(max_money(need - comp_res, Money{})), def_res);
            } else if (tr.status == core::TrancheStatus::Submitted && def_res.is_positive()) {
                // Single-stock Submitted tranche with a cash_deferred comp (e.g. TW -rem odd lot): if staged_order_id
                // is open, buy_reservations skipped this tranche AND skipped the cash_deferred comp -> cover def_res.
                const bool tracked_open = tr.staged_order_id && open_order_ids.count(*tr.staged_order_id) != 0;
                const bool covered_by_buy_res = !tracked_open && (tr.planned_shares - tr.filled_shares).is_positive();
                if (!covered_by_buy_res) need = def_res;
            } else {
                continue;
            }
            if (need.is_positive()) reserve = r2(reserve + need);
        }
    }
    return r2(reserve);
}

BotSellReservations reserved_bot_sell_split(EngineContext& ctx, const std::string& bot_id,
                                            const std::string& exclude_order_id, const std::string& exclude_comp_id) {
    const BotSellReserve r = bot_sell_reserve(ctx, bot_id, exclude_order_id, exclude_comp_id, false);
    return BotSellReservations{r.total, r.today, r.future};
}

Shares reserved_bot_sell_shares(EngineContext& ctx, const std::string& bot_id, const std::string& exclude_order_id,
                                const std::string& exclude_comp_id) {
    return bot_sell_reserve(ctx, bot_id, exclude_order_id, exclude_comp_id, false).total;
}

Shares free_bot_sell_shares(EngineContext& ctx, const storage::BotConfig& bot, const std::string& exclude_order_id,
                            const std::string& exclude_comp_id, bool t1) {
    const bool tw = ctx.market() == core::Market::TW;
    const Shares locked = (t1 && tw) ? t0_locked(ctx, T0Owner{bot.id, false, std::nullopt, ""}) : Shares{};
    const BotSellReserve rs = bot_sell_reserve(ctx, bot.id, exclude_order_id, exclude_comp_id, t1 && tw);
    if (!(t1 && tw)) return max_shares(bot.total_shares - rs.total, Shares{});
    const Shares free = max_shares(bot.total_shares - rs.today - max_shares(rs.future, locked), Shares{});
    const Shares capped = t1_cap(ctx, free, bot.symbol);
    if (!rs.stale.is_positive()) return capped;
    // M5-Fix P1-B: a prior-day vanished Tier-3 exit row is dead at the broker; the only open question is whether it
    // filled before it died, and the broker's yd answers exactly that.  With a verified yd the row stops reserving and
    // the yd-attributable cap bounds the sale instead; without one it keeps reserving (fail closed, pre-fix behaviour).
    const Shares today_live = max_shares(rs.today - rs.stale, Shares{});
    const Shares free_live = max_shares(bot.total_shares - today_live - max_shares(rs.future, locked), Shares{});
    const auto cap = stale_exit_cap(ctx, bot, rs.orders - rs.stale, locked, free_live);
    if (!cap) return capped;
    return max_shares(capped, min_shares(free_live, *cap));
}

StaleExitRows stale_exit_rows(EngineContext& ctx, const storage::BotConfig& bot) {
    StaleExitRows r;
    if (ctx.market() != core::Market::TW) {
        r.stale = bot_sell_reserve(ctx, bot.id, {}, {}, true).stale;
        return r;
    }
    const Shares locked = t0_locked(ctx, T0Owner{bot.id, false, std::nullopt, ""});
    const BotSellReserve rs = bot_sell_reserve(ctx, bot.id, {}, {}, true);
    r.stale = rs.stale;
    if (!rs.stale.is_positive()) return r;
    const Shares today_live = max_shares(rs.today - rs.stale, Shares{});
    const Shares free_live = max_shares(bot.total_shares - today_live - max_shares(rs.future, locked), Shares{});
    r.verified = stale_exit_cap(ctx, bot, rs.orders - rs.stale, locked, free_live).has_value();
    return r;
}

ManualSellReservations reserved_manual_sell_split(EngineContext& ctx, const std::string& symbol,
                                                  const std::string& exclude_comp_id) {
    ManualSellReservations out;
    const bool tw = ctx.market() == core::Market::TW;
    const std::string today = tw ? tw_today(ctx) : std::string();
    for (const auto& o : ctx.db().list_reserved_orders(/*include_unbooked=*/true)) {
        if (o.symbol == symbol && o.action == core::Action::Sell && (o.leg_type == LegType::Spot || !o.bot_id)) {
            out.today = out.today + reserved_quantity(ctx, o);
        }
    }
    for (const auto& c : active_comps(ctx, {"queued", "resting_limit", "processing"})) {
        if (!exclude_comp_id.empty() && c.id == exclude_comp_id) continue;
        if (c.source == storage::CompSource::Spot && c.symbol == symbol && c.action == core::Action::Sell) {
            const Shares q = max_shares(c.quantity, Shares{});
            const bool is_future_tw = tw && c.status == core::CompStatus::Queued && c.target_et_date &&
                                      c.target_et_date->size() >= 10 && c.target_et_date->substr(0, 10) > today;
            if (is_future_tw) out.future = out.future + q;
            else out.today = out.today + q;
        }
    }
    out.total = out.today + out.future;
    return out;
}

Shares reserved_manual_sell_shares(EngineContext& ctx, const std::string& symbol, const std::string& exclude_comp_id) {
    return reserved_manual_sell_split(ctx, symbol, exclude_comp_id).total;
}

Shares free_manual_sell_shares(EngineContext& ctx, const std::string& symbol, const std::string& exclude_comp_id) {
    const auto pos = ctx.db().get_manual_position(symbol);
    const Shares held = pos ? pos->shares : Shares{};
    const bool tw = ctx.market() == core::Market::TW;
    const ManualSellReservations msr = reserved_manual_sell_split(ctx, symbol, exclude_comp_id);
    const Shares locked = tw ? t0_locked(ctx, T0Owner{std::nullopt, true, std::nullopt, symbol}) : Shares{};
    // V-05: on TW, future-dated queued sell comps draw from T+0-locked shares first instead of double-deducting!
    const Shares free = tw ? max_shares(held - msr.today - max_shares(msr.future, locked), Shares{})
                           : max_shares(held - msr.total, Shares{});
    return tw ? t1_cap(ctx, free, symbol) : free;
}

namespace {

constexpr const char* kManualT0TransferKvKey = "manual_t0_transferred_locks";

Json manual_t0_locks(EngineContext& ctx, const std::string& today) {
    const auto raw = ctx.db().get_kv(kManualT0TransferKvKey);
    if (!raw) return Json::object();
    const auto corrupt = [] {
        log_event(core::LogLevel::Error, "corrupt_kv_row", {{"key", kManualT0TransferKvKey}});
        throw EngineError("當日轉入持股鎖定資料損毀，禁止變更或釋放持股，請核對帳本");
    };
    const auto doc = Json::parse(*raw, nullptr, false);
    if (!doc.is_object() || !doc.contains("date") || !doc.at("date").is_string() ||
        !core::parse_iso_date(doc.at("date").get<std::string>()) ||
        !doc.contains("by_symbol") || !doc.at("by_symbol").is_object()) corrupt();
    Json locks = Json::object();
    for (const auto& [key, v] : doc.at("by_symbol").items()) {
        const auto sym = core::text::ascii_upper(key);
        if (sym.empty() || locks.contains(sym) || !v.is_number_integer() ||
            (v.is_number_unsigned() && v.get<std::uint64_t>() > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) ||
            v.get<std::int64_t>() < 0) corrupt();
        locks[sym] = v;
    }
    return doc.at("date") == today ? locks : Json::object();
}

Shares manual_t0_transferred_for_today(EngineContext& ctx, const std::string& today, const std::string& sym_upper) {
    const auto locks = manual_t0_locks(ctx, today);
    if (!sym_upper.empty()) return Shares::of(locks.value(sym_upper, std::int64_t{}));
    Shares sum;
    for (const auto& qty : locks) sum = sum + Shares::of(qty.get<std::int64_t>());
    return sum;
}

}  // namespace

void record_manual_t0_transfer_lock(EngineContext& ctx, const std::string& symbol, Shares qty) {
    if (ctx.market() != core::Market::TW || !qty.is_positive()) return;
    const std::string today = tw_today(ctx);
    const std::string sym = core::text::ascii_upper(symbol);
    if (sym.empty()) return;
    ctx.db().atomic([&] {
        auto locks = manual_t0_locks(ctx, today);
        locks[sym] = core::checked_add(locks.value(sym, std::int64_t{}), qty.count());
        const Json doc{{"date", today}, {"by_symbol", std::move(locks)}};
        ctx.db().set_kv(kManualT0TransferKvKey, doc.dump(), ctx.now_iso());
    });
}

Shares t0_locked(EngineContext& ctx, const T0Owner& owner) {
    if (ctx.market() != core::Market::TW) return Shares{};
    const std::string today = tw_today(ctx);
    const std::string sym_upper = core::text::ascii_upper(owner.symbol);
    const std::string since = core::format_iso_utc(start_of_tw_day_ms(ctx) - 4 * core::kMsPerDay);
    Shares total;
    for (const auto& r : ctx.db().list_fills_since(since, std::string("BUY"))) {
        std::string sess = r.session_date;
        if (sess.empty()) {
            const auto ms = core::parse_iso8601_utc_ms(r.created_at, core::NaiveTz::Utc);
            sess = ms ? core::to_iso(core::to_taipei(*ms).local.date) : today;
        }
        if (sess != today) continue;
        if (!sym_upper.empty() && core::text::ascii_upper(r.symbol) != sym_upper) continue;
        const std::string lt = r.leg_type.value_or("");
        if (owner.bot_id) {
            if (r.bot_id.value_or("") != *owner.bot_id || lt == "custom_etf") continue;
        } else if (owner.custom_etf_id) {
            if (lt != "custom_etf" || r.bot_id.value_or("") != *owner.custom_etf_id) continue;
        } else if (owner.manual) {
            const bool manual_row = lt == "spot" || ((!r.bot_id || r.bot_id->empty()) && lt != "custom_etf");
            if (!manual_row) continue;
        }
        total = total + r.qty;
    }
    if (owner.manual) total = total + manual_t0_transferred_for_today(ctx, today, sym_upper);
    return total;
}

Money us_prefunded_bp_earmark_headroom(EngineContext& ctx, const storage::AppSettings& s,
                                       const ReservationExclusions& ex, bool include_fill_limit_spread,
                                       const std::map<std::string, Px>* pre_unit_prices) {
    if (ctx.market() != core::Market::US || ctx.profile().paper || ctx.profile().simulated_cash) return Money{};
    constexpr core::Ratio kUsStatutoryBpRatePct = core::Ratio::from_raw(15'000'000);  // SinoPac US 0.15% standard
    storage::AppSettings s_bp = s;
    if (s_bp.fee_rate_pct < kUsStatutoryBpRatePct) s_bp.fee_rate_pct = kUsStatutoryBpRatePct;

    std::set<std::string> post_snap_ids;
    for (const auto& [oid, meta] : ctx.balance().post_snap) {
        if (!meta.closed_pending_drop) post_snap_ids.insert(oid);
    }
    const Money monthly = ctx.monthly_volume();
    Money running;
    Money headroom;
    for (const auto& o : ctx.db().list_reserved_orders()) {
        if (!ex.order_id.empty() && (o.id == ex.order_id || o.broker_order_id == ex.order_id)) continue;
        if (o.action != core::Action::Buy) continue;
        const bool at_broker =
            post_snap_ids.count(o.id) == 0 &&
            in(o.status, {OrderStatus::Submitted, OrderStatus::PartiallyFilled, OrderStatus::CancelPending});
        if (!at_broker) continue;
        const Shares rem = remaining(o);
        if (!rem.is_positive()) continue;
        const std::optional<Px> unit = resolve_reserved_unit_price(ctx, o, pre_unit_prices);
        if (!unit) continue;
        FeeArgs fa;
        fa.monthly_base = monthly;
        fa.extra_monthly_volume = running;
        const FeeQuote local_q = ctx.calc_fees(core::Action::Buy, rem, *unit, o.symbol, fa, &s);
        const FeeQuote bp_q = ctx.calc_fees(core::Action::Buy, rem, *unit, o.symbol, fa, &s_bp);
        running += local_q.gross;
        headroom = r2(headroom + max_money(r2(bp_q.net_settlement - local_q.net_settlement), Money{}));
    }

    const core::CivilDate today_ny = core::to_new_york(ctx.now_ms()).local.date;
    const std::string today_ny_iso = core::to_iso(today_ny);
    struct FillAgg {
        Shares qty;
        Money notional;
        Money fee;
    };
    std::map<std::string, FillAgg> today_buys;
    for (const auto& f : ctx.db().list_recent_order_fills(core::format_iso_utc(ctx.now_ms() - 2 * core::kMsPerDay))) {
        if (f.action != "BUY") continue;
        if (!ex.order_id.empty() && f.order_id == ex.order_id) continue;
        bool is_today = false;
        if (const auto ts_ms = core::parse_iso8601_utc_ms(f.created_at, core::NaiveTz::Utc)) {
            is_today = core::to_new_york(*ts_ms).local.date == today_ny;
        } else if (f.session_date.size() >= 10) {
            is_today = f.session_date.substr(0, 10) == today_ny_iso;
        }
        if (!is_today) continue;
        FillAgg& a = today_buys[f.order_id];
        a.qty = a.qty + f.delta_qty;
        a.notional = r2(a.notional + f.notional_usd);
        a.fee = r2(a.fee + f.fee_usd);
    }
    for (const auto& [oid, a] : today_buys) {
        if (!a.qty.is_positive()) continue;
        const auto ord = ctx.db().get_order_by_id(oid);
        if (!ord || ord->action != core::Action::Buy) continue;
        if (!ex.order_id.empty() && (ord->id == ex.order_id || ord->broker_order_id == ex.order_id)) continue;
        Px res_px = include_fill_limit_spread ? ord->limit_price : Px{};
        if (!res_px.is_positive()) {
            const Money unit_src = include_fill_limit_spread ? ord->notional_usd : a.notional;
            const Shares unit_qty = include_fill_limit_spread ? ord->quantity : a.qty;
            if (unit_src.is_positive() && unit_qty.is_positive()) {
                res_px = Px::from_raw(core::div_round_or_throw(unit_src.raw(), unit_qty.count(), core::Round::Ceil));
            }
        }
        if (!res_px.is_positive()) continue;
        FeeArgs fa_f;
        fa_f.exclude_order_id = ord->id;
        const FeeQuote bp_q = ctx.calc_fees(core::Action::Buy, a.qty, res_px, ord->symbol, fa_f, &s_bp);
        const Money booked = r2(a.notional + a.fee);
        headroom = r2(headroom + max_money(r2(bp_q.net_settlement - booked), Money{}));
    }
    return headroom;
}

}  // namespace gt::engine
