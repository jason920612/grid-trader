// GridTrader route C - M4-C1 synthetic custom-ETF / theme K-bars (see etf_kbars.hpp).
#include "engine/etf/etf_kbars.hpp"

#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/etf/etf_nav.hpp"
#include "engine/etf/etf_rebase.hpp"
#include "engine/etf/etf_themes.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "market/feeds/market_data_provider_synth.hpp"

#include <algorithm>
#include <set>

namespace gt::engine::etf {
namespace {

using storage::KBar;
using feeds::pyfloat::Binary64;
namespace pf = feeds::pyfloat;

Binary64 fl(Px p) { return Binary64::from_decimal(p); }
Ratio cents_ratio(std::int64_t cents) { return Ratio::from_raw(core::checked_mul(cents, 1'000'000)); }

// _compute_sma_points: a float running sum (add the new close, subtract the one leaving), round(running / n, 2)
std::vector<std::pair<std::string, Px>> sma(const std::vector<KBar>& bars, std::size_t period, const std::string& min_time) {
    std::vector<std::pair<std::string, Px>> out;
    if (period == 0 || bars.size() < period) return out;
    const Binary64 n = Binary64::from_int(static_cast<std::int64_t>(period));
    Binary64 running;
    for (std::size_t i = 0; i < bars.size(); ++i) {
        running = running + fl(bars[i].close);
        if (i >= period) running = running - fl(bars[i - period].close);
        if (i + 1 >= period && (min_time.empty() || bars[i].time >= min_time)) {
            out.emplace_back(bars[i].time, pf::cents_px((running / n).round_cents()));
        }
    }
    return out;
}

std::string join(const std::vector<std::string>& v, const char* sep) {
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) out += (i > 0 ? sep : "") + v[i];
    return out;
}

Json bar_json(const KBar& b) {
    Json j = Json::object();
    j["time"] = b.time;
    j["open"] = px_json(b.open);
    j["high"] = px_json(b.high);
    j["low"] = px_json(b.low);
    j["close"] = px_json(b.close);
    j["volume"] = b.volume;
    return j;
}

Json points_json(const std::vector<std::pair<std::string, Px>>& v) {
    Json a = Json::array();
    for (const auto& [t, p] : v) {
        Json j = Json::object();
        j["time"] = t;
        j["value"] = px_json(p);
        a.push_back(std::move(j));
    }
    return a;
}

struct CustomKbars {
    SyntheticResult res;
    NavEval nav;
    Json enriched;
};

CustomKbars custom_kbars(EngineContext& ctx, const storage::CustomEtf& etf, int days) {
    const int days_clamped = std::max(15, std::min(days, 10'000));
    const int fetch_days = std::min(std::max(days_clamped + 65, 260), 450);
    SyntheticInput in;
    std::vector<std::string> syms;
    for (const auto& c : etf.constituents) {
        in.specs.emplace_back(c.symbol, c.target_weight_pct);
        syms.push_back(c.symbol);
    }
    auto fetched = fetch_constituent_kbars(ctx, syms, fetch_days);
    in.bars = std::move(fetched.first);
    in.data_source = fetched.second;
    in.live_quotes = fetch_quotes(ctx, syms);
    in.days = days_clamped;
    CustomKbars out;
    out.nav = evaluate_virtual_nav(ctx, etf, in.live_quotes);
    out.enriched = enrich_custom_etf(ctx, etf, &in.live_quotes);
    const EtfValuation v = value_etf(ctx, etf, &in.live_quotes);
    if (!out.nav.held && v.total_shares.is_positive() && v.total_market_value.is_positive() && v.total_cost.is_positive() &&
        out.nav.nav.is_positive()) {
        // round(live_nav * (float(total_cost_basis_usd) / float(market_value_usd)), 2)
        const Binary64 ratio = Binary64::from_decimal(v.total_cost) / Binary64::from_decimal(v.total_market_value);
        in.cost_basis_nav = pf::cents_px((fl(out.nav.nav) * ratio).round_cents());
    }
    if (!etf.base_prices.empty()) {
        std::map<std::string, Px> adj;
        for (const auto& s : syms) {
            const auto a = split_adjusted_base(ctx, etf, s, {});
            if (a.price.is_positive()) adj[s] = a.price;
        }
        in.base_prices = std::move(adj);
    }
    in.base_nav = etf.base_nav.is_positive() ? etf.base_nav : Px::from_units(100);
    in.nav_held = out.nav.held;
    in.unverified_split = out.nav.unverified;
    out.res = build_synthetic_kbars(ctx, in);
    // Phase 11 P3-5: fold the live NAV into the 52-week high / low / drawdown on the verified scale
    SyntheticResult& r = out.res;
    if (r.uses_base_prices && r.missing.empty() && r.coverage_pct >= Ratio::from_raw(9'990'000'000) && !out.nav.held &&
        out.nav.nav.is_positive() && r.high_52w.is_positive()) {
        r.high_52w = pf::py_round2(core::max_of(r.high_52w, out.nav.nav));
        r.low_52w = r.low_52w.is_positive() ? pf::py_round2(core::min_of(r.low_52w, out.nav.nav)) : pf::py_round2(out.nav.nav);
        r.drawdown_pct = pf::py_pct_change(out.nav.nav, r.high_52w);
    }
    return out;
}

}  // namespace

std::int64_t isqrt64(std::int64_t v) noexcept {
    if (v <= 0) return 0;
    auto x = static_cast<std::uint64_t>(v);
    std::uint64_t r = 0;
    std::uint64_t bit = std::uint64_t{1} << 62;
    while (bit > x) bit >>= 2;
    while (bit != 0) {
        if (x >= r + bit) {
            x -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return static_cast<std::int64_t>(r);
}

Json SyntheticResult::to_json() const {
    Json j = Json::object();
    j["data_source"] = data_source;
    Json b = Json::array();
    for (const auto& k : bars) b.push_back(bar_json(k));
    j["bars"] = std::move(b);
    j["ma5"] = points_json(ma5);
    j["ma20"] = points_json(ma20);
    j["ma60"] = points_json(ma60);
    j["included_symbols"] = included;
    j["missing_symbols"] = missing;
    j["coverage_weight_pct"] = ratio_json(coverage_pct);
    j["nav_anchored"] = nav_anchored;
    j["uses_base_prices"] = uses_base_prices;
    j["base_nav"] = px_json(r2(base_nav));
    j["cost_basis_nav"] = cost_basis_nav ? px_json(*cost_basis_nav) : Json(nullptr);
    j["high_52w"] = px_json(high_52w);
    j["low_52w"] = px_json(low_52w);
    j["drawdown_pct"] = ratio_json(drawdown_pct);
    if (!coverage_start.empty()) {
        j["coverage_start_date"] = coverage_start;
        j["requested_start_date"] = nullptr;
        j["limited_by_listing"] = limited_by_listing;
    }
    if (has_stats) {
        Json s = Json::object();
        s["start_date"] = bars.front().time;
        s["end_date"] = bars.back().time;
        s["bar_count"] = static_cast<std::int64_t>(bars.size());
        s["period_open"] = px_json(period_open);
        s["period_close"] = px_json(period_close);
        s["period_return_pct"] = ratio_json(period_return_pct);
        s["period_high"] = px_json(period_high);
        s["period_low"] = px_json(period_low);
        s["latest_change_pct"] = ratio_json(latest_change_pct);
        s["max_drawdown_pct"] = ratio_json(max_drawdown_pct);
        s["annualized_volatility_pct"] = annualized_volatility_pct ? ratio_json(*annualized_volatility_pct) : Json(nullptr);
        j["stats"] = std::move(s);
    } else {
        j["stats"] = nullptr;
    }
    j["warnings"] = warnings;
    return j;
}

SyntheticResult build_synthetic_kbars(EngineContext& ctx, const SyntheticInput& in) {
    SyntheticResult r;
    r.data_source = "unavailable";
    r.base_nav = in.base_nav;
    r.cost_basis_nav = in.nav_held ? std::nullopt : in.cost_basis_nav;
    r.warnings = in.extra_warnings;
    if (in.nav_held) {
        if (!in.unverified_split.empty()) {
            std::vector<std::string> u = in.unverified_split;
            std::sort(u.begin(), u.end());
            u.erase(std::unique(u.begin(), u.end()), u.end());
            r.warnings.push_back("成分股 " + join(u, ", ") + " 尚未完成最新交易日拆合股驗證，目前虛擬淨值標記為未驗證且暫隱藏持倉成本參考線");
        } else {
            r.warnings.emplace_back("部分成分股即時報價暫時中斷，持倉成本參考線暫隱藏；歷史 K 線仍依已取得之真實日 K 繪製");
        }
    }
    const market::MarketSessionInfo session = ctx.session();
    std::map<std::string, std::vector<KBar>> clean;
    std::map<std::string, Ratio> weight;
    for (const auto& [raw_sym, w] : in.specs) {
        const std::string sym = upper_strip(raw_sym);
        if (sym.empty() || !w.is_positive()) continue;
        weight[sym] = w;
        const auto bit = in.bars.find(sym);
        const auto qit = in.live_quotes.find(sym);
        auto sorted = feeds::stitch_live_quote_into_kbars(storage::sanitize_kbars(bit == in.bars.end() ? std::vector<KBar>{} : bit->second),
                                                          qit == in.live_quotes.end() ? nullptr : &qit->second, session, ctx.now_ms());
        if (sorted.size() < 2) {
            r.missing.push_back(sym);
        } else {
            clean[sym] = std::move(sorted);
        }
    }
    const auto unavailable = [&](const char* why) {
        r.warnings.emplace_back(why);
        r.data_source = "unavailable";
        return r;
    };
    if (clean.empty()) return unavailable("目前無法取得任何成分股歷史 K 線資料，請稍後點擊重新載入");
    const auto common = [&](std::string& start, std::vector<std::string>& dates) {
        start.clear();
        for (const auto& [s, b] : clean) start = std::max(start, b.front().time);
        std::set<std::string> u;
        for (const auto& [s, b] : clean) {
            for (const auto& k : b) {
                if (k.time >= start) u.insert(k.time);
            }
        }
        dates.assign(u.begin(), u.end());
    };
    std::string start;
    std::vector<std::string> dates;
    common(start, dates);
    while (dates.size() < 2 && clean.size() > 1) {
        std::string outlier;
        std::string latest;
        for (const auto& [s, b] : clean) {
            if (b.front().time > latest) {
                latest = b.front().time;
                outlier = s;
            }
        }
        clean.erase(outlier);
        if (std::find(r.missing.begin(), r.missing.end(), outlier) == r.missing.end()) r.missing.push_back(outlier);
        common(start, dates);
    }
    if (dates.size() < 2) return unavailable("成分股歷史交易日重疊不足，無法合成 K 線");
    std::string earliest = clean.begin()->second.front().time;
    for (const auto& [s, b] : clean) earliest = std::min(earliest, b.front().time);
    const auto days = static_cast<std::size_t>(std::max(in.days, 1));
    r.coverage_start = start;
    r.limited_by_listing = dates.size() < days && earliest < start;
    if (r.limited_by_listing) {
        std::vector<std::string> lim;
        for (const auto& [s, b] : clean) {
            if (b.front().time == start) lim.push_back(s);
        }
        r.warnings.push_back("受成分股 " + join(lim, ", ") + " 歷史起始日（" + start + "）限制，共對齊 " + std::to_string(dates.size()) + " 根日 K");
    }
    // Python floats: weight_by_sym = float(w); covered_raw_weight = sum(...); norm = w / covered
    std::map<std::string, Binary64> wf;
    Binary64 covered_f;
    for (const auto& [raw_sym, w] : in.specs) {
        const std::string sym = upper_strip(raw_sym);
        if (clean.count(sym) != 0 && std::find(r.included.begin(), r.included.end(), sym) == r.included.end()) {
            r.included.push_back(sym);
            wf[sym] = Binary64::from_decimal(weight[sym]);
            covered_f = covered_f + wf[sym];
        }
    }
    if (!(covered_f > Binary64{})) return unavailable("成分股歷史交易日重疊不足，無法合成 K 線");
    r.coverage_pct = cents_ratio(covered_f.round_cents());
    const bool full_coverage = covered_f >= Binary64::from_ratio(999, 10);  // covered_raw_weight >= 99.9
    if (!r.missing.empty()) {
        r.warnings.push_back("成分股 " + join(r.missing, ", ") + " 暫無歷史 K 線，已依其餘 " + std::to_string(r.included.size()) + " 檔（佔原權重 " +
                             core::format_scaled_fixed(covered_f.round_scaled(1), 1, 1, core::Round::HalfEven) + "%）正規化合成");
    }
    if (in.data_source == "simulated") r.warnings.emplace_back("目前處於離線模擬行情，顯示為模擬盤確定性合成 K 線（非 Yahoo 歷史報價）");
    // forward-fill every included constituent onto the common dates
    std::map<std::string, std::vector<KBar>> aligned;
    for (const auto& sym : r.included) {
        const auto& src = clean[sym];
        std::map<std::string, const KBar*> by_date;
        const KBar* prev = &src.front();
        for (const auto& k : src) {
            by_date[k.time] = &k;
            if (k.time <= start) prev = &k;
        }
        std::vector<KBar> series;
        for (const auto& d : dates) {
            const auto it = by_date.find(d);
            if (it != by_date.end()) {
                series.push_back(*it->second);
                prev = it->second;
            } else {
                series.push_back(KBar{d, prev->close, prev->close, prev->close, prev->close, 0});
            }
        }
        aligned[sym] = std::move(series);
    }
    const std::size_t idx0 = dates.size() > days ? dates.size() - days : 0;
    bool all_base = in.base_prices.has_value();
    for (const auto& sym : r.included) {
        if (!all_base) break;
        const auto it = in.base_prices->find(sym);
        all_base = it != in.base_prices->end() && it->second.is_positive();
    }
    // fixed share counts (Python floats): (base_nav x norm_w) / base price, else (100 x norm_w) / first displayed price
    std::map<std::string, Binary64> norm, shares;
    const Binary64 hundred = Binary64::from_int(100);
    for (const auto& sym : r.included) {
        norm[sym] = wf[sym] / covered_f;
        if (all_base) {
            const Binary64 base = in.base_nav.is_positive() ? fl(in.base_nav) : hundred;
            shares[sym] = (base * norm[sym]) / fl(in.base_prices->at(sym));
        } else {
            const KBar& b0 = aligned[sym][idx0];
            shares[sym] = (hundred * norm[sym]) / fl(b0.open.is_positive() ? b0.open : b0.close);
        }
    }
    r.uses_base_prices = all_base;
    r.nav_anchored = all_base && !in.nav_held;
    std::vector<KBar> full;
    for (std::size_t i = 0; i < dates.size(); ++i) {
        Binary64 o, h, l, c, vol;
        for (const auto& sym : r.included) {
            const KBar& b = aligned[sym][i];
            const Binary64 q = shares[sym];
            o = o + q * fl(b.open);
            h = h + q * fl(b.high);
            l = l + q * fl(b.low);
            c = c + q * fl(b.close);
            vol = vol + norm[sym] * Binary64::from_int(std::max<std::int64_t>(b.volume, 0)) * fl(b.close);
        }
        const std::int64_t so = o.round_cents(), sc = c.round_cents();
        const std::int64_t sh = std::max({h.round_cents(), so, sc});
        const std::int64_t sl = std::min({l.round_cents(), so, sc});
        full.push_back(KBar{dates[i], pf::cents_px(so), pf::cents_px(sh), pf::cents_px(sl), pf::cents_px(sc), vol.round_scaled(0)});
    }
    r.bars.assign(full.begin() + static_cast<std::ptrdiff_t>(idx0), full.end());
    const std::string first_time = r.bars.front().time;
    r.ma5 = sma(full, 5, first_time);
    r.ma20 = sma(full, 20, first_time);
    r.ma60 = sma(full, 60, first_time);
    if (r.uses_base_prices && r.missing.empty() && full_coverage && !in.nav_held) {
        const std::size_t f0 = full.size() > 252 ? full.size() - 252 : 0;
        for (std::size_t i = f0; i < full.size(); ++i) {
            r.high_52w = core::max_of(r.high_52w, full[i].high);
            if (full[i].low.is_positive() && (!r.low_52w.is_positive() || full[i].low < r.low_52w)) r.low_52w = full[i].low;
        }
        r.drawdown_pct = pf::py_pct_change(full.back().close, r.high_52w);
    }
    // period statistics on the displayed window (Python floats)
    const auto& disp = r.bars;
    r.has_stats = true;
    r.period_open = disp.front().open;
    r.period_close = disp.back().close;
    r.period_return_pct = pf::py_pct_change(r.period_close, r.period_open);
    r.period_high = disp.front().high;
    r.period_low = disp.front().low;
    for (const auto& b : disp) {
        r.period_high = core::max_of(r.period_high, b.high);
        r.period_low = core::min_of(r.period_low, b.low);
    }
    r.latest_change_pct = pf::py_pct_change(r.period_close, disp.size() >= 2 ? disp[disp.size() - 2].close : r.period_open);
    Px peak = disp.front().close;
    Binary64 max_dd;
    std::vector<Binary64> rets;
    for (std::size_t i = 0; i < disp.size(); ++i) {
        if (disp[i].close > peak) peak = disp[i].close;
        if (peak.is_positive()) {
            const Binary64 dd = ((fl(disp[i].close) - fl(peak)) / fl(peak)) * hundred;
            if (dd < max_dd) max_dd = dd;
        }
        if (i > 0 && disp[i - 1].close.is_positive()) rets.push_back((fl(disp[i].close) - fl(disp[i - 1].close)) / fl(disp[i - 1].close));
    }
    r.max_drawdown_pct = cents_ratio(max_dd.round_cents());
    if (rets.size() >= 5) {
        // mean = sum / n; var = sum((r - mean) ** 2) / (n - 1); round(sqrt(var) * sqrt(252.0) * 100.0, 2)
        // (Python 3.11 sum() = plain left-to-right float adds; ** 2 emulated as d * d)
        Binary64 sum;
        for (const auto& x : rets) sum = sum + x;
        const auto n = static_cast<std::int64_t>(rets.size());
        const Binary64 mean = sum / Binary64::from_int(n);
        Binary64 sq;
        for (const auto& x : rets) sq = sq + (x - mean) * (x - mean);
        const Binary64 var = pf::py_max(sq / Binary64::from_int(n - 1), Binary64{});
        const Binary64 ann = pf::sqrt_of(var) * pf::sqrt_of(Binary64::from_int(252)) * hundred;
        r.annualized_volatility_pct = cents_ratio(ann.round_cents());
    }
    r.data_source = in.data_source;
    return r;
}

std::pair<std::map<std::string, std::vector<storage::KBar>>, std::string> fetch_constituent_kbars(EngineContext& ctx,
                                                                                                  const std::vector<std::string>& symbols,
                                                                                                  int fetch_days) {
    std::map<std::string, std::vector<KBar>> bars;
    std::set<std::string> real_sources;
    const std::string eff = effective_base_date(ctx);
    std::vector<std::string> syms;
    for (const auto& raw : symbols) {
        const std::string s = upper_strip(raw);
        if (!s.empty() && std::find(syms.begin(), syms.end(), s) == syms.end()) syms.push_back(s);
    }
    if (syms.empty()) return {bars, "unavailable"};
    for (const auto& s : syms) {
        try {
            auto res = ctx.broker().get_kbars_with_source(s, fetch_days, false, false, eff);
            if (!res.bars.empty() && res.source != feeds::KbarSource::Unavailable && res.source != feeds::KbarSource::Simulated) {
                real_sources.insert(std::string(feeds::to_string(res.source)));
                bars[s] = std::move(res.bars);
            }
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Warn, "etf_constituent_kbars_failed", {{"symbol", s}, {"error", std::string(e.what())}});
        }
    }
    if (!real_sources.empty()) return {bars, real_sources.count("yahoo") != 0 ? "yahoo" : *real_sources.begin()};
    if (ctx.profile().paper) {
        // zero real bars anywhere: deterministic synthetic bars, never mixed with real ones (no network)
        for (const auto& s : syms) {
            feeds::Quote q;
            if (ctx.market_data() != nullptr) {
                q = ctx.market_data()->cached_or_fallback_quote(s);
            } else if (auto sq = safe_quote(ctx, s)) {
                q = *sq;
            }
            if (!q.price.is_positive()) continue;
            q.symbol = s;
            auto b = feeds::synthetic_kbars(q, std::min(fetch_days, 2500), ctx.now_ms());
            if (!b.empty()) bars[s] = std::move(b);
        }
        if (!bars.empty()) return {bars, "simulated"};
    }
    return {bars, "unavailable"};
}

std::optional<Json> get_custom_etf_kbars(EngineContext& ctx, const std::string& etf_id, int days) {
    const auto etf = get_etf(ctx, etf_id);
    if (!etf) return std::nullopt;
    const CustomKbars k = custom_kbars(ctx, *etf, days);
    Json j = Json::object();
    j["etf_id"] = etf->id;
    j["ticker"] = etf->ticker;
    j["name"] = etf->name;
    j["days"] = std::max(15, std::min(days, 10'000));
    j["range"] = nullptr;
    j["virtual_nav"] = px_json(k.nav.nav);
    j["nav_verified"] = !k.nav.held;
    j["day_change_pct"] = k.enriched.contains("day_change_pct") ? k.enriched["day_change_pct"] : Json(0);
    const Json body = k.res.to_json();  // keep the temporary alive while iterating
    for (const auto& [key, v] : body.items()) j[key] = v;
    return j;
}

std::optional<Json> get_theme_kbars(EngineContext& ctx, const std::string& theme_id, int days) {
    const EtfTheme* theme = find_theme(std::string(core::text::py_strip(theme_id)));
    if (theme == nullptr) return std::nullopt;
    const int days_clamped = std::max(15, std::min(days, 10'000));
    const int fetch_days = std::min(std::max(days_clamped + 65, 120), 450);
    SyntheticInput in;
    std::vector<std::string> syms;
    for (const auto& c : theme->constituents) {
        in.specs.emplace_back(c.symbol, c.target_weight_pct);
        syms.push_back(c.symbol);
    }
    auto fetched = fetch_constituent_kbars(ctx, syms, fetch_days);
    in.bars = std::move(fetched.first);
    in.data_source = fetched.second;
    in.live_quotes = fetch_quotes(ctx, syms);
    in.days = days_clamped;
    const SyntheticResult res = build_synthetic_kbars(ctx, in);
    Json j = Json::object();
    j["theme_id"] = theme->id;
    j["ticker"] = theme->suggested_ticker;
    j["name"] = theme->name;
    j["days"] = days_clamped;
    j["range"] = nullptr;
    j["virtual_nav"] = res.has_stats ? px_json(res.period_close) : px_json(Px::from_units(100));
    j["day_change_pct"] = res.has_stats ? ratio_json(res.latest_change_pct) : Json(0);
    const Json body = res.to_json();
    for (const auto& [key, v] : body.items()) j[key] = v;
    return j;
}

WatchlistEtfStats watchlist_etf_stats(EngineContext& ctx, const storage::CustomEtf& etf, const QuoteMap& quotes, Px live_nav) {
    WatchlistEtfStats out;
    feeds::MarketDataProvider* md = ctx.market_data();
    SyntheticInput in;
    bool has_real = false;
    for (const auto& c : etf.constituents) {
        const std::string s = upper_strip(c.symbol);
        feeds::KbarsResult k = md != nullptr ? md->get_cached_kbars_no_network(s, 260) : feeds::KbarsResult{};
        const bool real = !k.bars.empty() && k.source != feeds::KbarSource::Unavailable && k.source != feeds::KbarSource::Simulated;
        in.bars[s] = real ? std::move(k.bars) : std::vector<KBar>{};
        has_real = has_real || real;
    }
    in.data_source = has_real ? "yahoo" : "unavailable";
    if (!has_real && ctx.profile().paper) {
        bool any = false;
        for (const auto& c : etf.constituents) {  // get_simulated_kbars_direct(sym, 260, apply_override=False)
            const std::string s = upper_strip(c.symbol);
            feeds::Quote q;
            if (md != nullptr) {
                q = md->cached_or_fallback_quote(s);
            } else if (auto sq = safe_quote(ctx, s)) {
                q = *sq;
            }
            q.symbol = s;
            in.bars[s] = feeds::synthetic_kbars(q, 260, ctx.now_ms());
            any = any || !in.bars[s].empty();
        }
        if (any) in.data_source = "simulated";
    }
    if (in.data_source == "unavailable") return out;
    for (const auto& c : etf.constituents) in.specs.emplace_back(c.symbol, c.target_weight_pct);
    if (!etf.base_prices.empty()) {
        std::map<std::string, Px> adj;
        for (const auto& c : etf.constituents) {
            const auto a = split_adjusted_base(ctx, etf, c.symbol, {});
            if (a.price.is_positive()) adj[c.symbol] = a.price;
        }
        in.base_prices = std::move(adj);
    }
    in.live_quotes = quotes;
    in.days = 252;
    in.base_nav = etf.base_nav.is_positive() ? etf.base_nav : Px::from_units(100);
    const SyntheticResult syn = build_synthetic_kbars(ctx, in);
    const bool complete = !syn.bars.empty() && syn.uses_base_prices && syn.missing.empty() &&
                          syn.coverage_pct >= Ratio::from_raw(9'990'000'000);
    if (!complete) return out;
    const std::size_t from = syn.bars.size() > 24 ? syn.bars.size() - 24 : 0;
    for (std::size_t i = from; i < syn.bars.size(); ++i) out.sparkline.push_back(syn.bars[i].close);
    std::optional<Px> hi, lo;
    for (const auto& b : syn.bars) {
        if (b.high.is_positive()) hi = hi ? core::max_of(*hi, b.high) : b.high;
        if (b.low.is_positive()) lo = lo ? core::min_of(*lo, b.low) : b.low;
    }
    if (live_nav.is_positive()) {
        hi = hi ? core::max_of(*hi, live_nav) : live_nav;
        lo = lo ? core::min_of(*lo, live_nav) : live_nav;
    }
    if (hi) out.high_52w = pf::py_round2(*hi);
    if (lo) out.low_52w = pf::py_round2(*lo);
    out.drawdown_pct = pf::py_pct_change(live_nav, out.high_52w);
    return out;
}

std::pair<Px, bool> synthetic_52w_high(EngineContext& ctx, const storage::CustomEtf& etf) {
    try {
        const CustomKbars k = custom_kbars(ctx, etf, 365);
        const auto& r = k.res;
        const bool complete = r.uses_base_prices && r.missing.empty() && r.coverage_pct >= Ratio::from_raw(9'990'000'000);
        const Px high = complete ? r.high_52w : Px{};
        return {high, high.is_positive() && r.data_source != "simulated" && r.data_source != "unavailable"};
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "etf_52w_high_unavailable", {{"ticker", etf.ticker}, {"error", std::string(e.what())}});
        return {Px{}, false};
    }
}

}  // namespace gt::engine::etf
