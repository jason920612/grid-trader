// GridTrader route C - M4-C1 custom-ETF rebasing and valuation (see etf_rebase.hpp).
#include "engine/etf/etf_replay.hpp"
#include "engine/etf/etf_rebase.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "storage/codec_etf.hpp"

#include <algorithm>
#include <set>

namespace gt::engine::etf {
namespace {

std::string join(std::vector<std::string> v, const char* sep, bool sort) {
    if (sort) {
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
    }
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (i > 0) out += sep;
        out += v[i];
    }
    return out;
}

bool usable(EngineContext& ctx, const QuoteMap& quotes, const std::string& sym) {
    const auto it = quotes.find(sym);
    return it != quotes.end() && usable_nav_quote(ctx, it->second);
}

struct ValQuote {
    std::optional<feeds::Quote> q;
    bool stale{false};
};

bool valuation_stale(EngineContext& ctx, const feeds::Quote& q, std::optional<std::int64_t> age_ms) {
    constexpr std::int64_t kStaleMs = 900'000;
    if (q.is_stale) return true;
    if (age_ms && *age_ms > kStaleMs) return true;
    return q.ts_utc_ms > 0 && ctx.now_ms() - q.ts_utc_ms > kStaleMs;
}

// _resolve_valuation_quote: paper -> the fetched quote; live -> the cached stream quote first, else the fetched one.
ValQuote resolve_valuation_quote(EngineContext& ctx, const std::string& symbol, const feeds::Quote& fetched) {
    if (ctx.profile().paper) return {fetched, false};
    std::pair<std::optional<feeds::Quote>, std::optional<std::int64_t>> cached;
    try {
        cached = ctx.broker().get_cached_quote_with_age(symbol);
    } catch (const std::exception&) {
        cached = {};
    }
    if (cached.first && quote_usable_for_valuation(ctx, *cached.first)) {
        return {cached.first, valuation_stale(ctx, *cached.first, cached.second)};
    }
    if (quote_usable_for_valuation(ctx, fetched)) return {fetched, valuation_stale(ctx, fetched, std::int64_t{0})};
    return {};
}

// Weighted day change: sum(w / 100 x change_pct) rounded once to 2 dp.
Ratio weighted_pct(const WideAcc& acc) {
    // acc in 1e-16 percent^2 units: / 100 -> percent at 1e-16; 2 dp = 1e14 units of 1e-16
    return Ratio::from_raw(core::checked_mul(acc.narrow(Ratio::kScale * 100 * 1'000'000, core::Round::HalfEven), 1'000'000));
}

Ratio abs_ratio(Ratio r) { return r.is_negative() ? -r : r; }

}  // namespace

void check_live_vs_yahoo_divergence(EngineContext& ctx, const std::vector<std::string>& symbols, const QuoteMap& quotes,
                                    const std::string& action_label) {
    feeds::MarketDataProvider* md = ctx.market_data();
    if (md == nullptr) return;
    const std::string eff = effective_base_date(ctx);
    for (const auto& sym : symbols) {
        const auto it = quotes.find(sym);
        if (it == quotes.end()) continue;
        const feeds::Quote& q = it->second;
        if (!quote_usable_for_valuation(ctx, q) || q.is_override) continue;
        if (q.source == feeds::QuoteSource::Yahoo || q.source == feeds::QuoteSource::Snapshot) continue;
        const auto yq = md->latest_yahoo_quote_no_network(sym);
        if (!yq || !yq->price.is_positive()) continue;
        // account for a split already known between the two quotes' own session dates
        const std::string q_d = quote_effective_date(ctx, &q, eff);
        const std::string y_d = quote_effective_date(ctx, &*yq, eff);
        Px live = q.price;
        Px yahoo = yq->price;
        if (q_d < y_d) {
            const Ratio f = split_factor(ctx, sym, q_d, y_d);
            live = Px::from_raw(core::mul_div_or_throw(live.raw(), Ratio::kScale, f.raw(), core::Round::HalfEven));
        } else if (y_d < q_d) {
            const Ratio f = split_factor(ctx, sym, y_d, q_d);
            yahoo = Px::from_raw(core::mul_div_or_throw(yahoo.raw(), Ratio::kScale, f.raw(), core::Round::HalfEven));
        }
        const Ratio div = price_divergence(live, yahoo);
        if (div >= kSplitDivergence) {
            const std::string cur(ctx.profile().cur());
            throw EngineError("成分股 " + sym + " 即時報價 (" + cur + px2(q.price) + ") 與 Yahoo 最新價格 (" + cur + px2(yq->price) +
                              ") 差距達 " + core::format_scaled_fixed(div.raw(), Ratio::kDecimals, 2, core::Round::HalfEven) +
                              " 倍（疑似尚未同步拆合股事件或報價異常），為避免毀損歷史淨值暫時禁止" + action_label);
        }
    }
}

bool rebase_nav(EngineContext& ctx, storage::CustomEtf& etf, const QuoteMap& quotes,
                const std::vector<storage::EtfConstituent>* new_constituents, bool require_all_quotes) {
    const auto& target = new_constituents != nullptr ? *new_constituents : etf.constituents;
    const std::string eff = effective_base_date(ctx);
    const auto base_of = [&](const std::string& s) {
        const auto it = etf.base_prices.find(s);
        return it == etf.base_prices.end() ? Px{} : it->second;
    };
    std::vector<std::string> missing_old, missing_new, unverified;
    for (const auto& c : etf.constituents) {
        if (base_of(c.symbol).is_positive() && !usable(ctx, quotes, c.symbol)) missing_old.push_back(c.symbol);
    }
    for (const auto& c : target) {
        if (!usable(ctx, quotes, c.symbol)) missing_new.push_back(c.symbol);
    }
    for (const auto& c : etf.constituents) {
        if (!base_of(c.symbol).is_positive() ||
            std::find(missing_old.begin(), missing_old.end(), c.symbol) != missing_old.end()) {
            continue;
        }
        const auto it = quotes.find(c.symbol);
        const std::string q_d = it != quotes.end() ? quote_effective_date(ctx, &it->second, eff) : eff;
        if (!split_adjusted_base(ctx, etf, c.symbol, q_d).verified) unverified.push_back(c.symbol);
    }
    const bool has_history = !etf.base_prices.empty() ||
                             core::max_of(etf.base_nav - Px::from_units(100), Px::from_units(100) - etf.base_nav) > Px::from_raw(10);
    const bool structural = require_all_quotes || (has_history && new_constituents != nullptr);
    const auto seed = [&](bool only_usable) {
        std::map<std::string, Px> bp;
        std::map<std::string, std::string> bpd, bps;
        for (const auto& c : target) {
            const auto it = quotes.find(c.symbol);
            if (it == quotes.end() || (only_usable && !usable_nav_quote(ctx, it->second))) continue;
            bp[c.symbol] = it->second.price;
            bpd[c.symbol] = quote_effective_date(ctx, &it->second, eff);
            bps[c.symbol] = classify_base_source(&it->second);
        }
        std::string min_d;
        for (const auto& [s, d] : bpd) {
            if (min_d.empty() || d < min_d) min_d = d;
        }
        etf.base_prices = std::move(bp);
        etf.base_prices_dates = std::move(bpd);
        etf.base_prices_sources = std::move(bps);
        etf.base_prices_date = min_d;
        etf.base_prices_date_inferred = false;
    };
    if (require_all_quotes && (!missing_old.empty() || !missing_new.empty())) {
        if (has_history) {
            std::vector<std::string> bad = missing_old;
            bad.insert(bad.end(), missing_new.begin(), missing_new.end());
            throw EngineError("成分股 " + join(bad, ", ", true) +
                              " 目前缺乏即時或歷史收盤報價，為避免洗掉歷史績效暫時禁止調整權重，請待報價恢復後再修改");
        }
        seed(true);  // no history yet (base 100, no base prices): unquoted symbols simply stay unanchored
        return true;
    }
    if (!unverified.empty()) {
        if (structural) {
            const std::string wait_src = ctx.market() == core::Market::TW ? "合約參考價與企業行動檢查完成" : "Yahoo 行情恢復";
            throw EngineError("成分股 " + join(unverified, ", ", true) +
                              " 尚未完成最新交易日拆合股驗證，為避免毀損歷史淨值暫時禁止調整權重，請待" + wait_src + "後再修改");
        }
        return false;
    }
    if (!missing_old.empty() || !missing_new.empty()) return false;
    if (structural && !ctx.profile().paper && ctx.market() != core::Market::TW) {
        std::vector<std::string> check_syms = constituent_symbols(etf);
        for (const auto& c : target) {
            if (std::find(check_syms.begin(), check_syms.end(), c.symbol) == check_syms.end()) check_syms.push_back(c.symbol);
        }
        check_live_vs_yahoo_divergence(ctx, check_syms, quotes, "調整權重");
    }
    const NavEval cur = evaluate_virtual_nav(ctx, etf, quotes);
    const bool missing_bp_only = !cur.missing.empty() && cur.unverified.empty() &&
                                 std::all_of(cur.missing.begin(), cur.missing.end(), [&](const std::string& s) { return !base_of(s).is_positive(); });
    if (cur.held && has_history && !missing_bp_only) {
        if (structural) throw EngineError("目前虛擬淨值尚未通過報價與拆合股驗證，為避免毀損歷史淨值暫時禁止調整權重");
        return false;
    }
    seed(false);
    if (etf.base_prices_date.empty()) etf.base_prices_date = eff;
    etf.base_nav = cur.nav;
    return true;
}

EtfValuation value_etf(EngineContext& ctx, const storage::CustomEtf& etf, const QuoteMap* quotes, const NavEval* pre_nav) {
    EtfValuation v;
    const auto open = reserved_orders(ctx, etf.id);
    v.has_unclear_orders = has_unclear_orders(ctx, etf.id, open);
    std::map<std::string, std::int64_t> open_by_sym;
    for (const auto& o : open) {
        ++open_by_sym[upper_strip(o.symbol)];
        if (o.status == core::OrderStatus::PendingSubmit || o.status == core::OrderStatus::Unknown ||
            o.status == core::OrderStatus::NeedsReview) {
            ++v.needs_review;
        }
    }
    QuoteMap fetched_missing;
    if (quotes == nullptr) {
        fetched_missing = fetch_quotes(ctx, constituent_symbols(etf));
    } else {
        std::vector<std::string> missing_syms;
        for (const auto& c : etf.constituents) {
            if (quotes->count(c.symbol) == 0) missing_syms.push_back(c.symbol);
        }
        if (!missing_syms.empty()) fetched_missing = fetch_quotes(ctx, missing_syms);
    }
    QuoteMap resolved;
    WideAcc day;
    for (const auto& c : etf.constituents) {
        feeds::Quote q;
        if (quotes != nullptr && quotes->count(c.symbol) != 0) {
            q = quotes->at(c.symbol);
        } else if (const auto it = fetched_missing.find(c.symbol); it != fetched_missing.end()) {
            q = it->second;
        } else {
            q.symbol = c.symbol;
            q.is_stale = true;
            q.source = feeds::QuoteSource::Snapshot;
        }
        resolved[c.symbol] = q;
        ConstituentValue r;
        r.symbol = c.symbol;
        r.shares = c.shares;
        r.cost = c.shares.is_positive() ? r2(c.total_cost_basis) : Money{};
        const ValQuote vq = resolve_valuation_quote(ctx, c.symbol, q);
        const bool no_live = !ctx.profile().paper && !vq.q;
        const feeds::Quote& disp = (c.shares.is_positive() && vq.q) ? *vq.q : q;
        if (c.shares.is_positive() && no_live) {
            r.market_value = r.cost.is_positive() ? r.cost : notional_2dp(c.avg_cost, c.shares);
            v.uses_cost_fallback = true;
        } else {
            const feeds::Quote& eff_q = vq.q ? *vq.q : q;
            r.market_value = notional_2dp(eff_q.price, c.shares);
            if (c.shares.is_positive() && !ctx.profile().paper) {
                if (vq.stale) v.valuation_stale = true;
                if (eff_q.ts_utc_ms > 0) {
                    const std::string ts = core::format_iso_utc(eff_q.ts_utc_ms);
                    if (!v.valuation_as_of || ts < *v.valuation_as_of) v.valuation_as_of = ts;
                }
            }
        }
        r.unrealized = c.shares.is_positive() ? r2(r.market_value - r.cost) : Money{};
        r.unrealized_pct = pct_of(r.unrealized, r.cost);
        if (!no_live) {
            r.current_price = disp.price;
            r.change_pct = disp.change_pct;
            day.add_product(c.target_weight_pct.raw(), disp.change_pct.raw());
        }
        r.quote_unavailable = no_live;
        r.is_stale = no_live ? true : ((c.shares.is_positive() && vq.q) ? vq.stale : q.is_stale);
        r.is_override = !no_live && disp.is_override;
        r.free_sell_shares = free_sell_shares(ctx, etf, c.symbol);
        r.open_orders = open_by_sym[c.symbol];
        v.total_market_value = v.total_market_value + r.market_value;
        v.total_cost = v.total_cost + r.cost;
        v.total_shares = v.total_shares + c.shares;
        v.rows.push_back(std::move(r));
    }
    v.total_market_value = r2(v.total_market_value);
    v.total_cost = r2(v.total_cost);
    v.unrealized = v.total_shares.is_positive() ? r2(v.total_market_value - v.total_cost) : Money{};
    v.unrealized_pct = pct_of(v.unrealized, v.total_cost);
    v.day_change_pct = weighted_pct(day);
    v.nav = pre_nav != nullptr ? *pre_nav : evaluate_virtual_nav(ctx, etf, resolved);
    if (pre_nav == nullptr) {
        if (feeds::MarketDataProvider* md = ctx.market_data(); md != nullptr && !v.nav.unverified.empty()) {
            md->sync_splits(v.nav.unverified, effective_base_date(ctx), false, true);
        }
    }
    if (!v.nav.unverified.empty()) {
        v.nav_unverified_reason = "成分股 " + join(v.nav.unverified, ", ", true) + " 尚未完成最新交易日拆合股驗證，淨值暫維持上次基準";
    } else if (!v.nav.missing.empty()) {
        std::vector<std::string> live_missing;
        for (const auto& s : v.nav.missing) {
            const auto it = etf.base_prices.find(s);
            if (it != etf.base_prices.end() && it->second.is_positive()) live_missing.push_back(s);
        }
        v.nav_unverified_reason = !live_missing.empty()
                                      ? "成分股 " + join(live_missing, ", ", true) + " 缺乏即時或歷史報價，淨值暫維持上次基準"
                                      : "成分股 " + join(v.nav.missing, ", ", true) + " 尚未建立基準價，待行情完整後將自動補齊基準";
    }
    for (std::size_t i = 0; i < v.rows.size(); ++i) {
        auto& r = v.rows[i];
        if (!v.total_market_value.is_positive()) continue;
        r.actual_weight_pct = pct_of(r.market_value, v.total_market_value);
        r.drift_pct = r.actual_weight_pct - etf.constituents[i].target_weight_pct;
        v.max_abs_drift_pct = core::max_of(v.max_abs_drift_pct, abs_ratio(r.drift_pct));
    }
    v.open_orders = static_cast<std::int64_t>(open.size());
    v.queued_comps = static_cast<std::int64_t>(active_comps(ctx, etf.id).size());
    return v;
}

Json enrich_custom_etf(EngineContext& ctx, const storage::CustomEtf& etf, const QuoteMap* quotes, const NavEval* pre_nav) {
    const EtfValuation v = value_etf(ctx, etf, quotes, pre_nav);
    Json out = storage::codec::encode_custom_etf(etf);
    Json rows = Json::array();
    for (std::size_t i = 0; i < v.rows.size(); ++i) {
        const auto& r = v.rows[i];
        Json j = storage::codec::encode_constituent(etf.constituents[i]);
        j["current_price"] = r.current_price ? px_json(*r.current_price) : Json(nullptr);
        j["change_pct"] = r.change_pct ? ratio_json(*r.change_pct) : Json(nullptr);
        j["quote_unavailable"] = r.quote_unavailable;
        j["is_stale"] = r.is_stale;
        j["is_simulated_override"] = r.is_override;
        j["market_value_usd"] = money_json(r.market_value);
        j["unrealized_pnl_usd"] = money_json(r.unrealized);
        j["unrealized_pnl_pct"] = ratio_json(r.unrealized_pct);
        j["free_sell_shares"] = r.free_sell_shares.count();
        j["open_orders_count"] = r.open_orders;
        j["actual_weight_pct"] = ratio_json(r.actual_weight_pct);
        j["drift_pct"] = ratio_json(r.drift_pct);
        rows.push_back(std::move(j));
    }
    out["constituents"] = std::move(rows);
    out["virtual_nav"] = px_json(v.nav.nav);
    out["nav_return_pct"] = px_json(v.nav.return_pct);
    out["nav_verified"] = !v.nav.held;
    out["nav_unverified_reason"] = v.nav_unverified_reason;
    out["day_change_pct"] = ratio_json(v.day_change_pct);
    out["total_shares"] = v.total_shares.count();
    out["market_value_usd"] = money_json(v.total_market_value);
    out["total_market_value_usd"] = money_json(v.total_market_value);
    out["total_cost_basis_usd"] = money_json(v.total_cost);
    out["unrealized_pnl_usd"] = money_json(v.unrealized);
    out["unrealized_pnl_pct"] = ratio_json(v.unrealized_pct);
    out["max_abs_drift_pct"] = ratio_json(v.max_abs_drift_pct);
    out["open_orders_count"] = v.open_orders;
    out["needs_review_count"] = v.needs_review;
    out["has_pending_resume"] = ctx.db().get_kv("etf_resume:" + etf.id).has_value();
    out["has_cancellable_remainder"] = cancellable_remainders(ctx, etf.id) > 0;
    out["has_unclear_orders"] = v.has_unclear_orders;
    out["queued_comps_count"] = v.queued_comps;
    out["valuation_uses_cost_fallback"] = v.uses_cost_fallback;
    out["valuation_stale"] = v.valuation_stale;
    out["valuation_as_of"] = v.valuation_as_of ? Json(*v.valuation_as_of) : Json(nullptr);
    return out;
}

}  // namespace gt::engine::etf
