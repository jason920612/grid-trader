// GridTrader route C - M4-C1 custom-ETF synthetic NAV (see etf_nav.hpp).
#include "engine/etf/etf_nav.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/corp_action_check.hpp"
#include "market/session_tw.hpp"
#include "market/session_us.hpp"

#include <algorithm>

namespace gt::engine::etf {
namespace {

constexpr std::int64_t kRelScale = 1'000'000'000'000;  // price relatives carried at 1e-12

// price / base as a 1e-12 scaled integer (base > 0).
std::int64_t relative(Px price, Px base) { return core::mul_div_or_throw(price.raw(), kRelScale, base.raw(), core::Round::HalfEven); }

bool is_real_market_source(feeds::QuoteSource s) noexcept {
    switch (s) {
        case feeds::QuoteSource::ShioajiUs:
        case feeds::QuoteSource::ShioajiTw:
        case feeds::QuoteSource::Yahoo: return true;
        case feeds::QuoteSource::Snapshot:
        case feeds::QuoteSource::SimulatedTick:
        case feeds::QuoteSource::TwseMis: return false;
    }
    return false;
}

void sort_unique(std::vector<std::string>& v) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
}

}  // namespace

std::string effective_base_date(EngineContext& ctx, const storage::AppSettings* s) {
    const auto sess = ctx.session(s);
    return sess.effective_et_date_str.empty() ? sess.et_date_str : sess.effective_et_date_str;
}

std::string symbol_base_date(const storage::CustomEtf& etf, const std::string& symbol) {
    const std::string sym = upper_strip(symbol);
    if (const auto it = etf.base_prices_dates.find(sym); it != etf.base_prices_dates.end()) {
        const std::string d(core::text::py_strip(it->second));
        if (!d.empty()) return d;
    }
    return std::string(core::text::py_strip(etf.base_prices_date));
}

std::string quote_effective_date(EngineContext& ctx, const feeds::Quote* q, const std::string& fallback,
                                 const storage::AppSettings* s) {
    if (q == nullptr || q->is_override || q->source == feeds::QuoteSource::Snapshot) return fallback;
    std::string parsed;
    if (q->ts_utc_ms > 0) {
        parsed = ctx.market() == core::Market::TW ? market::effective_market_tw_date(q->ts_utc_ms, *ctx.calendar())
                                                  : market::quote_trade_et_date_from_iso(core::format_iso_utc(q->ts_utc_ms));
    }
    if (q->source == feeds::QuoteSource::Yahoo) {
        const std::string thru(core::text::py_strip(q->split_adjusted_through_date));
        if (!thru.empty() && (parsed.empty() || thru > parsed)) parsed = thru;
    }
    if (parsed.empty()) return fallback;
    std::string cal = ctx.session(s).et_date_str;
    if (cal.empty()) cal = fallback;
    if (!cal.empty() && parsed > cal) return cal;
    return parsed;
}

std::string classify_base_source(const feeds::Quote* q) {
    if (q == nullptr) return "snapshot";
    if (q->is_override) return "override";
    if (is_real_market_source(q->source)) return std::string(feeds::to_string(q->source));
    return "snapshot";
}

bool usable_nav_quote(EngineContext& ctx, const feeds::Quote& q) {
    if (!ctx.profile().paper || !q.is_stale) return quote_usable_for_valuation(ctx, q);
    // Offline paper baskets use catalog prices as their NAV anchors. Keep the
    // stale flag on the quote and never promote a stale market print.
    const auto* md = ctx.market_data();
    return md && !md->enable_live() && q.source == feeds::QuoteSource::Snapshot &&
           q.origin == feeds::QuoteOrigin::PaperSim && q.price.is_positive() && !q.is_halted && !q.is_simtrade;
}

bool require_split_verification(EngineContext& ctx) {
    const feeds::MarketDataProvider* md = ctx.market_data();
    return !ctx.profile().paper || (md != nullptr && md->enable_live());
}

Ratio split_factor(EngineContext& ctx, const std::string& symbol, const std::string& since, const std::string& until,
                   const storage::AppSettings* s) {
    feeds::MarketDataProvider* md = ctx.market_data();
    if (md == nullptr || since.empty()) return Ratio::from_units(1);
    return md->split_factor_checked(symbol, since, effective_base_date(ctx, s), until, false).factor;
}

SplitAdjusted split_adjusted_base(EngineContext& ctx, const storage::CustomEtf& etf, const std::string& symbol,
                                  const std::string& until, const storage::AppSettings* s) {
    SplitAdjusted out;
    const auto it = etf.base_prices.find(symbol);
    const Px raw = it == etf.base_prices.end() ? Px{} : it->second;
    if (!raw.is_positive()) return out;  // (0, 1, verified)
    const std::string since = symbol_base_date(etf, symbol);
    if (since.empty()) {
        out.price = raw;
        out.verified = false;  // no base date: the split history cannot be checked
        return out;
    }
    const std::string req = effective_base_date(ctx, s);
    const bool require = require_split_verification(ctx);
    if (feeds::MarketDataProvider* md = ctx.market_data(); md != nullptr) {
        const auto chk = md->split_factor_checked(symbol, since, req, until, require);
        out.factor = chk.factor;
        out.verified = chk.verified;
    } else {
        // audit P0-3: no provider = no split history at all - only the base session itself (or a pure paper sandbox)
        // is verified; a real account fails CLOSED instead of reading "no split" into a post-split price
        const std::string target = until.empty() ? req : std::min(until, req);
        out.verified = since >= target || !require;
    }
    if (!out.verified && require && ctx.market() == core::Market::TW && !corp_action_unverified_today(ctx, symbol)) {
        try {
            if (const auto ref = ctx.broker().get_reference_price(symbol); ref && ref->is_positive()) {
                out.verified = true;
            }
        } catch (const std::exception&) {
        }
    }
    out.price = out.factor == Ratio::from_units(1)
                    ? raw
                    : Px::from_raw(core::mul_div_or_throw(raw.raw(), Ratio::kScale, out.factor.raw(), core::Round::HalfEven));
    return out;
}

Ratio price_divergence(Px a, Px b) {
    if (!a.is_positive() || !b.is_positive()) return Ratio::from_units(1);
    const Px hi = a < b ? b : a;
    const Px lo = a < b ? a : b;
    return Ratio::from_raw(core::mul_div_or_throw(hi.raw(), Ratio::kScale, lo.raw(), core::Round::HalfEven));
}

Ratio live_vs_yahoo_divergence(EngineContext& ctx, const std::string& symbol, const feeds::Quote& q, const feeds::Quote& yq,
                               const std::string& eff_date, const storage::AppSettings* s) {
    // a split already known between the two quotes' own session dates is applied first
    const std::string q_d = quote_effective_date(ctx, &q, eff_date, s);
    const std::string y_d = quote_effective_date(ctx, &yq, eff_date, s);
    Px live = q.price;
    Px yahoo = yq.price;
    if (q_d < y_d) {
        const Ratio f = split_factor(ctx, symbol, q_d, y_d, s);
        live = Px::from_raw(core::mul_div_or_throw(live.raw(), Ratio::kScale, f.raw(), core::Round::HalfEven));
    } else if (y_d < q_d) {
        const Ratio f = split_factor(ctx, symbol, y_d, q_d, s);
        yahoo = Px::from_raw(core::mul_div_or_throw(yahoo.raw(), Ratio::kScale, f.raw(), core::Round::HalfEven));
    }
    return price_divergence(live, yahoo);
}

NavEval evaluate_virtual_nav(EngineContext& ctx, const storage::CustomEtf& etf, const QuoteMap& quotes,
                             const std::set<std::string>& bypass_removed, const storage::AppSettings* s) {
    const std::string req_d = effective_base_date(ctx, s);
    WideAcc ratio_sum;
    std::int64_t weight_sum = 0;
    std::vector<std::string> missing_quote, missing_base, unverified;
    const auto add = [&](Ratio w, std::int64_t rel) {
        ratio_sum.add_product(w.raw(), rel);
        weight_sum = core::checked_add(weight_sum, w.raw());
    };
    for (const auto& c : etf.constituents) {
        const auto bp = etf.base_prices.find(c.symbol);
        const Px raw = bp == etf.base_prices.end() ? Px{} : bp->second;
        const auto qit = quotes.find(c.symbol);
        const feeds::Quote* q = qit == quotes.end() ? nullptr : &qit->second;
        if (!raw.is_positive()) {
            if (bypass_removed.count(c.symbol) == 0) {
                // Phase 11 R3 P2-A: unanchored constituents count as a neutral 1.0x at their full target weight
                missing_base.push_back(c.symbol);
                add(c.target_weight_pct, kRelScale);
            }
            continue;
        }
        if (bypass_removed.count(c.symbol) != 0) {
            // R5-P2-1: confirmed removal - a real market print if one survives, else the stored base (neutral 1.0x)
            if (q != nullptr && q->price.is_positive() && !q->is_override && is_real_market_source(q->source)) {
                const auto adj = split_adjusted_base(ctx, etf, c.symbol, quote_effective_date(ctx, q, req_d, s), s);
                if (adj.price.is_positive()) add(c.target_weight_pct, relative(q->price, adj.price));
            } else {
                add(c.target_weight_pct, kRelScale);
            }
            continue;
        }
        if (q == nullptr || !usable_nav_quote(ctx, *q)) {
            missing_quote.push_back(c.symbol);
            if (!split_adjusted_base(ctx, etf, c.symbol, {}, s).verified) unverified.push_back(c.symbol);
            continue;
        }
        const std::string q_d = quote_effective_date(ctx, q, req_d, s);
        const auto adj = split_adjusted_base(ctx, etf, c.symbol, q_d, s);
        if (!adj.verified) {
            unverified.push_back(c.symbol);
        } else if (ctx.market() != core::Market::TW && q_d > req_d && !q->is_override && q->source != feeds::QuoteSource::Yahoo &&
                   q->source != feeds::QuoteSource::Snapshot) {
            // R6-P2-1: a pre-market print dated after the effective date vs Yahoo's latest real print (no network);
            // audit P0-3: a MISSING cross-check fails closed whenever split verification is required
            const auto yq = ctx.market_data() != nullptr ? ctx.market_data()->latest_yahoo_quote_no_network(c.symbol)
                                                         : std::optional<feeds::Quote>{};
            if (!yq || !yq->price.is_positive()) {
                if (require_split_verification(ctx)) unverified.push_back(c.symbol);
            } else if (live_vs_yahoo_divergence(ctx, c.symbol, *q, *yq, req_d, s) >= kSplitDivergence) {
                unverified.push_back(c.symbol);
            }
        }
        if (adj.price.is_positive()) add(c.target_weight_pct, relative(q->price, adj.price));
    }
    NavEval out;
    const Px saved = r2(etf.base_nav);
    if (!missing_quote.empty() || !unverified.empty()) {
        out.nav = saved;
        out.return_pct = r2(saved - Px::from_units(100));
        out.held = true;
        out.missing = std::move(missing_quote);
        out.unverified = std::move(unverified);
        sort_unique(out.unverified);
        return out;
    }
    if (weight_sum <= 0) {
        // Phase 11 P2-3 Case A: nothing is anchored to a real market price
        out.nav = saved;
        out.return_pct = r2(saved - Px::from_units(100));
        out.held = true;
        out.missing = missing_base.empty() ? constituent_symbols(etf) : std::move(missing_base);
        return out;
    }
    // sum(w x rel) at w-units (one rounding of the 1e-12 relatives), then base_nav x S / W at cents (one rounding)
    const std::int64_t s_units = ratio_sum.narrow(kRelScale, core::Round::HalfEven);
    const std::int64_t cents = core::mul_div_or_throw(etf.base_nav.raw(), s_units, core::checked_mul(weight_sum, 100),
                                                      core::Round::HalfEven);
    out.nav = Px::from_raw(core::checked_mul(cents, 100));
    out.return_pct = out.nav - Px::from_units(100);
    if (!missing_base.empty()) {
        out.held = true;  // Phase 11 R2 P2-A: partially anchored ETFs never report a verified NAV
        out.missing = std::move(missing_base);
    }
    return out;
}

}  // namespace gt::engine::etf
