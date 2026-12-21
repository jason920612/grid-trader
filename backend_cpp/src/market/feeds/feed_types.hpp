// GridTrader route C - M3 free market-data value types (backend/models.py Quote / KBar, fixed point).
//
//   Quote        one live / cached quote.  Percentages are Ratio values rounded to 2 decimals (Python round(x, 2));
//                prices are Px rounded to 2 decimals like the Python provider.  `display_only` marks TWSE MIS
//                quotes: they may be SHOWN (watchlist / valuation) but every order gate refuses them.
//   QuoteSource  the Python `Quote.source` literal set.
#pragma once

#include "core/fixed.hpp"
#include "storage/domain_models.hpp"
#include "storage/kbar_store.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gt::feeds {

using storage::KBar;

enum class QuoteSource : std::uint8_t { Yahoo, Snapshot, SimulatedTick, TwseMis, ShioajiUs, ShioajiTw };
std::string_view to_string(QuoteSource s) noexcept;

enum class ExtendedSession : std::uint8_t { None, Pre, Post };

// M4-Fix-2 P1-14: who produced a quote.  Set EXPLICITLY at every producer; a default-constructed Quote is Unknown and
// is never trigger-grade for a live / sim US account (fail safe).
//   StreamTick  a broker stream tick (evt.tick)              Snapshot   a polled snapshot (broker / Yahoo / TWSE MIS)
//   PaperSim    a paper-account price (paper broker, override) Synthetic  an offline placeholder / fallback quote
enum class QuoteOrigin : std::uint8_t { Unknown, StreamTick, Snapshot, PaperSim, Synthetic };
std::string_view to_string(QuoteOrigin o) noexcept;
// Only real exchange prints (stream ticks / verified snapshots) may ever move a live US trigger.
[[nodiscard]] bool origin_trigger_grade(QuoteOrigin o) noexcept;

struct Quote {
    std::string symbol;
    core::Px price;
    core::Px prev_close;
    core::Ratio change_pct;  // 2 decimals
    core::Px high_52w;
    core::Px low_52w;
    core::Ratio drawdown_pct;  // 2 decimals
    std::int64_t ts_utc_ms{0};
    QuoteSource source{QuoteSource::Yahoo};
    bool is_override{false};
    bool is_stale{false};
    bool high_52w_is_live{true};
    std::optional<core::Px> extended_price;
    std::optional<core::Ratio> extended_change_pct;
    ExtendedSession extended_session{ExtendedSession::None};
    bool extended_hours_supported{false};
    bool rth_session_ready{false};  // M4-Fix-2 P1-14: fail safe - only a producer that VERIFIED today's RTH open sets it
    bool is_halted{false};
    bool halt_status_verified{false};  // M06: explicit tradable_status==1 verified on live US snapshot
    std::string split_adjusted_through_date;
    bool display_only{false};  // TWSE MIS: never tradable
    QuoteOrigin origin{QuoteOrigin::Unknown};
    bool is_simtrade{false};  // a trial-match (試撮) print: never a trigger
    bool tw_limit_down_locked{false};  // R30: explicit TW locked-limit-down book evidence (excluded from JSON)
    bool tw_limit_up_locked{false};    // R30: explicit TW locked-limit-up book evidence (excluded from JSON)
    bool tw_rth_open_observed{false};  // D12-F2: today's TW RTH open>0 observed (internal, excluded from JSON)
};

// Python: the only sources an order / off-hours planning may use (strategy_engine SE:999).
bool is_tradable_source(QuoteSource s) noexcept;

// M4-Fix-2 P1-13 / P1-14: the quote-level trigger grade of a live / sim US print - a real exchange print (stream tick or
// verified snapshot) of the regular session (rth_session_ready, no extended-hours session), fresh, not halted, not a
// trial match, not an override / display-only quote, price > 0.  Session / account rules live in engine bot_rules.
[[nodiscard]] bool quote_trigger_grade(const Quote& q) noexcept;

// round((a - b) / b * 100, 2) as Ratio (0 when b <= 0), exact half-even on the rational value.
core::Ratio pct_change(core::Px a, core::Px b);
// Python round(x, 2) of a Px (half-even on the exact decimal value).
core::Px r2(core::Px p);

struct SplitEvent {
    std::string date;     // market-local YYYY-MM-DD
    core::Ratio ratio;    // numerator / denominator (4:1 -> 4, 1:10 -> 0.1), 8 decimals
};

// free_market_data.sanitize_kbars (the M2 storage port): time must be 10 chars, OHLC > 0, high/low widened,
// dedupe (last wins), sorted.
using storage::sanitize_kbars;

// free_market_data._bars_overlap_consistent: the last 12 overlapping dates must agree within tol_bp basis points
// (tol 0.005 -> 50 bp, 0.02 -> 200 bp) on |old / new - 1|; empty or no overlap -> true.
bool bars_overlap_consistent(const std::vector<KBar>& old_bars, const std::vector<KBar>& new_bars, std::int64_t tol_bp);

}  // namespace gt::feeds
