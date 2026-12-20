// GridTrader route C - M4-C2 live dashboard inputs (see dashboard_live.hpp).  Float-free: JSON numbers through the
// codec boundary.
#include "api/dashboard_live.hpp"

#include "api/dto.hpp"
#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_nav.hpp"
#include "engine/etf/etf_rebase.hpp"
#include "engine/reservations.hpp"
#include "engine/t1_lock.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "storage/codec_bot.hpp"
#include "storage/codec_etf.hpp"

#include <set>

namespace gt::api {
namespace {

namespace codec = storage::codec;
using core::Money;
using core::Px;
using core::Ratio;
using core::Shares;

template <class D>
Json num(D d) {
    return codec::raw_to_json(d.raw(), D::kDecimals);
}
template <class D>
Json opt_num(const std::optional<D>& d) {
    return d ? num(*d) : Json();
}

constexpr std::int64_t kValuationStaleMs = 900'000;

std::optional<feeds::Quote> fetch(broker::IBroker& br, const std::string& sym) {
    try {
        return br.get_quote(sym);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

LiveQuote live_quote_from_display(engine::EngineContext& ctx, const std::string& sym, std::optional<feeds::Quote> disp) {
    LiveQuote lq;
    lq.display = std::move(disp);
    if (ctx.profile().paper) { lq.valuation = lq.display; return lq; }
    std::pair<std::optional<feeds::Quote>, std::optional<std::int64_t>> cached;
    try { cached = ctx.broker().get_cached_quote_with_age(sym); } catch (const std::exception&) { cached = {}; }
    if (cached.first && engine::quote_usable_for_valuation(ctx, *cached.first)) {
        lq.valuation = cached.first;
        lq.valuation_stale = cached.first->is_stale || (cached.second && *cached.second > kValuationStaleMs);
    }
    if (lq.display && engine::quote_usable_for_valuation(ctx, *lq.display) &&
        (!lq.valuation ||
         (!lq.display->is_stale &&
          (lq.valuation_stale || (lq.display->source != feeds::QuoteSource::TwseMis && lq.display->ts_utc_ms > lq.valuation->ts_utc_ms))))) {
        lq.valuation = lq.display;
        lq.valuation_stale = lq.display->is_stale;
    }
    return lq;
}
LiveQuote resolve(engine::EngineContext& ctx, const std::string& sym) { return live_quote_from_display(ctx, sym, fetch(ctx.broker(), sym)); }

Money mul2(Shares q, Px p) { return engine::notional_2dp(p, q); }

Ratio pct2(Money part, Money whole) {  // round(part / whole * 100, 2) (whole > 0)
    const std::int64_t raw = core::mul_div_or_throw(part.raw(), 100 * Ratio::kScale, whole.raw(), core::Round::HalfEven);
    return core::round_to(Ratio::from_raw(raw), 2, core::Round::HalfEven);
}

// etf_bot.py _enrich_etf_bot: the ordinary bot keys valued from the bot's own constituent shares, distances from
// the verified virtual NAV.  (The Python view additionally re-aligns the displayed avg cost / tiers to the NAV.)
Json enrich_etf_bot(engine::EngineContext& ctx, const storage::BotConfig& bot, const storage::CustomEtf* etf,
                    std::map<std::string, LiveQuote>& quotes, const engine::etf::QuoteMap& etf_quotes,
                    const engine::etf::NavEval* pre_nav) {
    const auto inflight = engine::etf::etf_inflight(ctx, bot.id);
    const bool paper = ctx.profile().paper;
    std::vector<storage::EtfConstituent> rows_src = bot.etf_constituents;
    std::set<std::string> known;
    for (const auto& c : rows_src) known.insert(c.symbol);
    if (etf != nullptr) {
        for (const auto& c : etf->constituents) {
            if (known.count(c.symbol) != 0) continue;
            storage::EtfConstituent blank;
            blank.symbol = c.symbol;
            blank.name_zh = c.name_zh;
            blank.role = c.role;
            blank.target_weight_pct = c.target_weight_pct;
            rows_src.push_back(blank);
        }
    }
    engine::etf::QuoteMap qmap;
    Json rows = Json::array();
    Money value;
    std::vector<Money> mvs;
    for (const auto& c : rows_src) {
        if (quotes.count(c.symbol) == 0) {
            const auto eit = etf_quotes.find(c.symbol);
            quotes[c.symbol] = live_quote_from_display(
                ctx, c.symbol, eit != etf_quotes.end() ? std::optional<feeds::Quote>(eit->second) : std::nullopt);
        }
        const LiveQuote& lq = quotes[c.symbol];
        if (lq.display) qmap[c.symbol] = *lq.display;
        Money mv;
        if (lq.valuation) mv = mul2(c.shares, lq.valuation->price);
        else if (c.shares.is_positive()) mv = c.total_cost_basis;
        const Money pnl = c.shares.is_positive() ? engine::r2(mv - c.total_cost_basis) : Money{};
        Json r = codec::encode_constituent(c);
        r["current_price"] = lq.valuation ? num(lq.valuation->price) : Json();
        r["change_pct"] = lq.valuation ? num(lq.valuation->change_pct) : Json();
        r["quote_unavailable"] = !lq.valuation.has_value();
        r["market_value_usd"] = num(mv);
        r["unrealized_pnl_usd"] = num(pnl);
        r["unrealized_pnl_pct"] = c.total_cost_basis.is_positive() ? num(pct2(pnl, c.total_cost_basis)) : num(Ratio{});
        r["free_sell_shares"] = engine::etf::free_etf_bot_shares(ctx, bot, c.symbol).count();
        std::int64_t oo = 0, qc = 0;
        for (const auto& o : inflight.orders) oo += o.symbol == c.symbol ? 1 : 0;
        for (const auto& x : inflight.comps) qc += x.symbol == c.symbol ? 1 : 0;
        r["open_orders_count"] = oo;
        r["queued_count"] = qc;
        rows.push_back(std::move(r));
        value += mv;
        mvs.push_back(mv);
    }
    value = engine::r2(value);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const Ratio w = value.is_positive() ? pct2(mvs[i], value) : Ratio{};
        rows[i]["actual_weight_pct"] = num(w);
        rows[i]["drift_pct"] =
            value.is_positive() ? num(core::round_to(w - rows_src[i].target_weight_pct, 2, core::Round::HalfEven)) : num(Ratio{});
    }
    Px nav;
    bool nav_ok = false;
    std::string reason = "對應的自組 ETF 已不存在";
    std::optional<Ratio> change;
    if (etf != nullptr) {
        for (const auto& c : etf->constituents) {
            if (qmap.count(c.symbol) == 0) {
                if (const auto eit = etf_quotes.find(c.symbol); eit != etf_quotes.end()) qmap[c.symbol] = eit->second;
            }
        }
        const auto ev = pre_nav != nullptr ? *pre_nav : engine::etf::evaluate_virtual_nav(ctx, *etf, qmap);
        nav = ev.nav;
        nav_ok = !ev.held;
        std::set<std::string> bad(ev.missing.begin(), ev.missing.end());
        bad.insert(ev.unverified.begin(), ev.unverified.end());
        std::string names;
        for (const auto& b : bad) names += (names.empty() ? "" : "、") + b;
        reason = nav_ok ? "" : "成分股 " + (names.empty() ? std::string("—") : names) + " 報價或拆合股尚未驗證";
        Ratio ch;
        for (const auto& c : etf->constituents) {
            const auto it = qmap.find(c.symbol);
            if (it == qmap.end()) continue;
            ch += Ratio::from_raw(core::mul_div_or_throw(c.target_weight_pct.raw(), it->second.change_pct.raw(), 100 * Ratio::kScale,
                                                         core::Round::HalfEven));
        }
        change = core::round_to(ch, 2, core::Round::HalfEven);
    }
    Json d = engine::bot_json(bot);
    d["etf_constituents"] = std::move(rows);
    const std::optional<Px> live_px = nav_ok ? std::optional<Px>(engine::r2(nav)) : std::nullopt;
    const auto dist = [&](Px target, bool below) -> Json {
        if (!live_px || !target.is_positive()) return Json();
        const Px diff = below ? nav - target : target - nav;
        return num(core::round_to(Ratio::from_raw(core::mul_div_or_throw(diff.raw(), 100 * Ratio::kScale, target.raw(), core::Round::HalfEven)),
                                  2, core::Round::HalfEven));
    };
    for (std::size_t i = 0; i < bot.tranches.size() && i < d["tranches"].size(); ++i) {
        const auto& t = bot.tranches[i];
        d["tranches"][i]["distance_pct"] = t.status != core::TrancheStatus::Filled ? dist(t.trigger_price, true) : Json();
    }
    for (std::size_t i = 0; i < bot.tp_tiers.size() && i < d["tp_tiers"].size(); ++i) {
        const auto& t = bot.tp_tiers[i];
        d["tp_tiers"][i]["distance_pct"] = t.status != core::TierStatus::Filled ? dist(t.target_price.value_or(Px{}), false) : Json();
    }
    const Money cost = bot.total_cost_basis;
    const Money pnl = bot.total_shares.is_positive() ? engine::r2(value - cost) : Money{};
    Px high = bot.reference_high;
    if (high < bot.trailing_high_price) high = bot.trailing_high_price;
    if (high < nav) high = nav;
    bool any_override = false;
    for (const auto& [s, q] : qmap) any_override = any_override || q.is_override;
    std::int64_t gaps = 0;
    for (const auto& c : inflight.comps) gaps += c.is_gap_fill ? 1 : 0;
    d["custom_etf_name"] = etf != nullptr ? etf->name : std::string();
    d["nav_verified"] = nav_ok;
    d["nav_unverified_reason"] = reason;
    d["etf_gap_count"] = gaps;
    d["current_price"] = live_px ? num(*live_px) : Json();
    d["change_pct"] = nav_ok && change ? num(*change) : Json();
    d["drawdown_from_high_pct"] = live_px && high.is_positive() ? dist(high, true) : Json();
    d["quote_unavailable"] = !nav_ok;
    d["is_simulated_override"] = paper ? any_override : false;
    d["market_value_usd"] = num(value);
    d["unrealized_pnl_usd"] = num(pnl);
    d["unrealized_pnl_pct"] = cost.is_positive() ? num(pct2(pnl, cost)) : num(Ratio{});
    return d;
}

}  // namespace

DashboardLive collect_dashboard_live(engine::EngineContext& ctx, feeds::MarketDataProvider* md,
                                     const storage::PortfolioSnapshot* snap_override,
                                     const storage::AppSettings* settings_override,
                                     std::optional<std::int64_t> deadline_mono_ms) {
    DashboardLive L;
    broker::IBroker& br = ctx.broker();
    L.paper_broker = ctx.profile().paper;
    L.supports_live_balance_check = br.supports_live_balance_check();
    try {
        L.broker = broker_status_json(br.get_status());
    } catch (const std::exception&) {
        L.broker = Json::object();
    }
    const auto check_deadline = [&] {
        if (deadline_mono_ms && ctx.mono_ms() >= *deadline_mono_ms) throw storage::SqliteError(5, "overlay deadline expired");
    };
    const auto with_bounded_db = [&](auto&& fn) -> decltype(auto) {
        struct YdRpcGuard {
            bool& f; bool p;
            explicit YdRpcGuard(bool& x) : f(x), p(x) { f = true; } ~YdRpcGuard() { f = p; }
        } yd_guard(ctx.yd().disallow_broker_rpc);
        if (!deadline_mono_ms) return fn();
        check_deadline();
        auto lk = ctx.db().try_lock_guard();
        if (!lk.owns_lock() || !ctx.db().available()) throw storage::SqliteError(5, "ledger busy");
        storage::ScopedReadDeadline guard(ctx.db().db(), *deadline_mono_ms, [&ctx] { return ctx.mono_ms(); });
        return fn();
    };
    check_deadline();
    const storage::AppSettings s = settings_override != nullptr ? *settings_override : ctx.settings();
    const std::string now = ctx.now_iso();
    std::optional<storage::PortfolioSnapshot> owned_snap;
    if (snap_override == nullptr) {
        owned_snap.emplace(with_bounded_db([&] { return ctx.db().portfolio_snapshot_readonly(now); }));
    }
    const storage::PortfolioSnapshot& snap = snap_override != nullptr ? *snap_override : *owned_snap;
    std::map<std::string, const storage::CustomEtf*> etfs;
    for (const auto& e : snap.custom_etfs.valid) etfs[e.id] = &e;
    std::vector<std::string> syms, prefetch_syms, etf_syms;
    std::set<std::string> seen_prefetch, seen_etf;
    const auto add_prefetch = [&](const std::string& sym) { if (!sym.empty() && seen_prefetch.insert(sym).second) prefetch_syms.push_back(sym); };
    const auto add_etf = [&](const std::string& sym) { add_prefetch(sym); if (!sym.empty() && seen_etf.insert(sym).second) etf_syms.push_back(sym); };
    for (const auto& b : snap.bots.valid) {
        if (!b.custom_etf_id) { syms.push_back(b.symbol); add_prefetch(b.symbol); continue; }
        for (const auto& c : b.etf_constituents) add_etf(c.symbol);
        if (const auto it = etfs.find(*b.custom_etf_id); it != etfs.end() && it->second != nullptr) {
            for (const auto& c : it->second->constituents) add_etf(c.symbol);
        }
    }
    for (const auto& m : snap.manual_positions.valid) { syms.push_back(m.symbol); add_prefetch(m.symbol); }
    for (const auto& e : snap.custom_etfs.valid) for (const auto& c : e.constituents) add_etf(c.symbol);
    check_deadline();
    try { if (!prefetch_syms.empty()) br.prefetch_quotes(prefetch_syms); } catch (const std::exception&) {}
    for (const auto& sym : syms) {
        check_deadline();
        if (L.quotes.count(sym) == 0) L.quotes[sym] = resolve(ctx, sym);
    }
    // Batch-resolve custom ETF quotes + TW yd_map + NAV split evals OUTSIDE LedgerDb::mutex_ (D06-P1-01).
    engine::etf::QuoteMap etf_quotes;
    const std::int64_t etf_t0 = ctx.mono_ms();
    int live_uncached_etf_fetches = 0;
    for (const auto& sym : etf_syms) {
        check_deadline();
        if (const auto lit = L.quotes.find(sym); lit != L.quotes.end() && lit->second.display) {
            etf_quotes.emplace(sym, *lit->second.display);
            continue;
        }
        std::optional<feeds::Quote> q;
        if (ctx.profile().paper) {
            q = fetch(br, sym);
        } else {
            std::pair<std::optional<feeds::Quote>, std::optional<std::int64_t>> cached;
            try { cached = br.get_cached_quote_with_age(sym); } catch (const std::exception&) { cached = {}; }
            const bool just_checked = cached.first && cached.first->price.is_positive() &&
                                      (!cached.first->is_stale || (cached.second && *cached.second < 15'000));
            if (just_checked) q = std::move(cached.first);
            else if ((ctx.mono_ms() - etf_t0) < 2'000 && live_uncached_etf_fetches < 4) { ++live_uncached_etf_fetches; q = fetch(br, sym); }
            if (!q && cached.first) q = std::move(cached.first);
        }
        if (q) etf_quotes.emplace(sym, std::move(*q));
        else {
            feeds::Quote blank; blank.symbol = sym; blank.is_stale = true; blank.source = feeds::QuoteSource::Snapshot;
            etf_quotes.emplace(sym, std::move(blank));
        }
    }
    if (!ctx.profile().paper && ctx.market() == core::Market::TW && (!etf_syms.empty() || !snap.bots.valid.empty())) {
        (void)engine::tw_yd_map(ctx, false);
    }
    std::map<std::string, engine::etf::NavEval> pre_navs;
    for (const auto& e : snap.custom_etfs.valid) {
        check_deadline();
        pre_navs.emplace(e.id, engine::etf::evaluate_virtual_nav(ctx, e, etf_quotes));
    }
    for (const auto& b : snap.bots.valid) {
        if (!b.custom_etf_id) continue;
        const auto it = etfs.find(*b.custom_etf_id);
        const auto nit = pre_navs.find(*b.custom_etf_id);
        const engine::etf::NavEval* pre_nav = nit == pre_navs.end() ? nullptr : &nit->second;
        try {
            L.etf_bots[b.id] = with_bounded_db([&] {
                return enrich_etf_bot(ctx, b, it == etfs.end() ? nullptr : it->second, L.quotes, etf_quotes, pre_nav);
            });
        } catch (const storage::SqliteError& se) {
            if (deadline_mono_ms && se.busy()) throw;
            L.etf_bots[b.id] = engine::bot_json(b);
        } catch (const std::exception&) {
            L.etf_bots[b.id] = engine::bot_json(b);
        }
    }
    for (const auto& e : snap.custom_etfs.valid) {
        const auto nit = pre_navs.find(e.id);
        const engine::etf::NavEval* pre_nav = nit == pre_navs.end() ? nullptr : &nit->second;
        try {
            L.etf_items[e.id] = with_bounded_db([&] { return engine::etf::enrich_custom_etf(ctx, e, &etf_quotes, pre_nav); });
        } catch (const storage::SqliteError& se) {
            if (deadline_mono_ms && se.busy()) throw;
        } catch (const std::exception&) {}
    }
    const auto fail_reservation = [&](const std::exception& err) {
        engine::log_event(core::LogLevel::Warn, "dashboard_reservation_failed", {{"error", std::string(err.what())}});
        L.reservation_degraded = true;
        L.staged_buy_reserved = snap.pools.broker_cash_usd;
        L.unconfirmed_buy_reserved = L.staged_buy_reserved;
        L.effective_free = Money{};
        L.cash_block_active = true;
        L.cash_block_reason = "無法確認買進圈存，暫停顯示可用資金。請稍後重新整理並核對在途委託。";
    };
    std::map<std::string, Px> pre_unit_prices;
    std::optional<engine::BuyReservations> res_opt;
    try {
        const auto res_orders = with_bounded_db([&] { return ctx.db().list_reserved_orders(true); });
        for (const auto& o : res_orders) {
            if (o.action == core::Action::Buy && !o.limit_price.is_positive()) {
                check_deadline();
                if (const auto up = engine::buy_reserve_unit_price(ctx, o)) pre_unit_prices[o.id] = *up;
            }
        }
        res_opt = with_bounded_db([&] { return engine::buy_reservations(ctx, s, {}, true, nullptr, &pre_unit_prices); });
        L.staged_buy_reserved = res_opt->all;
        L.unconfirmed_buy_reserved = res_opt->unconfirmed;
    } catch (const storage::SqliteError& se) {
        if (deadline_mono_ms && se.busy()) throw;
        fail_reservation(se);
    } catch (const std::exception& e) {
        fail_reservation(e);
    }
    check_deadline();
    L.usd_twd_rate = md != nullptr ? md->cached_usd_twd_rate() : Px{};
    if (!L.usd_twd_rate.is_positive()) L.usd_twd_rate = Px::from_raw(325'000);  // 32.5
    L.reconciliation = ctx.runtime().last_reconciliation;
    L.kill_latched = ctx.kill().latched();
    if (!L.reservation_degraded) {
        const auto& cb = ctx.cash_block();
        const std::int64_t now_m = ctx.mono_ms();
        bool fresh = false;
        for (const auto& [k, v] : cb.blocked) {
            if (v.block_code != "insufficient_cash" && (now_m - v.updated_mono_ms) < 120'000) fresh = true;
        }
        L.cash_block_active = cb.active && (fresh || cb.blocked.empty());
        L.cash_block_reason = L.cash_block_active ? cb.last_reason : std::string();
        for (const auto& [k, v] : cb.insufficient) {
            if ((now_m - v.updated_mono_ms) < 120'000) {
                L.cash_insufficient_orders.push_back({k, v.required_net, v.reason});
            }
        }
    }
    if (!ctx.profile().paper && !ctx.profile().simulated_cash) {
        const engine::BuyReservations empty_res;
        const auto& res_ref = res_opt ? *res_opt : empty_res;
        const auto fb_opt = engine::prefetch_dashboard_balance_fallback(
            ctx, s, L.supports_live_balance_check, L.reservation_degraded);
        const auto bal_snap = with_bounded_db([&] {
            return engine::evaluate_dashboard_live_balance(
                ctx, snap, s, res_ref, L.supports_live_balance_check, L.reservation_degraded, fb_opt,
                &pre_unit_prices);
        });
        L.broker_available = bal_snap.broker_available;
        L.effective_free = bal_snap.effective_free;
    }
    if (md != nullptr) {
        for (const auto& [sym, px] : md->overrides()) L.price_overrides[sym] = num(px);
    }
    L.session = ctx.session(&s);
    L.has_session = true;
    return L;
}

Json quote_json(const feeds::Quote& q) {
    Json j = Json::object();
    j["symbol"] = q.symbol;
    j["price"] = num(q.price);
    j["prev_close"] = num(q.prev_close);
    j["change_pct"] = num(q.change_pct);
    j["high_52w"] = num(q.high_52w);
    j["low_52w"] = num(q.low_52w);
    j["drawdown_pct"] = num(q.drawdown_pct);
    j["timestamp"] = q.ts_utc_ms > 0 ? core::format_iso_utc(q.ts_utc_ms) : std::string();
    j["source"] = std::string(feeds::to_string(q.source));
    j["is_override"] = q.is_override;
    j["is_stale"] = q.is_stale;
    j["high_52w_is_live"] = q.high_52w_is_live;
    j["extended_price"] = opt_num(q.extended_price);
    j["extended_change_pct"] = opt_num(q.extended_change_pct);
    switch (q.extended_session) {
        case feeds::ExtendedSession::None: j["extended_session"] = nullptr; break;
        case feeds::ExtendedSession::Pre: j["extended_session"] = "pre"; break;
        case feeds::ExtendedSession::Post: j["extended_session"] = "post"; break;
    }
    j["extended_hours_supported"] = q.extended_hours_supported;
    j["rth_session_ready"] = q.rth_session_ready;
    j["is_halted"] = q.is_halted;
    j["split_adjusted_through_date"] = q.split_adjusted_through_date;
    return j;
}

Json broker_status_json(const broker::BrokerConnectionStatus& st) {
    Json b = Json::object();
    b["broker_type"] = std::string(core::to_string(st.broker_type));
    b["connected"] = st.connected;
    b["account_id"] = st.account_id;
    b["mode_label"] = st.mode_label;
    b["shioaji_installed"] = st.shioaji_installed;
    b["supports_us_subbrokerage"] = st.supports_us_subbrokerage;
    b["degraded"] = st.degraded;
    b["quote_fallback_active"] = st.quote_fallback_active;
    b["message"] = st.message;
    b["market"] = std::string(core::to_string(st.market));
    b["currency"] = st.currency;
    b["subscribed_count"] = st.subscribed_count;
    b["subscription_limit"] = st.subscription_limit;
    b["usage_bytes"] = st.usage ? Json(st.usage->bytes) : Json();
    b["usage_limit_bytes"] = st.usage ? Json(st.usage->limit_bytes) : Json();
    b["usage_remaining_bytes"] = st.usage ? Json(st.usage->remaining_bytes) : Json();
    b["usage_connections"] = st.usage ? Json(st.usage->connections) : Json();
    b["snapshot_requests"] = st.quota.snapshot_requests;
    b["snapshot_symbols_requested"] = st.quota.snapshot_symbols_requested;
    b["free_quote_requests"] = st.quota.free_quote_requests;
    b["browse_cache_hits"] = st.quota.browse_cache_hits;
    b["quiet_hold_hits"] = st.quota.quiet_hold_hits;
    b["quote_quiet_mode"] = st.quota.quote_quiet_mode;
    b["ca_expire_at"] = st.ca_expire_at ? Json(*st.ca_expire_at) : Json();
    b["ca_days_left"] = st.ca_days_left ? Json(*st.ca_days_left) : Json();
    b["ca_expiry_warning"] = st.ca_expiry_warning;
    b["ca_expired"] = st.ca_expired;
    b["maintenance_window"] = st.maintenance_window;
    return b;
}

// --------------------------------------------------------------------------------------------- DashboardCache
std::optional<Json> DashboardCache::get(core::BrokerType a, std::uint64_t version, std::int64_t mono_now) const {
    const std::lock_guard<std::mutex> lock(mu_);
    const auto it = entries_.find(a);
    if (it == entries_.end() || !it->second.body || it->second.invalidated || !it->second.quote_fresh) return std::nullopt;
    if (it->second.version != version || mono_now - it->second.at_mono > ttl_ms_ || mono_now < it->second.at_mono) {
        return std::nullopt;
    }
    return *it->second.body;
}

std::optional<DashboardCache::StaleDashboardHit> DashboardCache::get_meta(
    core::BrokerType a, std::uint64_t version, std::int64_t mono_now,
    std::optional<storage::LedgerStamp> expected_stamp) const {
    const std::lock_guard<std::mutex> lock(mu_);
    const auto it = entries_.find(a);
    if (it == entries_.end() || !it->second.body || it->second.invalidated || !it->second.quote_fresh) return std::nullopt;
    if (it->second.version != version || mono_now - it->second.at_mono > ttl_ms_ || mono_now < it->second.at_mono) {
        return std::nullopt;
    }
    if (expected_stamp) {
        if (!expected_stamp->valid || !it->second.ledger_stamp.valid || it->second.ledger_stamp != *expected_stamp) {
            return std::nullopt;
        }
    }
    return StaleDashboardHit{*it->second.body, it->second.version, false, it->second.ledger_stamp};
}

std::optional<DashboardCache::StaleDashboardHit> DashboardCache::get_stale_meta(core::BrokerType a, std::uint64_t version,
                                                                                std::int64_t mono_now,
                                                                                std::int64_t max_age_ms) const {
    const std::lock_guard<std::mutex> lock(mu_);
    const auto it = entries_.find(a);
    if (it == entries_.end() || !it->second.body || it->second.invalidated) return std::nullopt;
    if (it->second.version != version || mono_now - it->second.at_mono > max_age_ms || mono_now < it->second.at_mono) {
        return std::nullopt;
    }
    return StaleDashboardHit{*it->second.body, it->second.version, false, it->second.ledger_stamp};
}

std::optional<Json> DashboardCache::get_stale(core::BrokerType a, std::uint64_t version, std::int64_t mono_now,
                                              std::int64_t max_age_ms) const {
    auto h = get_stale_meta(a, version, mono_now, max_age_ms);
    if (!h) return std::nullopt;
    return std::move(h->body);
}

std::optional<Json> DashboardCache::get_any_stale(core::BrokerType a, std::int64_t mono_now,
                                                  std::int64_t max_age_ms) const {
    const std::lock_guard<std::mutex> lock(mu_);
    const auto it = entries_.find(a);
    if (it == entries_.end() || !it->second.body) return std::nullopt;
    if (mono_now - it->second.at_mono > max_age_ms || mono_now < it->second.at_mono) return std::nullopt;
    return *it->second.body;
}

std::optional<DashboardCache::StaleDashboardHit> DashboardCache::get_any_stale_meta(
    core::BrokerType a, std::uint64_t expected_version, std::int64_t mono_now, std::int64_t max_age_ms) const {
    const std::lock_guard<std::mutex> lock(mu_);
    const auto it = entries_.find(a);
    if (it == entries_.end() || !it->second.body) return std::nullopt;
    if (mono_now - it->second.at_mono > max_age_ms || mono_now < it->second.at_mono) return std::nullopt;
    const bool cv = it->second.invalidated || (expected_version > 0 && it->second.version != expected_version);
    return StaleDashboardHit{*it->second.body, it->second.version, cv, it->second.ledger_stamp};
}

std::pair<std::shared_ptr<DashboardCache::RenderFlight>, bool> DashboardCache::join_or_start_render(
    core::BrokerType a, std::uint64_t version) {
    const std::lock_guard<std::mutex> lock(mu_);
    const std::uint64_t ep = inv_epochs_[a];
    if (const auto it = inflight_renders_.find(a);
        it != inflight_renders_.end() && it->second && it->second->epoch == ep && it->second->version == version) {
        return {it->second, false};
    }
    auto fl = std::make_shared<RenderFlight>(ep, version);
    inflight_renders_[a] = fl;
    return {std::move(fl), true};
}

void DashboardCache::finish_render(core::BrokerType a, const std::shared_ptr<RenderFlight>& flight,
                                   RenderResult result) noexcept {
    try {
        {
            const std::lock_guard<std::mutex> lock(mu_);
            if (const auto it = inflight_renders_.find(a); it != inflight_renders_.end() && it->second == flight) {
                inflight_renders_.erase(it);
            }
        }
        if (flight) flight->prom.set_value(std::move(result));
    } catch (...) {
    }
}

void DashboardCache::put(core::BrokerType a, std::uint64_t version, std::int64_t mono_now, const Json& body,
                         std::optional<std::uint64_t> expected_epoch, storage::LedgerStamp stamp) {
    auto shared = std::make_shared<const Json>(body);
    const std::lock_guard<std::mutex> lock(mu_);
    if (expected_epoch && inv_epochs_[a] != *expected_epoch) return;
    entries_[a] = Entry{version, mono_now, true, false, std::move(shared), stamp};
}

std::optional<DashboardCache::OverlayHit> DashboardCache::get_overlay_meta(
    core::BrokerType a, std::uint64_t version, std::int64_t mono_now, bool allow_any_stale, std::int64_t max_age_ms,
    std::optional<storage::LedgerStamp> expected_stamp) const {
    const std::lock_guard<std::mutex> lock(mu_);
    const auto it = overlay_entries_.find(a);
    if (it == overlay_entries_.end() || !it->second.body) return std::nullopt;
    if (mono_now < it->second.at_mono) return std::nullopt;
    // R12-19 + NEW-R12-P3-1: fail closed symmetrically whenever stamp verification is requested & either stamp is invalid!
    const bool stamp_mismatch =
        expected_stamp.has_value() &&
        (!expected_stamp->valid || !it->second.ledger_stamp.valid || it->second.ledger_stamp != *expected_stamp);
    const bool version_mismatch = it->second.invalidated || (version > 0 && it->second.version != version) || stamp_mismatch;
    const bool expired_ttl = it->second.invalidated || !it->second.quote_fresh || mono_now - it->second.at_mono > ttl_ms_;
    if (!allow_any_stale) {
        if (expired_ttl || version_mismatch) return std::nullopt;
    } else if (mono_now - it->second.at_mono > max_age_ms) {
        return std::nullopt;
    }
    return OverlayHit{*it->second.body, it->second.version, it->second.at_mono, version_mismatch,
                      allow_any_stale && (expired_ttl || version_mismatch), it->second.ledger_stamp};
}

std::optional<Json> DashboardCache::get_overlay(core::BrokerType a, std::uint64_t version, std::int64_t mono_now,
                                                bool allow_any_stale, std::int64_t max_age_ms) const {
    auto h = get_overlay_meta(a, version, mono_now, allow_any_stale, max_age_ms);
    if (!h) return std::nullopt;
    return std::move(h->body);
}

void DashboardCache::put_overlay(core::BrokerType a, std::uint64_t version, std::int64_t mono_now, const Json& body,
                                 std::optional<std::uint64_t> expected_epoch, storage::LedgerStamp stamp) {
    auto shared = std::make_shared<const Json>(body);
    const std::lock_guard<std::mutex> lock(mu_);
    if (expected_epoch && inv_epochs_[a] != *expected_epoch) return;
    overlay_entries_[a] = Entry{version, mono_now, true, false, std::move(shared), stamp};
}

std::pair<std::shared_ptr<DashboardCache::RenderFlight>, bool> DashboardCache::join_or_start_overlay(
    core::BrokerType a, std::uint64_t version) {
    const std::lock_guard<std::mutex> lock(mu_);
    const std::uint64_t ep = inv_epochs_[a];
    if (const auto it = inflight_overlays_.find(a);
        it != inflight_overlays_.end() && it->second && it->second->epoch == ep && it->second->version == version) {
        return {it->second, false};
    }
    auto fl = std::make_shared<RenderFlight>(ep, version);
    inflight_overlays_[a] = fl;
    return {std::move(fl), true};
}

void DashboardCache::finish_overlay(core::BrokerType a, const std::shared_ptr<RenderFlight>& flight,
                                    RenderResult result) noexcept {
    try {
        {
            const std::lock_guard<std::mutex> lock(mu_);
            if (const auto it = inflight_overlays_.find(a); it != inflight_overlays_.end() && it->second == flight) {
                inflight_overlays_.erase(it);
            }
        }
        if (flight) flight->prom.set_value(std::move(result));
    } catch (...) {
    }
}

std::optional<Json> DashboardCache::get_watchlist(core::BrokerType a, std::int64_t mono_now, std::int64_t max_age_ms,
                                                  bool allow_quote_stale) const {
    const std::lock_guard<std::mutex> lock(mu_);
    const auto it = wl_entries_.find(a);
    if (it == wl_entries_.end() || !it->second.body) return std::nullopt;
    if (!allow_quote_stale && !it->second.quote_fresh) return std::nullopt;
    if (mono_now - it->second.at_mono > max_age_ms || mono_now < it->second.at_mono) return std::nullopt;
    return *it->second.body;
}

void DashboardCache::put_watchlist(core::BrokerType a, std::int64_t mono_now, const Json& body) {
    const std::lock_guard<std::mutex> lock(mu_);
    wl_entries_[a] = Entry{0, mono_now, true, false, std::make_shared<const Json>(body), {}};
}

bool DashboardCache::try_claim_watchlist_warm(core::BrokerType a, std::int64_t mono_now, std::int64_t cooldown_ms) {
    const std::lock_guard<std::mutex> lock(mu_);
    const auto it = wl_warm_at_.find(a);
    if (it != wl_warm_at_.end() && mono_now >= it->second && mono_now - it->second < cooldown_ms) return false;
    wl_warm_at_[a] = mono_now;
    return true;
}

void DashboardCache::invalidate_quotes(core::BrokerType a) {
    const std::lock_guard<std::mutex> lock(mu_);
    if (const auto it = entries_.find(a); it != entries_.end()) it->second.quote_fresh = false;
    if (const auto it = overlay_entries_.find(a); it != overlay_entries_.end()) it->second.quote_fresh = false;
    if (const auto it = wl_entries_.find(a); it != wl_entries_.end()) it->second.quote_fresh = false;
}

void DashboardCache::invalidate(core::BrokerType a) {
    const std::lock_guard<std::mutex> lock(mu_);
    ++inv_epochs_[a];
    // Mark entries invalidated for fresh/same-version reads while preserving them for get_any_stale* busy-strand fallback.
    for (auto* m : {&entries_, &overlay_entries_}) {
        if (const auto it = m->find(a); it != m->end()) { it->second.invalidated = true; it->second.quote_fresh = false; it->second.ledger_stamp = {}; }
    }
    wl_entries_.erase(a);
    inflight_renders_.erase(a);
    inflight_overlays_.erase(a);
}

void DashboardCache::invalidate_all() {
    const std::lock_guard<std::mutex> lock(mu_);
    for (auto& [k, ep] : inv_epochs_) ++ep;
    for (const auto& [k, _] : entries_) ++inv_epochs_[k];
    for (const auto& [k, _] : overlay_entries_) ++inv_epochs_[k];
    entries_.clear();
    overlay_entries_.clear();
    wl_entries_.clear();
    inflight_renders_.clear();
    inflight_overlays_.clear();
}

void warm_live_watchlist_off_strand(storage::DataStore& store, core::BrokerType a, broker::IBroker* br,
                                    feeds::MarketDataProvider* md, const core::IClock& clock) {
    if (br == nullptr || core::is_paper(a)) return;
    const Json rows = dto::watchlist(store, a);
    const std::int64_t t0 = clock.now_mono_ms();
    constexpr std::int64_t kOffStrandBudgetMs = 1'200;
    std::vector<std::string> prefetch_syms;
    std::set<std::string> seen_prefetch;
    std::vector<std::string> etf_constituents;
    std::set<std::string> seen_etf;
    for (const auto& etf : store.ledger(a).list_custom_etfs_safe().valid) {
        for (const auto& c : etf.constituents) {
            if (!c.symbol.empty() && seen_etf.insert(c.symbol).second) etf_constituents.push_back(c.symbol);
        }
    }
    for (const auto& row : rows) {
        if (row.value("is_custom_etf", false)) continue;
        const std::string sym = row.value("symbol", std::string());
        if (!sym.empty() && seen_prefetch.insert(sym).second) prefetch_syms.push_back(sym);
        if (prefetch_syms.size() >= 45) break;
    }
    for (const auto& sym : etf_constituents) {
        if (prefetch_syms.size() >= 90) break;
        if (seen_prefetch.insert(sym).second) prefetch_syms.push_back(sym);
    }
    if (!prefetch_syms.empty()) {
        try {
            br->prefetch_quotes(prefetch_syms);
        } catch (const std::exception&) {
        }
    }
    const auto warm_browse = [&](const std::string& sym) {
        try {
            (void)br->get_browse_quote(sym);
        } catch (const std::exception&) {
        }
    };
    int etf_calls = 0;
    for (const auto& sym : etf_constituents) {
        if ((clock.now_mono_ms() - t0) >= kOffStrandBudgetMs || etf_calls >= 4) break;
        const auto cached = br->get_cached_quote_with_age(sym);
        const bool fresh = cached.first && cached.first->price.is_positive() &&
                           (!cached.first->is_stale || (cached.second && *cached.second < 15'000));
        if (!fresh) {
            ++etf_calls;
            warm_browse(sym);
        }
    }
    const bool fetch_sparklines = rows.size() <= 24;
    int browse_calls = 0;
    int kbar_calls = 0;
    for (const auto& row : rows) {
        if ((clock.now_mono_ms() - t0) >= kOffStrandBudgetMs) break;
        if (row.value("is_custom_etf", false)) continue;
        const std::string sym = row.value("symbol", std::string());
        if (sym.empty()) continue;
        const auto cached = br->get_cached_quote_with_age(sym);
        const bool usable = cached.first && cached.first->price.is_positive() && !cached.first->is_override &&
                            (feeds::is_tradable_source(cached.first->source) || cached.first->source == feeds::QuoteSource::TwseMis);
        const bool stale = usable && (cached.first->is_stale || (cached.second && *cached.second > kValuationStaleMs));
        const bool just_checked = cached.first && cached.second && *cached.second < 15'000;
        if ((!usable || (stale && !just_checked)) && browse_calls < 6) {
            ++browse_calls;
            warm_browse(sym);
        }
        if (fetch_sparklines && md != nullptr && kbar_calls < 2 && md->get_cached_kbars_no_network(sym, 30).bars.empty() &&
            (clock.now_mono_ms() - t0) < kOffStrandBudgetMs) {
            ++kbar_calls;
            try {
                (void)br->get_kbars_with_source(sym, 30, false, true, {});
            } catch (const std::exception&) {
            }
        }
    }
}

Json watchlist_cached_fallback(storage::DataStore& store, core::BrokerType a, broker::IBroker* br,
                               feeds::MarketDataProvider* md) {
    Json rows = dto::watchlist(store, a);
    const bool fetch_sparklines = rows.size() <= 24;
    for (auto& row : rows) {
        if (row.value("is_custom_etf", false)) continue;
        const std::string sym = row.value("symbol", std::string());
        std::optional<feeds::Quote> val;
        bool val_stale = true;
        if (br != nullptr) {
            const auto cached = br->get_cached_quote_with_age(sym);
            if (cached.first && cached.first->price.is_positive() && !cached.first->is_override &&
                (feeds::is_tradable_source(cached.first->source) || cached.first->source == feeds::QuoteSource::TwseMis)) {
                val = cached.first;
                val_stale = cached.first->is_stale || (cached.second && *cached.second > kValuationStaleMs);
            }
        }
        if (!val) continue;
        Json spark = Json::array();
        if (fetch_sparklines && md != nullptr) {
            const feeds::KbarsResult k = md->get_cached_kbars_no_network(sym, 30);
            const std::size_t from = k.bars.size() > 24 ? k.bars.size() - 24 : 0;
            for (std::size_t i = from; i < k.bars.size(); ++i) spark.push_back(num(k.bars[i].close));
        }
        if (spark.empty() && val->price.is_positive()) spark.push_back(num(val->price));
        row["price"] = num(val->price);
        row["change_pct"] = num(val->change_pct);
        row["high_52w"] = num(val->high_52w);
        row["low_52w"] = num(val->low_52w);
        row["drawdown_pct"] = num(val->drawdown_pct);
        row["is_simulated_override"] = false;
        row["source"] = std::string(feeds::to_string(val->source));
        row["is_stale"] = val_stale;
        row["quote_unavailable"] = false;
        row["sparkline"] = std::move(spark);
    }
    return rows;
}

}  // namespace gt::api
