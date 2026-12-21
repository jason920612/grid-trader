#pragma once

#include "core/civil_time.hpp"
#include "market/feeds/feed_types.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>

namespace gt::broker {

// Both sides are positive. Comparing against mid / 10 avoids overflow even for a corrupt book.
inline core::Px trading_mid(const std::optional<core::Px>& bid, const std::optional<core::Px>& ask) {
    if (!bid || !ask || !bid->is_positive() || *ask < *bid) return {};
    const auto spread = ask->raw() - bid->raw();
    const auto mid = bid->raw() + spread / 2;
    return spread <= mid / 10 ? core::Px::from_raw(mid) : core::Px{};
}

struct SpikeCandidate {
    std::int64_t mono_ms;
    std::int64_t ts_utc_ms;
    core::Px price;
    std::int8_t side;
};

inline bool within_quote_percent(core::Px price, core::Px base, std::int64_t pct) {
    const auto diff = price >= base ? price.raw() - base.raw() : base.raw() - price.raw();
    return core::checked_mul(diff, 100) <= core::checked_mul(base.raw(), pct);
}

// A live BBO can confirm a move independently before this check. Otherwise both
// markets require two distinct exchange prints, regardless of how they arrived.
inline bool spike_price_passes(std::map<std::string, SpikeCandidate>& pending, const std::string& symbol,
                               core::Px price, core::Px anchor, std::int64_t mono, std::int64_t ts_utc_ms) {
    const auto it = pending.find(symbol);
    const bool recent = it != pending.end() && mono >= it->second.mono_ms && mono - it->second.mono_ms <= 15'000;
    // A replay or a late print must neither confirm nor replace the candidate.
    if (it != pending.end() && ts_utc_ms <= it->second.ts_utc_ms) return false;
    const std::int8_t side = !anchor.is_positive() ? 0 : (price > anchor ? 1 : -1);
    if ((anchor.is_positive() && within_quote_percent(price, anchor, 8)) ||
        (recent && (side == 0 || it->second.side == 0 || it->second.side == side) &&
         within_quote_percent(price, it->second.price, 5))) {
        pending.erase(symbol);
        return true;
    }
    if (ts_utc_ms > 0) pending.insert_or_assign(symbol, SpikeCandidate{mono, ts_utc_ms, price, side});
    return false;
}

// Arrival time measures the connection. Only exchange time can qualify a thin print for an exit.
inline bool quote_source_time_valid(std::int64_t ts, std::int64_t now) {
    return ts > 0 && now - ts <= 15 * core::kMsPerMinute && ts - now <= core::kMsPerMinute;
}

inline bool trusted_us_anchor_source(const feeds::Quote& q) {
    return (q.source == feeds::QuoteSource::Yahoo || q.source == feeds::QuoteSource::ShioajiUs) &&
           !q.is_override && !q.display_only && !q.is_simtrade && !q.is_halted &&
           q.origin != feeds::QuoteOrigin::Synthetic && q.origin != feeds::QuoteOrigin::PaperSim;
}

inline bool same_quote_day(std::int64_t ts, std::int64_t now, bool tw) {
    if (ts <= 0 || ts - now > core::kMsPerMinute) return false;
    return tw ? core::to_taipei(ts).local.date == core::to_taipei(now).local.date
              : core::to_new_york(ts).local.date == core::to_new_york(now).local.date;
}

inline bool valid_rth_today(const feeds::Quote* q, std::int64_t now, bool tw) {
    if (!q || !q->price.is_positive() || !quote_source_time_valid(q->ts_utc_ms, now) || !q->rth_session_ready ||
        q->is_halted || q->is_simtrade || q->display_only || q->extended_session != feeds::ExtendedSession::None) return false;
    return same_quote_day(q->ts_utc_ms, now, tw);
}

inline bool healthy_rth_today(const feeds::Quote* q, std::int64_t now, bool tw) {
    return q && !q->is_stale && valid_rth_today(q, now, tw);
}

inline bool newer_rth_quote(const feeds::Quote* prior, std::int64_t ts, std::int64_t now, bool tw) {
    // TW retains same-day ordering even for aged prints. US price ordering needs a valid source clock.
    return prior && prior->ts_utc_ms > ts && (tw || quote_source_time_valid(prior->ts_utc_ms, now)) &&
           same_quote_day(prior->ts_utc_ms, now, tw);
}

// An explicit halt wins ties. Missing status never changes the last observation.
struct QuoteHalt {
    std::int64_t ts_utc_ms{0};
    bool halted{false};

    bool update(std::int64_t ts, bool value) {
        if (ts < ts_utc_ms || (ts == ts_utc_ms && !value)) return false;
        const bool changed = halted != value;
        ts_utc_ms = ts;
        halted = value;
        return changed;
    }
};

// Verification may change status without publishing a price. Check both clocks before touching price evidence.
inline bool newer_same_day_quote(const feeds::Quote* prior, const auto& states,
                                 const std::string& sym, std::int64_t ts, std::int64_t now, bool tw) {
    if (newer_rth_quote(prior, ts, now, tw)) return true;
    const auto it = states.find(sym);
    return it != states.end() && it->second.ts_utc_ms > ts && same_quote_day(it->second.ts_utc_ms, now, tw);
}

inline void overlay_quote_halt(feeds::Quote& q, bool halted) {
    if (halted) q.is_halted = true;
    if (q.is_halted) q.rth_session_ready = q.halt_status_verified = q.tw_rth_open_observed = false;
}

// Verification can change status without publishing a new price. Neither edge validates the old print.
inline void invalidate_cached_quote(auto& cache, const std::string& sym, bool halted) {
    if (const auto it = cache.find(sym); it != cache.end()) {
        auto& q = it->second.second;
        q.is_halted = halted;
        q.rth_session_ready = q.halt_status_verified = q.tw_rth_open_observed = false;
        q.is_stale = true;
    }
}

inline bool tw_snapshot_time_valid(std::int64_t ts, std::int64_t now, const std::string& today) {
    return quote_source_time_valid(ts, now) &&
           core::to_iso(core::to_taipei(ts).local.date) == today;
}

// Never re-authorize an old print or overwrite the live cache after a rejected refresh.
inline feeds::Quote rejected_refresh(feeds::Quote prior, bool halted) {
    prior.is_halted = prior.is_halted || halted;
    prior.rth_session_ready = prior.halt_status_verified = prior.tw_rth_open_observed = false;
    prior.display_only = prior.is_stale = true;
    return prior;
}

// A quote resume cannot revoke a contract suspension. Quote state belongs to its Taipei day.
inline bool tw_halted(const auto& contracts, const auto& ticks, const std::string& code, const std::string& today) {
    const auto c = contracts.find(code);
    const auto t = ticks.find(code);
    return (c != contracts.end() && c->second.trading_suspended) ||
           (t != ticks.end() && t->second.halted && core::to_iso(core::to_taipei(t->second.ts_utc_ms).local.date) == today);
}

}  // namespace gt::broker
