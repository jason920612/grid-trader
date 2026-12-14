// GridTrader route C - M4-B Taiwan same-day sell lock (see t1_lock.hpp).
#include "engine/t1_lock.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/reservations.hpp"

#include <algorithm>

namespace gt::engine {
namespace {

std::int64_t start_of_tw_day_ms(EngineContext& ctx) {
    const auto local = core::to_taipei(ctx.now_ms()).local;
    return core::from_taipei(core::CivilDateTime{local.date, core::CivilTime{}});
}

void fill_broker_side(EngineContext& ctx, SellLockReport& r) {
    if (ctx.market() != core::Market::TW) return;
    const auto& m = tw_yd_map(ctx);
    if (!m) return;
    const auto it = m->find(r.symbol);
    if (it == m->end()) {
        // V-P1-01: symbol absent from verified morning position table -> yesterday's yd_quantity == 0
        r.broker_yd = Shares{};
        r.committed_today = committed_sells_today(ctx, r.symbol);
        r.broker_cap = Shares{};
        return;
    }
    if (!it->second) return;
    const Shares eff_yd = tw_verified_odd_lot_yd_override(ctx, r.symbol, *it->second).value_or(*it->second);
    r.broker_yd = eff_yd;
    r.committed_today = committed_sells_today(ctx, r.symbol);
    r.broker_cap = max_shares(eff_yd - r.committed_today, Shares{});
}

}  // namespace

const std::optional<YdMap>& tw_yd_map(EngineContext& ctx, bool force) {
    static const std::optional<YdMap> kNone;
    auto& c = ctx.yd();
    if (ctx.market() != core::Market::TW || ctx.profile().paper) return kNone;
    if (core::to_taipei(ctx.now_ms()).local.time.hour < 8) return kNone;  // books not rolled yet: never yesterday's yd
    const std::string today = tw_today(ctx);
    const std::int64_t now_m = ctx.mono_ms();
    if (!force) {
        if (c.date == today && c.map) return c.map;
        if (c.date == today && c.fetched && now_m - c.mono_ms < 600'000) return kNone;
    }
    c.date = today;
    c.mono_ms = now_m;
    c.fetched = true;
    c.map.reset();
    std::optional<std::vector<broker::BrokerPosition>> positions;
    try {
        positions = ctx.broker().list_positions();
    } catch (const std::exception&) {
        positions.reset();
    }
    if (!positions || positions->empty()) return kNone;
    const bool any_yd = std::any_of(positions->begin(), positions->end(), [](const auto& p) { return p.yd_quantity.has_value(); });
    if (!any_yd) return kNone;
    YdMap m;
    c.qty.clear();
    for (const auto& p : *positions) {
        const std::string sym = core::text::ascii_upper(p.symbol);
        m[sym] = p.yd_quantity;
        c.qty[sym] = p.quantity;
    }
    c.map = std::move(m);
    return c.map;
}

Shares committed_sells_today(EngineContext& ctx, const std::string& symbol_in) {
    const std::string symbol = core::text::ascii_upper(symbol_in);
    Shares committed;
    for (const auto& o : ctx.db().list_reserved_orders()) {
        if (core::text::ascii_upper(o.symbol) == symbol && o.action == core::Action::Sell) committed = committed + remaining(o);
    }
    try {
        for (const auto& r : ctx.db().list_fills_since(core::format_iso_utc(start_of_tw_day_ms(ctx)), std::string("SELL"))) {
            if (r.symbol == symbol) committed = committed + r.qty;
        }
    } catch (const std::exception&) {
    }
    return committed;
}

std::optional<Shares> broker_sell_cap(EngineContext& ctx, const std::string& symbol_in, bool force) {
    const std::string symbol = core::text::ascii_upper(symbol_in);
    const auto& m = tw_yd_map(ctx, force);
    if (!m) return std::nullopt;
    const auto it = m->find(symbol);
    // V-P1-01: if tw_yd_map was verified with broker yd_quantity rows and this symbol is absent, its yd == 0
    // (never return nullopt to grant unlimited T+0 selling). A present row with nullopt yd remains unknown (unit guard).
    if (it == m->end()) return Shares{};
    if (!it->second) return std::nullopt;
    const Shares eff_yd = tw_verified_odd_lot_yd_override(ctx, symbol, *it->second).value_or(*it->second);
    return max_shares(eff_yd - committed_sells_today(ctx, symbol), Shares{});
}

// CRO-P2-02: Shioaji TW list_positions(Unit.Share) truncates yd_quantity down to a 1,000-share multiple (yd % 1000 == 0)
// on odd-lot or mixed-lot holdings (e.g. yesterday 300 + today 100 -> yd=0; yesterday 1,500 -> yd=1,000). Recover the
// odd-lot remainder ONLY when the full local ledger (all bots + manual + custom ETFs, zero corrupt rows) positively
// proves the odd remainder came from yesterday's ledger (preventing day-trading of externally bought intraday odd lots).
std::optional<Shares> tw_verified_odd_lot_yd_override(EngineContext& ctx, const std::string& symbol_in,
                                                      Shares broker_yd) {
    if (ctx.market() != core::Market::TW || ctx.profile().paper) return std::nullopt;
    const std::string sym = core::text::ascii_upper(symbol_in);
    if (broker_yd.count() < 0 || broker_yd.count() % Shares::kTwLot != 0) return std::nullopt;
    const auto& c = ctx.yd();
    const auto qit = c.qty.find(sym);
    if (qit == c.qty.end() || !qit->second.is_positive()) return std::nullopt;
    const Shares broker_qty = qit->second;
    const Shares total_t0 = t0_locked(ctx, T0Owner{std::nullopt, false, std::nullopt, sym});
    Shares filled_sells_today;
    try {
        for (const auto& r : ctx.db().list_fills_since(core::format_iso_utc(start_of_tw_day_ms(ctx)), std::string("SELL"))) {
            if (core::text::ascii_upper(r.symbol) == sym) filled_sells_today = filled_sells_today + r.qty;
        }
    } catch (const std::exception&) {
        return std::nullopt;
    }
    const auto bots_s = ctx.db().list_bots_safe();
    const auto etfs_s = ctx.db().list_custom_etfs_safe();
    const auto man_s = ctx.db().list_manual_positions_safe();
    if (!bots_s.corrupt.empty() || !etfs_s.corrupt.empty() || !man_s.corrupt.empty()) return std::nullopt;
    Shares local_total;
    for (const auto& b : bots_s.valid) {
        if (b.custom_etf_id) {
            for (const auto& ec : b.etf_constituents) {
                if (core::text::ascii_upper(ec.symbol) == sym) local_total = local_total + max_shares(ec.shares, Shares{});
            }
        } else if (core::text::ascii_upper(b.symbol) == sym) {
            local_total = local_total + max_shares(b.total_shares, Shares{});
        }
    }
    for (const auto& e : etfs_s.valid) {
        for (const auto& ec : e.constituents) {
            if (core::text::ascii_upper(ec.symbol) == sym) local_total = local_total + max_shares(ec.shares, Shares{});
        }
    }
    for (const auto& mp : man_s.valid) {
        if (core::text::ascii_upper(mp.symbol) == sym) local_total = local_total + max_shares(mp.shares, Shares{});
    }
    // Positive proof: broker_qty must match current local_total (post-sell) or pre-sell morning local_total + filled_sells.
    if (broker_qty != local_total && broker_qty != (local_total + filled_sells_today)) return std::nullopt;
    const Shares local_start_plus_t0 = local_total + filled_sells_today;
    if (local_start_plus_t0 <= total_t0) return std::nullopt;
    const Shares local_start_yd = local_start_plus_t0 - total_t0;
    if (local_start_yd.count() % Shares::kTwLot <= 0) return std::nullopt;
    if ((local_start_yd.count() / Shares::kTwLot) * Shares::kTwLot != broker_yd.count()) return std::nullopt;
    return local_start_yd;
}

bool odd_lot_yd_truncation_suspect(EngineContext& ctx, const std::string& symbol_in, Shares local_free) {
    const std::string symbol = core::text::ascii_upper(symbol_in);
    const auto& c = ctx.yd();
    if (!c.map || !local_free.is_positive()) return false;
    const auto it = c.map->find(symbol);
    const auto q = c.qty.find(symbol);
    // CRO-V-P2-01: when tw_verified_odd_lot_yd_override already applied, broker_sell_cap reflects exact
    // (verified_yd - committed_sells_today) so cap == 0 MUST NOT be erased by the pure-odd-lot fallback!
    if (it != c.map->end() && it->second && tw_verified_odd_lot_yd_override(ctx, symbol, *it->second).has_value()) {
        return false;
    }
    const bool yd_zero = it != c.map->end() && it->second && !it->second->is_positive();
    const std::int64_t qty = q == c.qty.end() ? 0 : q->second.count();
    if (!yd_zero || qty <= 0 || qty >= Shares::kTwLot) return false;
    return !t0_locked(ctx, T0Owner{std::nullopt, false, std::nullopt, symbol}).is_positive();
}

namespace {

bool odd_lot_truncation_flag(EngineContext& ctx, const SellLockReport& r) {
    if (ctx.market() != core::Market::TW) return false;
    if (const auto& m = ctx.yd().map) {
        if (const auto it = m->find(r.symbol); it != m->end() && it->second &&
            tw_verified_odd_lot_yd_override(ctx, r.symbol, *it->second).has_value()) {
            return true;
        }
    }
    return r.broker_cap && !r.broker_cap->is_positive() && odd_lot_yd_truncation_suspect(ctx, r.symbol, r.local_free);
}

}  // namespace

SellLockReport bot_sell_lock(EngineContext& ctx, const storage::BotConfig& bot, const std::string& exclude_comp_id) {
    SellLockReport r;
    r.symbol = core::text::ascii_upper(bot.symbol);
    r.held = bot.total_shares;
    const bool tw = ctx.market() == core::Market::TW;
    r.t0_locked = tw ? t0_locked(ctx, T0Owner{bot.id, false, std::nullopt, ""}) : Shares{};
    const BotSellReservations bsr = reserved_bot_sell_split(ctx, bot.id, {}, exclude_comp_id);
    r.reserved = bsr.total;
    r.local_free = tw ? max_shares(r.held - bsr.today - max_shares(bsr.future, r.t0_locked), Shares{})
                      : max_shares(r.held - bsr.total, Shares{});
    r.sellable = free_bot_sell_shares(ctx, bot, {}, exclude_comp_id, true);
    fill_broker_side(ctx, r);
    r.odd_lot_truncation = odd_lot_truncation_flag(ctx, r);
    return r;
}

SellLockReport manual_sell_lock(EngineContext& ctx, const std::string& symbol, const std::string& exclude_comp_id) {
    SellLockReport r;
    r.symbol = core::text::ascii_upper(symbol);
    const auto pos = ctx.db().get_manual_position(symbol);
    r.held = pos ? pos->shares : Shares{};
    const bool tw = ctx.market() == core::Market::TW;
    r.t0_locked = tw ? t0_locked(ctx, T0Owner{std::nullopt, true, std::nullopt, symbol}) : Shares{};
    const ManualSellReservations msr = reserved_manual_sell_split(ctx, symbol, exclude_comp_id);
    r.reserved = msr.total;
    r.local_free = tw ? max_shares(r.held - msr.today - max_shares(msr.future, r.t0_locked), Shares{})
                      : max_shares(r.held - msr.total, Shares{});
    r.sellable = free_manual_sell_shares(ctx, symbol, exclude_comp_id);
    fill_broker_side(ctx, r);
    r.odd_lot_truncation = odd_lot_truncation_flag(ctx, r);
    return r;
}

bool sell_waits_for_next_session(const AccountProfile& p, const SellLockReport& r, Shares requested) {
    if (!p.tw() || requested <= r.sellable) return false;
    // the shortfall is today's buys (local T+0) or yesterday's broker-held shares already used today
    const bool unrecovered_trunc =
        r.odd_lot_truncation && r.broker_cap && !r.broker_cap->is_positive() && !r.committed_today.is_positive();
    return r.t0_locked.is_positive() || (r.broker_cap && *r.broker_cap < r.local_free && !unrecovered_trunc);
}

std::string sell_lock_reason(const AccountProfile& p, const SellLockReport& r, Shares requested) {
    if (requested <= r.sellable) return {};
    std::string msg = r.symbol + " 可賣股數不足（欲賣 " + fmt_qty(requested) + " 股，目前僅可賣 " + fmt_qty(r.sellable) + " 股";
    if (r.reserved.is_positive()) msg += "，在途賣出委託 " + fmt_qty(r.reserved) + " 股";
    if (p.tw()) {
        if (r.t0_locked.is_positive()) {
            msg += "；今日買進 " + fmt_qty(r.t0_locked) + " 股依台股規定須次一交易日 08:30 起才可賣出，禁止當日先賣";
        }
        if (r.broker_cap && *r.broker_cap < r.local_free) {
            msg += "；券商昨日庫存 " + fmt_qty(r.broker_yd.value_or(Shares{})) + " 股扣除今日已賣／在途 " + fmt_qty(r.committed_today) +
                   " 股後僅餘 " + fmt_qty(*r.broker_cap) + " 股";
        }
    }
    msg += "）";
    return msg;
}

}  // namespace gt::engine
