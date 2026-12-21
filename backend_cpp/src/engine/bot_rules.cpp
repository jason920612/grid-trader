// GridTrader route C - M4-B shared grid-bot rules (see bot_rules.hpp).
#include "engine/bot_rules.hpp"

#include "broker/quote_safety.hpp"
#include "core/civil_time.hpp"
#include "engine/bot_legs.hpp"
#include "engine/reservations.hpp"
#include "market/lot.hpp"

#include <algorithm>

namespace gt::engine {

using core::OrderStatus;

bool bot_transition(storage::BotConfig& b, core::BotStatus to) noexcept {
    if (!core::can_transition(b.status, to)) return false;
    b.status = to;
    return true;
}

void comp_transition(storage::QueuedCompensationOrder& c, core::CompStatus to) {
    if (!core::can_transition(c.status, to)) {
        throw IllegalTransition("compensation " + c.id + ": illegal status transition " + std::string(core::to_string(c.status)) +
                                " -> " + std::string(core::to_string(to)));
    }
    c.status = to;
}

bool is_unclear(OrderStatus s) noexcept {
    switch (s) {
        case OrderStatus::PendingSubmit:
        case OrderStatus::Unknown:
        case OrderStatus::NeedsReview:
        case OrderStatus::CancelPending: return true;
        case OrderStatus::Submitted:
        case OrderStatus::PartiallyFilled:
        case OrderStatus::Filled:
        case OrderStatus::Cancelled:
        case OrderStatus::Rejected:
        case OrderStatus::Expired: return false;
    }
    return true;
}

bool any_unclear(const std::vector<storage::OrderRecord>& orders) noexcept {
    return std::any_of(orders.begin(), orders.end(), [](const auto& o) { return is_unclear(o.status); });
}

bool bot_paused(const storage::BotConfig& b) noexcept { return b.is_paused || b.status == core::BotStatus::Paused; }

bool is_exit_only_cooldown(const storage::BotConfig& b) noexcept {
    return bot_paused(b) && b.pause_reason.value_or("") == "auto_reject_cooldown";
}

bool is_classic_grid_wait_edit_exit_eligible(const storage::BotConfig& b) noexcept {
    return bot_paused(b) && b.strategy_type == storage::StrategyType::ClassicGrid && b.classic_grid &&
           b.pause_reason.value_or("") == "classic_grid_edit_wait_cancel" &&
           (b.total_shares.is_positive() || b.classic_grid->exit_active);
}

bool iso_in_future(EngineContext& ctx, const std::optional<std::string>& iso) {
    if (!iso || iso->empty()) return false;
    const auto t = core::parse_iso8601_utc_ms(*iso, core::NaiveTz::Utc);
    return t && ctx.now_ms() < *t;
}

bool in_buy_backoff(EngineContext& ctx, const storage::BotConfig& b) { return iso_in_future(ctx, b.reject_backoff_until); }
bool in_sell_backoff(EngineContext& ctx, const storage::BotConfig& b) { return iso_in_future(ctx, b.sell_reject_backoff_until); }

bool on_user_hold(const std::optional<std::string>& hold_date, const market::MarketSessionInfo& s) {
    return hold_date && !hold_date->empty() && !s.et_date_str.empty() && s.et_date_str <= *hold_date;
}

void clear_user_holds(storage::BotConfig& b) {
    for (auto& tr : b.tranches) {
        tr.user_hold_date.reset();
        for (auto& l : tr.etf_legs) l.user_hold_date.reset();
    }
    for (auto& t : b.tp_tiers) {
        t.user_hold_date.reset();
        for (auto& l : t.etf_legs) l.user_hold_date.reset();
    }
}

bool reset_tier3_reprice_state(storage::BotConfig& b, bool clear_attempts, bool preserve_anchor) {
    bool changed = false;
    for (auto& t : b.tp_tiers) {
        if (t.tier != 3) continue;
        if (t.pending_reprice) {
            t.pending_reprice = false;
            changed = true;
        }
        if (!clear_attempts) continue;
        if (t.reprice_attempts != 0 || t.reprice_cooldown_until) {
            t.reprice_attempts = 0;
            t.reprice_cooldown_until.reset();
            changed = true;
        }
        if (!preserve_anchor && (t.reprice_anchor_price || t.reprice_et_date)) {
            t.reprice_anchor_price.reset();
            t.reprice_et_date.reset();
            changed = true;
        }
    }
    return changed;
}

Px mul_px(Px p, std::int64_t num, std::int64_t den, core::Round mode) {
    return Px::from_raw(core::mul_div_or_throw(p.raw(), num, den, mode));
}

Px scale_pct(Px p, Ratio pct, bool up, core::Round mode) {
    constexpr std::int64_t k100 = 100 * Ratio::kScale;
    const std::int64_t num = up ? core::checked_add(k100, pct.raw()) : core::checked_sub(k100, pct.raw());
    return mul_px(p, num, k100, mode);
}

Px stop_line(const storage::BotConfig& b) {
    return r2(scale_pct(b.trailing_high_price, b.trailing_stop_pct, false, core::Round::HalfEven));
}

Ratio pct_diff_2dp(Px a, Px b) {
    if (!b.is_positive()) return Ratio{};
    // (a - b) / b x 100 in Ratio raw units, rounded to 2 dp: raw = (a - b) x 100 x 1e8 / b, then to 1e6 granularity
    const std::int64_t hundredths = core::mul_div_or_throw((a - b).raw(), 10'000, b.raw(), core::Round::HalfEven);
    return Ratio::from_raw(core::checked_mul(hundredths, 1'000'000));
}

Shares remaining_tier_shares(EngineContext& ctx, const storage::BotConfig& bot, const storage::TakeProfitTierState& t,
                             const std::string& exclude_order_id) {
    Shares open_unfilled;
    for (const auto& o : open_tier_sell_orders(ctx, bot, t.tier, true)) {
        if (o.id != exclude_order_id) open_unfilled = open_unfilled + reserved_quantity(ctx, o);
    }
    return max_shares(t.planned_shares - t.filled_shares - open_unfilled, Shares{});
}

bool has_queued_comp_for_leg(EngineContext& ctx, const std::string& bot_id, core::Action action, storage::LegType leg_type,
                             std::int64_t leg_index) {
    for (const char* st : {"queued", "processing", "resting_limit"}) {
        for (const auto& c : ctx.db().list_compensation_orders(std::string(st))) {
            if (c.bot_id.value_or("") == bot_id && c.action == action && c.leg_type == leg_type && c.leg_index == leg_index) return true;
        }
    }
    return false;
}

std::vector<Shares> tw_legs(EngineContext& ctx, Shares qty, bool allow_odd) {
    std::vector<Shares> out;
    if (!qty.is_positive()) return out;
    if (ctx.market() != core::Market::TW) {
        out.push_back(qty);
        return out;
    }
    for (const auto& leg : market::split_tw_common_odd(qty)) {
        if (allow_odd || leg.lot == core::OrderLot::Common) out.push_back(leg.quantity);
    }
    return out;
}

Shares first_leg_qty(EngineContext& ctx, Shares qty) {
    if (!qty.is_positive()) return Shares{};
    return ctx.market() == core::Market::TW ? market::snap_tw_order_qty(qty) : qty;
}

storage::TifType default_tif(EngineContext& ctx) noexcept {
    return ctx.market() == core::Market::TW ? storage::TifType::Rod : storage::TifType::Day;
}

std::optional<feeds::Quote> safe_quote(EngineContext& ctx, const std::string& symbol) {
    try {
        return ctx.broker().get_quote(symbol);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "quote_fetch_failed", {{"symbol", symbol}, {"error", std::string(e.what())}});
        return std::nullopt;
    }
}

std::string quote_market_date(EngineContext& ctx, std::int64_t ts) {
    return ctx.market() == core::Market::TW ? core::to_iso(core::to_taipei(ts).local.date) : core::to_iso(core::to_new_york(ts).local.date);
}

bool quote_tradable(EngineContext& ctx, const feeds::Quote& q, bool require_rth_ready) {
    if (q.is_halted) return false;
    if (ctx.profile().paper) return q.price.is_positive();
    if (!q.price.is_positive() || q.is_override || q.is_stale || q.display_only || !feeds::is_tradable_source(q.source)) return false;
    if (require_rth_ready && (!q.rth_session_ready || !broker::quote_source_time_valid(q.ts_utc_ms, ctx.now_ms()))) return false;
    if (require_rth_ready && ctx.market() == core::Market::US) {
        // M5-Fix P1-E + P1-02: US live/sim RTH NEVER trades on Yahoo fallback, extended prints, or non-trigger-grade quotes.
        if (q.source != feeds::QuoteSource::ShioajiUs) return false;
        if (q.extended_session != feeds::ExtendedSession::None) return false;
        if (!feeds::quote_trigger_grade(q)) return false;
        if (ctx.now_ms() - q.ts_utc_ms > core::kMsPerMinute) return false;
    } else if (require_rth_ready) {
        // Both the broker and TW Yahoo fallback must have printed during today's session.
        const std::string today = ctx.session().et_date_str;
        if (today.empty() || quote_market_date(ctx, q.ts_utc_ms) != today) return false;
    }
    return true;
}

std::int64_t tw_quote_max_age_ms(EngineContext& ctx, const std::string& sym, const market::MarketSessionInfo& s) {
    constexpr std::int64_t kBaseMaxAgeMs = 15 * core::kMsPerMinute;
    if (ctx.market() != core::Market::TW || !s.is_rth || sym.empty()) return kBaseMaxAgeMs;
    try {
        if (const auto disp = ctx.broker().get_disposition_info(sym);
            disp && !disp->status_unknown && disp->match_interval_min > 0) {
            const std::int64_t mins = std::min<std::int64_t>(disp->match_interval_min, 60) + 5;
            return std::max(kBaseMaxAgeMs, core::checked_mul(mins, core::kMsPerMinute));
        }
    } catch (const std::exception&) {
    }
    return kBaseMaxAgeMs;
}

bool quote_exit_tradable(EngineContext& ctx, const feeds::Quote& q, const market::MarketSessionInfo& s) {
    std::int64_t max_age = 15 * core::kMsPerMinute;
    if (!ctx.profile().paper) {
        const std::int64_t now = ctx.now_ms();
        if (q.ts_utc_ms <= 0 || q.ts_utc_ms - now > core::kMsPerMinute) return false;
        if (now - q.ts_utc_ms > max_age) {
            max_age = tw_quote_max_age_ms(ctx, q.symbol, s);  // NEW-P3-1: only query disposition when > 15m
            if (now - q.ts_utc_ms > max_age) return false;
        }
    }
    if (quote_tradable(ctx, q, s.is_rth)) return true;
    if (ctx.profile().paper || !s.is_rth) return false;
    // V-P1-11 + P1-02/P1-04: NEVER bypass display_only, Synthetic, simtrade, extended, or future-ts quotes.
    if (q.is_halted || q.is_override || q.display_only || q.is_simtrade || q.origin == feeds::QuoteOrigin::Synthetic ||
        q.extended_session != feeds::ExtendedSession::None || !q.price.is_positive()) {
        return false;
    }
    if (!s.et_date_str.empty() && quote_market_date(ctx, q.ts_utc_ms) != s.et_date_str) return false;
    if (ctx.market() == core::Market::US) {
        if (q.source != feeds::QuoteSource::ShioajiUs || !feeds::origin_trigger_grade(q.origin)) return false;
    } else if (q.source != feeds::QuoteSource::ShioajiTw) {
        return false;
    }
    const bool tw_disp_open = ctx.market() == core::Market::TW && max_age > 15 * core::kMsPerMinute && q.tw_rth_open_observed;
    if (!q.rth_session_ready && !tw_disp_open) {
        if (ctx.market() != core::Market::TW) return false;
        // Only the exact exchange limit can represent a locked book.
        bool locked_at_band = false;
        try {
            const auto [ld, lu] = ctx.broker().get_price_limits(q.symbol);
            locked_at_band = (q.tw_limit_down_locked && ld && q.price == *ld) ||
                             (q.tw_limit_up_locked && lu && q.price == *lu);
        } catch (const std::exception&) {
            locked_at_band = false;
        }
        if (!locked_at_band) return false;
    }
    std::optional<broker::QuoteLiveness> live;
    try {
        live = ctx.broker().quote_liveness(q.symbol);
    } catch (const std::exception&) {
        live.reset();
    }
    return live && live->stream_alive && live->symbol_session_today;
}

bool quote_usable_for_valuation(EngineContext& ctx, const feeds::Quote& q) {
    if (!q.price.is_positive() || q.is_halted || q.is_simtrade) return false;
    if (ctx.profile().paper) return true;
    if (q.is_override || q.display_only) return false;
    if (q.is_stale && !us_thin_rth_tradable(ctx, q, ctx.session())) return false;
    return feeds::is_tradable_source(q.source) || q.source == feeds::QuoteSource::TwseMis;
}

bool quote_usable_for_offhours(EngineContext& ctx, const feeds::Quote& q) {
    if (!q.price.is_positive() || q.is_halted) return false;
    if (ctx.profile().paper) return true;
    return !q.is_override && !q.display_only && feeds::is_tradable_source(q.source);
}

bool us_rth_trigger_ok(EngineContext& ctx, const feeds::Quote& q, const market::MarketSessionInfo& s) {
    const storage::AppSettings st = ctx.settings();
    if (ctx.must_queue_for_rth(s, st)) return false;  // closed / pre-market / after-hours / overnight: never fires
    if (ctx.profile().paper) return q.price.is_positive() && !q.is_halted;
    // M5-Fix P1-E: a live / sim US trigger fires ONLY on the broker's own print (Shioaji US stream tick / verified
    // snapshot).  A Yahoo / static fallback - what the adapter serves when quote.snapshots fails - never moves one,
    // however fresh it looks (it may be minutes old and is not the account's market data).
    if (q.source != feeds::QuoteSource::ShioajiUs) return false;
    if (!s.is_rth || !s.can_execute_rth_now) return false;
    if (q.extended_session != feeds::ExtendedSession::None) return false;  // an extended-hours print never triggers
    // M4-Fix-2 P1-13 / P1-14: a real exchange print (stream tick / verified fresh snapshot), RTH-ready, not stale /
    // halted / a trial match - an Unknown-origin (default) quote is never trigger-grade
    if (!feeds::quote_trigger_grade(q)) return false;
    return quote_tradable(ctx, q, true);
}

bool us_live_trigger_gated(EngineContext& ctx) { return ctx.market() == core::Market::US && !ctx.profile().paper; }

bool us_trigger_grade(EngineContext& ctx, const feeds::Quote& q, const market::MarketSessionInfo& s) {
    return !us_live_trigger_gated(ctx) || us_rth_trigger_ok(ctx, q, s);
}

bool us_exit_trigger_ok(EngineContext& ctx, const feeds::Quote& q, const market::MarketSessionInfo& s) {
    if (us_rth_trigger_ok(ctx, q, s)) return true;
    const storage::AppSettings st = ctx.settings();
    if (ctx.must_queue_for_rth(s, st)) return false;
    if (!s.is_rth || !s.can_execute_rth_now) return false;
    return quote_exit_tradable(ctx, q, s);
}

bool us_exit_trigger_grade(EngineContext& ctx, const feeds::Quote& q, const market::MarketSessionInfo& s) {
    return !us_live_trigger_gated(ctx) || us_exit_trigger_ok(ctx, q, s);
}

bool us_buy_trigger_ok(EngineContext& ctx, const feeds::Quote& q, const market::MarketSessionInfo& s) {
    if (us_rth_trigger_ok(ctx, q, s)) return true;
    const storage::AppSettings st = ctx.settings();
    if (ctx.must_queue_for_rth(s, st)) return false;
    if (!s.is_rth || !s.can_execute_rth_now) return false;
    if (q.extended_session != feeds::ExtendedSession::None) return false;
    return quote_exit_tradable(ctx, q, s);
}

bool us_buy_trigger_grade(EngineContext& ctx, const feeds::Quote& q, const market::MarketSessionInfo& s) {
    return !us_live_trigger_gated(ctx) || us_buy_trigger_ok(ctx, q, s);
}

bool us_thin_rth_tradable(EngineContext& ctx, const feeds::Quote& q, const market::MarketSessionInfo& s) {
    if (ctx.market() != core::Market::US || !s.is_rth || !s.can_execute_rth_now) return false;
    return quote_exit_tradable(ctx, q, s);
}

std::optional<Px> tw_preopen_lmt_reference(EngineContext& ctx, const std::string& sym, const feeds::Quote& q,
                                           const market::MarketSessionInfo& s) {
    if (ctx.market() != core::Market::TW || !s.is_preopen_auction || q.is_halted || q.is_override) return std::nullopt;
    if (ctx.profile().paper) {
        if (q.price.is_positive()) return q.price;
        if (q.prev_close.is_positive()) return q.prev_close;
        return std::nullopt;
    }
    if (q.display_only || !ctx.broker().is_healthy()) return std::nullopt;
    try {
        if (const auto rp = ctx.broker().get_reference_price(sym); rp && rp->is_positive()) return *rp;
    } catch (const std::exception&) {
    }
    return std::nullopt;
}

std::optional<Px> rth_lmt_fallback_reference(EngineContext& ctx, const std::string& sym, const feeds::Quote& q,
                                             const market::MarketSessionInfo& s) {
    // D12-F2 (P1-4): decouple RTH LMT admission from per-symbol last-print age while keeping halt/display/simtrade/typhoon guards.
    if (ctx.profile().paper || !s.is_rth || !s.can_execute_rth_now) return std::nullopt;
    if (q.is_halted || q.is_override || q.display_only || q.is_simtrade || !ctx.broker().is_healthy()) return std::nullopt;
    if (ctx.market() == core::Market::TW && quote_exit_tradable(ctx, q, s)) return q.price;
    std::optional<broker::QuoteLiveness> live;
    try { live = ctx.broker().quote_liveness(sym); } catch (const std::exception&) { live.reset(); }
    try {
        if (const auto book = ctx.broker().get_best_bid_ask(sym);
            book && book->book_age_ms && *book->book_age_ms >= 0 && *book->book_age_ms <= 60'000) {
            const Px mid = broker::trading_mid(book->bid1, book->ask1);
            const bool liveness_ok = ctx.market() == core::Market::TW
                                         ? (live && live->symbol_session_today)
                                         : (live && live->stream_alive);  // NEW-P2-2: US BBO is already NY-today regular non-halted
            if (mid.is_positive() && liveness_ok) return mid;
        }
    } catch (const std::exception&) {
    }
    if (ctx.market() == core::Market::TW) {
        std::optional<broker::MarketOpenEvidence> evid;
        try { evid = ctx.broker().market_open_evidence(); } catch (const std::exception&) { evid.reset(); }
        const bool channel_open = (live && live->stream_alive) || (evid && evid->real_tick_after_open);
        if (!live || !live->symbol_session_today || !channel_open) return std::nullopt;
        try {
            (void)ctx.broker().get_price_limits(sym);  // fail-closed if today's contract is stale/missing
            if (const auto rp = ctx.broker().get_reference_price(sym); rp && rp->is_positive()) return *rp;
        } catch (const std::exception&) {
        }
    }
    return std::nullopt;
}

std::string leg_name(storage::LegType t, std::int64_t index) {
    switch (t) {
        case storage::LegType::Tranche: return "B" + std::to_string(index);
        case storage::LegType::TpTier: return "TP" + std::to_string(index);
        case storage::LegType::Spot: return "SPOT";
        case storage::LegType::ManualBot: return "MANUAL";
        case storage::LegType::CustomEtf: return "ETF";
    }
    return "?";
}

std::optional<EngineEvent> emit_throttled(EngineContext& ctx, const std::string& key, EngineEvent ev, std::int64_t throttle_ms,
                                          bool push) {
    auto& last = ctx.runtime().notify_last_mono;
    const std::int64_t now_m = ctx.mono_ms();
    const auto it = last.find(key);
    if (it != last.end() && now_m - it->second < throttle_ms) return std::nullopt;
    last[key] = now_m;
    if (push) {
        ctx.emit_and_notify(ev);
    } else {
        ctx.emit(ev);
    }
    return ev;
}

}  // namespace gt::engine
