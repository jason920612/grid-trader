// GridTrader route C - free market-data value helpers (see feed_types.hpp).
#include "market/feeds/feed_types.hpp"

#include <algorithm>
#include <map>

namespace gt::feeds {

std::string_view to_string(QuoteSource s) noexcept {
    switch (s) {
        case QuoteSource::Yahoo: return "yahoo";
        case QuoteSource::Snapshot: return "snapshot";
        case QuoteSource::SimulatedTick: return "simulated_tick";
        case QuoteSource::TwseMis: return "twse_mis";
        case QuoteSource::ShioajiUs: return "shioaji_us";
        case QuoteSource::ShioajiTw: return "shioaji_tw";
    }
    return "yahoo";
}

bool is_tradable_source(QuoteSource s) noexcept {
    switch (s) {
        case QuoteSource::Yahoo:
        case QuoteSource::ShioajiUs:
        case QuoteSource::ShioajiTw:
            return true;
        case QuoteSource::Snapshot:
        case QuoteSource::SimulatedTick:
        case QuoteSource::TwseMis:  // display only: never an order / planning price
            return false;
    }
    return false;
}

std::string_view to_string(QuoteOrigin o) noexcept {
    switch (o) {
        case QuoteOrigin::Unknown: return "unknown";
        case QuoteOrigin::StreamTick: return "stream_tick";
        case QuoteOrigin::Snapshot: return "snapshot";
        case QuoteOrigin::PaperSim: return "paper_sim";
        case QuoteOrigin::Synthetic: return "synthetic";
    }
    return "unknown";
}

bool origin_trigger_grade(QuoteOrigin o) noexcept {
    switch (o) {
        case QuoteOrigin::StreamTick:
        case QuoteOrigin::Snapshot:
            return true;
        case QuoteOrigin::Unknown:    // never verified: fail safe
        case QuoteOrigin::PaperSim:   // a paper price is never a live exchange print
        case QuoteOrigin::Synthetic:  // offline placeholder
            return false;
    }
    return false;
}

bool quote_trigger_grade(const Quote& q) noexcept {
    return origin_trigger_grade(q.origin) && q.price.is_positive() && q.rth_session_ready && !q.is_stale && !q.is_halted &&
           !q.is_simtrade && !q.is_override && !q.display_only && q.extended_session == ExtendedSession::None;
}

core::Ratio pct_change(core::Px a, core::Px b) {
    if (!b.is_positive()) return core::Ratio{};
    const std::int64_t hundredths = core::mul_div_or_throw(a.raw() - b.raw(), 10'000, b.raw(), core::Round::HalfEven);
    return core::Ratio::from_raw(core::checked_mul(hundredths, 1'000'000));
}

core::Px r2(core::Px p) { return core::round_to(p, 2, core::Round::HalfEven); }

bool bars_overlap_consistent(const std::vector<KBar>& old_bars, const std::vector<KBar>& new_bars, std::int64_t tol_bp) {
    if (old_bars.empty() || new_bars.empty()) return true;
    std::map<std::string, core::Px> fresh;
    for (const KBar& b : new_bars) fresh[b.time] = b.close;
    std::vector<std::pair<core::Px, core::Px>> overlap;
    for (const KBar& b : old_bars) {
        const auto it = fresh.find(b.time);
        if (it != fresh.end()) overlap.emplace_back(b.close, it->second);
    }
    const std::size_t start = overlap.size() > 12 ? overlap.size() - 12 : 0;
    for (std::size_t i = start; i < overlap.size(); ++i) {
        const auto [o, n] = overlap[i];
        if (!n.is_positive()) return false;
        const std::int64_t diff = o.raw() > n.raw() ? o.raw() - n.raw() : n.raw() - o.raw();
        // |o / n - 1| > tol  <=>  |o - n| * 10000 > tol_bp * n
        if (core::checked_mul(diff, 10'000) > core::checked_mul(tol_bp, n.raw())) return false;
    }
    return true;
}

}  // namespace gt::feeds
