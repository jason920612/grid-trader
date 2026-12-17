// GridTrader route C - M4-C2 dashboard & market routes (backend/main.py 3058-3260, 3792-3813):
//   GET  /api/dashboard                 lock-free from the per-account snapshot-version cache, else rendered fresh on
//                                       the account strand; + the live-only global summary
//   GET  /api/watchlist                 cached quotes only (no broker snapshot)
//   GET  /api/market/kbars/{symbol}     ?days=30..10000 / ?range=1m..max
//   POST /api/market/simulate           paper-only price override (clearing allowed everywhere) + one bot pass
//   GET  /api/signals, POST /api/signals/{id}/approve|dismiss   legacy semi-auto signals ([] / 410)
#include "api/routes_dashboard.hpp"

#include "api/dashboard_live.hpp"
#include "api/dto.hpp"
#include "api/market_book_hub.hpp"
#include "api/routes_accounts.hpp"
#include "api/screener_service.hpp"
#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/bot_evaluate.hpp"
#include "engine/bot_rules.hpp"
#include "engine/etf/etf_kbars.hpp"
#include "engine/etf/etf_nav.hpp"
#include "engine/etf/etf_rebase.hpp"
#include "engine/kbars.hpp"
#include "engine/order_guards.hpp"
#include "engine/position_protections.hpp"
#include "engine/subscriptions.hpp"
#include "engine/watchlist.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "storage/codec_common.hpp"
#include "storage/kill_marker.hpp"

#include <algorithm>
#include <atomic>
#include <set>

namespace gt::api {
namespace {

using core::BrokerType;
namespace codec = storage::codec;

feeds::MarketDataProvider* md_of(AppContext& ctx, BrokerType a) { return ctx.market_data ? ctx.market_data(a) : nullptr; }

struct RenderedDashboard { Json body; std::uint64_t version{0}; storage::LedgerStamp stamp; };

RenderedDashboard render_dashboard(AppContext& ctx, BrokerType a, std::int64_t timeout_ms = kReadTimeoutMs) {
    feeds::MarketDataProvider* md = md_of(ctx, a);
    storage::DataStore& store = ctx.store;
    engine::AccountActor& act = ctx.actor(a);  // M09: resolve AccountActor BEFORE entering strand
    struct Meta { std::uint64_t ver{0}; storage::LedgerStamp stamp; };
    auto meta = std::make_shared<Meta>();
    Json out = run_read(
        act, a,
        [&act, md, &store, a, meta](engine::EngineContext& e, engine::OrderGateway&) -> Json {
            const auto snap = act.snapshot();
            meta->ver = snap ? snap->version : 0;
            storage::LedgerStamp pre_s, post_s;
            try { pre_s = e.db().mutation_stamp(); } catch (const std::exception&) {}
            const DashboardLive live = collect_dashboard_live(e, md);
            Json d = dto::dashboard(store, a, e.now_ms(), e.now_iso(), &live, /*read_only_snapshot=*/true);
            try { post_s = e.db().mutation_stamp(); } catch (const std::exception&) {}
            meta->stamp = (pre_s.valid && post_s.valid && pre_s == post_s) ? post_s : storage::LedgerStamp{};
            return d;
        },
        timeout_ms);
    return {std::move(out), meta->ver, meta->stamp};
}

struct RenderFlightGuard {
    DashboardCache* cache; BrokerType acct; std::shared_ptr<DashboardCache::RenderFlight> fl; bool done{false};
    ~RenderFlightGuard() {
        if (!done && cache != nullptr) cache->finish_render(acct, fl, DashboardCache::RenderResult{false, {}, 500, Json("Internal Server Error"), 0, {}});
    }
};

HttpResponse dashboard(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const auto start = ctx.actor(a).snapshot();
    const std::uint64_t version = start ? start->version : 0;
    const std::int64_t mono = ctx.clock.now_mono_ms();
    const std::int64_t deadline_mono = mono + kReadTimeoutMs;
    Json body;
    std::uint64_t body_version = 0;
    storage::LedgerStamp body_stamp;
    bool served_stale = false;
    if (ctx.dashboards != nullptr) {
        // R12-19: validate main dashboard cache hit against bounded current SQLite stamp (fail closed on shift/miss!).
        const storage::LedgerStamp cur_stamp = ctx.store.try_ledger_stamp_nonblocking(a, 25).value_or(storage::LedgerStamp{});
        if (auto hit = ctx.dashboards->get_meta(a, version, mono, cur_stamp)) {
            body = std::move(hit->body); body_version = hit->version; body_stamp = hit->ledger_stamp;
        }
    }
    if (body.is_null()) {
        const bool paper = core::is_paper(a);
        std::optional<DashboardCache::StaleDashboardHit> stale;
        if (!paper && ctx.dashboards != nullptr && version > 0) {
            if (auto same = ctx.dashboards->get_stale_meta(a, version, mono, 120'000)) stale = std::move(same);
            else stale = ctx.dashboards->get_any_stale_meta(a, version, mono, 300'000);
        }
        const std::int64_t wait_ms = stale ? 2'500 : kReadTimeoutMs;
        if (ctx.dashboards != nullptr) {
            auto [flight, is_leader] = ctx.dashboards->join_or_start_render(a, version);
            if (is_leader) {
                RenderFlightGuard fguard{ctx.dashboards, a, flight, false};
                DashboardCache::RenderResult res;
                try {
                    auto [rendered, rv, rs] = render_dashboard(ctx, a, wait_ms);
                    if (rv > 0 && rs.valid) ctx.dashboards->put(a, rv, ctx.clock.now_mono_ms(), rendered, flight->epoch, rs);
                    res.body = std::make_shared<const Json>(std::move(rendered));
                    res.version = rv; res.ledger_stamp = rs; res.ok = true;
                } catch (const HttpError& err) { res.ok = false; res.error_status = err.status(); res.error_detail = err.detail(); }
                catch (const std::exception& err) { res.ok = false; res.error_status = 500; res.error_detail = err.what(); }
                catch (...) { res.ok = false; res.error_status = 500; res.error_detail = "Internal Server Error"; }
                const bool ok = res.ok; const int err_st = res.error_status; const std::uint64_t rv_done = res.version;
                const storage::LedgerStamp rs_done = res.ledger_stamp;
                Json err_det = res.error_detail; auto body_sp = res.body;
                fguard.done = true;
                ctx.dashboards->finish_render(a, flight, std::move(res));
                if (ok && body_sp) { body = *body_sp; body_version = rv_done; body_stamp = rs_done; }
                else if (stale && err_st == 503) { body = stale->body; body_version = stale->version; body_stamp = stale->ledger_stamp; served_stale = true; }
                else { throw HttpError(err_st, std::move(err_det), {}); }
            } else if (flight->fut.wait_for(std::chrono::milliseconds(wait_ms)) == std::future_status::ready) {
                const DashboardCache::RenderResult& res = flight->fut.get();
                if (res.ok && res.body) { body = *res.body; body_version = res.version > 0 ? res.version : flight->version; body_stamp = res.ledger_stamp; }
                else if (stale && res.error_status == 503) { body = stale->body; body_version = stale->version; body_stamp = stale->ledger_stamp; served_stale = true; }
                else { throw HttpError(res.error_status, res.error_detail, {}); }
            } else if (stale) { body = stale->body; body_version = stale->version; body_stamp = stale->ledger_stamp; served_stale = true; }
            else {
                throw HttpError(503, "帳號 " + std::string(core::to_string(a)) +
                                         " 讀取逾時（15s，不影響下單與其他帳號），請稍後重新整理");
            }
        } else {
            auto [rendered, rv, rs] = render_dashboard(ctx, a, kReadTimeoutMs);
            body = std::move(rendered); body_version = rv; body_stamp = rs;
        }
    }
    body["global_live_summary"] = global_live_summary(ctx, a, &body, served_stale || !body_stamp.valid, deadline_mono, body_version, body_stamp);
    fold_live_kill_switch(ctx, a, body);
    if (body.contains("summary") && body["summary"].is_object()) {
        if (served_stale || !body_stamp.valid || body["global_live_summary"].value("valuation_stale", false)) body["summary"]["valuation_stale"] = true;
        if (!body["summary"].value("valuation_stale", false) && body["global_live_summary"].is_object() &&
            body["global_live_summary"].contains("usd_twd_rate") && body["global_live_summary"]["usd_twd_rate"].is_number()) {
            body["summary"]["usd_twd_rate"] = body["global_live_summary"]["usd_twd_rate"];
        }
    }
    apply_live_combined_total_capital(body, a);
    return ok_json(body);
}

template <class D>
Json numj(D d) {
    return codec::raw_to_json(d.raw(), D::kDecimals);
}

// strategy_engine.get_watchlist: the market's catalog with browse quotes (valuation quote when usable) + a 24-close
// sparkline, then every custom ETF as a first-class row (virtual NAV, day change, 52W from its synthetic K-bars).
Json watchlist_on_strand(engine::EngineContext& e, storage::DataStore& store) {
    Json rows = dto::watchlist(store, e.account());
    const bool paper = e.profile().paper;
    broker::IBroker& br = e.broker();
    const std::int64_t t0 = e.mono_ms();
    // P2-1 / off-strand isolation: live/sim GET /api/watchlist warms quotes off-strand in warm_live_watchlist_off_strand()
    // and strictly reads cached quotes & cached K-bars here so the trading strand never blocks or stalls monitor cycles.
    const std::int64_t kBrowseBudgetMs = 2500;
    const bool fetch_sparklines = rows.size() <= 24;
    std::map<std::string, storage::CustomEtf> etf_by_id;
    std::vector<std::string> etf_constituent_syms;
    std::set<std::string> seen_etf_syms;
    for (const auto& row : rows) {
        if (!row.value("is_custom_etf", false)) continue;
        const std::string id = row.value("custom_etf_id", std::string());
        if (id.empty() || etf_by_id.count(id) != 0) continue;
        if (auto etf = e.db().get_custom_etf(id)) {
            for (const auto& c : etf->constituents) {
                if (!c.symbol.empty() && seen_etf_syms.insert(c.symbol).second) etf_constituent_syms.push_back(c.symbol);
            }
            etf_by_id.emplace(id, std::move(*etf));
        }
    }
    engine::etf::QuoteMap shared_etf_quotes;
    for (const auto& sym : etf_constituent_syms) {
        const bool within_budget = (e.mono_ms() - t0) < kBrowseBudgetMs;
        std::optional<feeds::Quote> q;
        if (paper) {
            if (within_budget) {
                q = engine::safe_quote(e, sym);
            } else if (const auto cached = br.get_cached_quote_with_age(sym); cached.first) {
                q = cached.first;
            }
        } else if (const auto cached = br.get_cached_quote_with_age(sym); cached.first) {
            q = cached.first;
        }
        if (q) {
            shared_etf_quotes.emplace(sym, std::move(*q));
        } else {
            feeds::Quote blank;
            blank.symbol = sym;
            blank.is_stale = true;
            blank.source = feeds::QuoteSource::Snapshot;
            shared_etf_quotes.emplace(sym, std::move(blank));
        }
    }
    for (auto& row : rows) {
        if (row.value("is_custom_etf", false)) {
            const std::string id = row.value("custom_etf_id", std::string());
            const auto eit = etf_by_id.find(id);
            if (eit == etf_by_id.end()) continue;
            const storage::CustomEtf& etf = eit->second;
            const Json en = engine::etf::enrich_custom_etf(e, etf, &shared_etf_quotes);
            const bool verified = en.value("nav_verified", true);
            const core::Px nav = en.contains("virtual_nav") && en["virtual_nav"].is_number()
                                     ? engine::r2(core::Px::from_raw(codec::number_to_raw(en["virtual_nav"], core::Px::kDecimals, {}, "nav")))
                                     : engine::r2(etf.base_nav);
            bool any_stale = false;
            if (en.contains("constituents")) {
                for (const auto& c : en["constituents"]) any_stale = any_stale || c.value("is_stale", false);
            }
            row["price"] = numj(nav);
            if (en.contains("day_change_pct") && en["day_change_pct"].is_number()) row["change_pct"] = en["day_change_pct"];
            Json spark = Json::array();
            engine::etf::WatchlistEtfStats st;
            if (verified) {  // exact port of get_watchlist's synthetic 252-bar series (cached real / simulated 260 bars)
                st = engine::etf::watchlist_etf_stats(e, etf, shared_etf_quotes, nav);
                for (const auto& p : st.sparkline) spark.push_back(numj(p));
            }
            row["high_52w"] = numj(st.high_52w);
            row["low_52w"] = numj(st.low_52w);
            row["drawdown_pct"] = numj(st.drawdown_pct);
            row["source"] = verified ? "custom_etf_nav" : "snapshot";
            row["is_stale"] = verified ? any_stale : true;
            row["quote_unavailable"] = !verified;
            row["sparkline"] = std::move(spark);
            continue;
        }
        const std::string sym = row.value("symbol", std::string());
        const bool within_budget = (e.mono_ms() - t0) < kBrowseBudgetMs;
        feeds::Quote q;
        bool has_browse_q = false;
        std::optional<feeds::Quote> val;
        bool val_stale = false;
        if (paper) {
            if (within_budget) {
                try {
                    q = br.get_browse_quote(sym);
                    has_browse_q = true;
                } catch (const std::exception&) {
                    has_browse_q = false;
                }
            } else if (const auto cached = br.get_cached_quote_with_age(sym); cached.first) {
                q = *cached.first;
                has_browse_q = true;
            }
            if (!has_browse_q) continue;
            val = q;
        } else {
            const auto cached = br.get_cached_quote_with_age(sym);
            if (cached.first && engine::quote_usable_for_valuation(e, *cached.first)) {
                val = cached.first;
                val_stale = cached.first->is_stale || (cached.second && *cached.second > 900'000);
            } else if (cached.first && cached.first->price.is_positive()) {
                q = *cached.first;
                has_browse_q = true;
            }
            if (!val && !has_browse_q) continue;
        }
        const bool no_live = !paper && !val;
        const feeds::Quote& d = val ? *val : q;
        Json spark = Json::array();
        if (fetch_sparklines) {
            feeds::KbarsResult k;
            if (!paper && e.market_data() != nullptr) {
                // Daily sparklines stay valid for 24h in cache; never stall live strands on network fetches.
                k = e.market_data()->get_cached_kbars_no_network(sym, 30);
            } else if (paper && (e.mono_ms() - t0) < kBrowseBudgetMs) {
                try {
                    k = br.get_kbars_with_source(sym, 30, paper, true, {});
                } catch (const std::exception&) {
                    k = {};
                }
            }
            const std::size_t from = k.bars.size() > 24 ? k.bars.size() - 24 : 0;
            for (std::size_t i = from; i < k.bars.size(); ++i) spark.push_back(numj(k.bars[i].close));
            if (spark.empty() && !no_live && d.price.is_positive()) spark.push_back(numj(d.price));
        } else if (!no_live && d.price.is_positive()) {
            spark.push_back(numj(d.price));
        }
        row["price"] = numj(d.price);
        row["change_pct"] = numj(d.change_pct);
        row["high_52w"] = numj(d.high_52w);
        row["low_52w"] = numj(d.low_52w);
        row["drawdown_pct"] = numj(d.drawdown_pct);
        row["is_simulated_override"] = no_live ? false : d.is_override;
        row["source"] = std::string(feeds::to_string(no_live ? q.source : d.source));
        row["is_stale"] = no_live ? true : val_stale;
        row["quote_unavailable"] = no_live;
        row["sparkline"] = std::move(spark);
    }
    return rows;
}

void schedule_watchlist_sub_sync(engine::AccountActor* actor, int chunks_left) {
    if (actor == nullptr || chunks_left <= 0) return;
    // R2 P2-1: re-post directly on the captured actor (never call back into AccountManager from the strand,
    // which would deadlock with AccountManager::shutdown() holding its mutex during quiesce()).
    actor->post_async([actor, chunks_left](engine::EngineContext& e, engine::OrderGateway&) {
        if (!e.broker().is_healthy()) return;
        const auto wl = engine::watchlist_symbols(e);
        const auto plan = engine::plan_subscriptions(e, wl);
        if (!engine::subscription_apply_needed(e, plan)) return;
        (void)engine::apply_subscriptions(e, plan);
        // P2-2: if broker chunked a large watchlist delta, yield to the back of the actor queue so orders run first.
        if (chunks_left > 1 && e.broker().is_healthy() && engine::subscription_apply_needed(e, plan)) {
            schedule_watchlist_sub_sync(actor, chunks_left - 1);
        }
    });
}

void sync_market_watchlist_side_effects(AppContext& ctx, core::Market market) {
    for (const BrokerType aid : storage::kAccountIds) {
        if (core::market_of(aid) != market) continue;
        if (ctx.dashboards != nullptr) ctx.dashboards->invalidate(aid);
        ctx.refresh(aid);
        if (!core::is_paper(aid) && ctx.manager.has(aid)) {
            schedule_watchlist_sub_sync(&ctx.manager.actor(aid), 5);
        }
    }
}

HttpResponse watchlist(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    storage::DataStore& store = ctx.store;
    const bool paper = core::is_paper(a);
    const std::int64_t now = ctx.clock.now_mono_ms();
    if (!paper && ctx.dashboards != nullptr) {
        if (auto hit = ctx.dashboards->get_watchlist(a, now, 2'000)) return ok_json(*hit);
    }
    std::shared_ptr<broker::IBroker> br = !paper && ctx.existing_broker ? ctx.existing_broker(a) : nullptr;
    feeds::MarketDataProvider* md = md_of(ctx, a);
    if (!paper && br != nullptr && (ctx.dashboards == nullptr || ctx.dashboards->try_claim_watchlist_warm(a, now, 2'000))) {
        warm_live_watchlist_off_strand(store, a, br.get(), md, ctx.clock);
    }
    const std::int64_t strand_timeout = paper ? kReadTimeoutMs : 2'500;
    try {
        Json body = ctx.read(
            a, [&store](engine::EngineContext& e, engine::OrderGateway&) { return watchlist_on_strand(e, store); },
            strand_timeout);
        if (!paper && ctx.dashboards != nullptr) ctx.dashboards->put_watchlist(a, ctx.clock.now_mono_ms(), body);
        return ok_json(body);
    } catch (const HttpError& err) {
        if (paper || err.status() != 503) throw;
        if (ctx.dashboards != nullptr) {
            if (auto stale = ctx.dashboards->get_watchlist(a, ctx.clock.now_mono_ms(), 120'000, true)) {
                return ok_json(*stale);
            }
        }
        return ok_json(watchlist_cached_fallback(store, a, br.get(), md));
    }
}

HttpResponse add_watchlist_symbol(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const core::Market m = core::market_of(a);
    const Json body = require_object_body(req);
    std::vector<engine::WatchlistAddItem> items;
    const auto push_one = [&](const std::string& sym, std::string name_zh, std::string note, std::string sector,
                              std::string category) {
        const std::string stripped = core::text::ascii_upper(core::text::py_strip(sym));
        if (stripped.empty()) return;
        // P2-7: validate every symbol BEFORE screener lookup and cap batch size up front.
        std::string clean;
        try {
            clean = engine::validate_symbol_for_market(m, stripped);
        } catch (const engine::EngineError& e) {
            throw HttpError(400, std::string(e.what()));
        } catch (const std::logic_error& e) {
            throw HttpError(400, std::string(e.what()));
        }
        if (ctx.screener != nullptr && (name_zh.empty() || sector.empty() || category.empty())) {
            if (const auto found = ctx.screener->find_one(m, clean)) {
                if (name_zh.empty()) name_zh = found->name;
                if (sector.empty()) sector = found->sector;
                if (category.empty()) category = found->asset_type == "etf" ? "wide_grid" : "core_stock";
            }
        }
        items.push_back({std::move(clean), std::move(name_zh), std::move(note), std::move(sector), std::move(category)});
    };
    if (body.contains("symbols") && body["symbols"].is_array()) {
        if (body["symbols"].size() > engine::kMaxWatchlistSymbols) {
            throw HttpError(400, "單次批次加入不可超過 " + std::to_string(engine::kMaxWatchlistSymbols) + " 檔標的");
        }
        for (const auto& s : body["symbols"]) {
            if (s.is_string()) push_one(s.get<std::string>(), "", "", "", "");
            else if (s.is_object()) {
                push_one(s.value("symbol", std::string()), s.value("name_zh", std::string()), s.value("note", std::string()),
                         s.value("sector", std::string()), s.value("category", std::string()));
            }
        }
    } else if (body.contains("symbol") && body["symbol"].is_string()) {
        push_one(body["symbol"].get<std::string>(), body.value("name_zh", std::string()), body.value("note", std::string()),
                 body.value("sector", std::string()), body.value("category", std::string()));
    }
    if (items.empty()) throw HttpError(400, "請提供要加入自選的標的代號 symbol");

    MutationOptions o;
    o.unknown_outcome_on_timeout = false;
    Json res;
    try {
        res = ctx.mutate(a, o, [items](engine::EngineContext& e, engine::OrderGateway&) -> Json {
            // P2-7: atomic all-or-nothing batch write (never leaves partial writes without side-effects).
            const auto entries = engine::watchlist_add_batch(e, items);
            Json added = Json::array();
            for (const auto& entry : entries) {
                added.push_back(Json{{"symbol", entry.symbol},
                                     {"name_zh", entry.name_zh},
                                     {"sector", entry.sector},
                                     {"category", entry.category},
                                     {"builtin", entry.builtin}});
            }
            return Json{{"ok", true}, {"added", std::move(added)}, {"watchlist_symbols", engine::watchlist_symbols(e)}};
        });
    } catch (const engine::EngineError& e) {
        throw HttpError(400, std::string(e.what()));
    } catch (const std::logic_error& e) {
        throw HttpError(400, std::string(e.what()));
    }
    sync_market_watchlist_side_effects(ctx, m);
    return ok_json(res);
}

HttpResponse remove_watchlist_symbol(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const BrokerType a = ctx.account_of(req);
    const core::Market m = core::market_of(a);
    const std::string sym = core::text::ascii_upper(core::text::py_strip(p.at("symbol")));
    if (sym.empty()) throw HttpError(400, "標的代號不可為空");
    MutationOptions o;
    o.unknown_outcome_on_timeout = false;
    Json res;
    try {
        res = ctx.mutate(a, o, [sym](engine::EngineContext& e, engine::OrderGateway&) -> Json {
            const bool removed = engine::watchlist_remove(e, sym);
            return Json{{"ok", true}, {"symbol", sym}, {"removed", removed}, {"watchlist_symbols", engine::watchlist_symbols(e)}};
        });
    } catch (const engine::EngineError& e) {
        throw HttpError(400, std::string(e.what()));
    }
    sync_market_watchlist_side_effects(ctx, m);
    return ok_json(res);
}

// main.py _validate_kbar_range
std::optional<std::string> kbar_range(const HttpRequest& req) {
    const auto raw = req.query_param("range");
    if (!raw || core::text::py_strip(*raw).empty()) return std::nullopt;
    std::string rk = core::text::ascii_lower(core::text::py_strip(*raw));
    if (rk == "all") rk = "max";
    for (const char* k : {"1m", "3m", "6m", "1y", "3y", "5y", "10y", "max"}) {
        if (rk == k) return rk;
    }
    throw HttpError(400, "無效的 K 線區間：" + *raw);
}

// free_market_data.range_key_to_start_date (nullopt = all history).
std::optional<std::string> range_start(const std::string& rk, core::CivilDate today) {
    if (rk == "max") return std::nullopt;
    int months = 0;
    int years = 0;
    if (rk == "1m") months = 1;
    else if (rk == "3m") months = 3;
    else if (rk == "6m") months = 6;
    else if (rk == "1y") years = 1;
    else if (rk == "3y") years = 3;
    else if (rk == "5y") years = 5;
    else years = 10;
    core::CivilDate d = today;
    if (months > 0) {
        int m = today.month - months;
        int y = today.year;
        while (m <= 0) {
            m += 12;
            --y;
        }
        d.year = y;
        d.month = m;
        d.day = std::min(today.day, 28);
    } else {
        d.year = today.year - years;
        if (!core::is_valid(d)) d.day = 28;
    }
    return core::to_iso(d);
}

HttpResponse kbars(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const std::int64_t days = query_int(req, "days", 120, NumBounds{"", "30", "", "10000"});
    const BrokerType a = ctx.account_of(req);
    const auto sym = codec::normalize_symbol(p.at("symbol"));
    if (!sym) throw HttpError(400, "無效的標的代號格式");
    const auto rk = kbar_range(req);
    feeds::MarketDataProvider* md = md_of(ctx, a);
    storage::KbarStore* ks = ctx.kbar_store;
    const std::int64_t timeout = (rk && (*rk == "3y" || *rk == "5y" || *rk == "10y" || *rk == "max")) || days > 450 ? 30'000 : kReadTimeoutMs;
    return ok_json(ctx.read(
        a,
        [md, ks, s = *sym, days, rk](engine::EngineContext& e, engine::OrderGateway&) -> Json {
            std::optional<std::string> start;
            int n = static_cast<int>(days);
            if (rk) {
                const auto z = e.market() == core::Market::TW ? core::to_taipei(e.now_ms()) : core::to_new_york(e.now_ms());
                const core::CivilDate today = z.local.date;
                start = range_start(*rk, today);
                const bool use_long = !start || *start < core::to_iso(core::add_days(today, -600));
                n = use_long ? 10'000 : 450;
            }
            engine::KbarsPayload kp = engine::load_symbol_kbars(e, md, ks, s, n);
            if (start && !kp.bars.empty()) {
                std::vector<storage::KBar> sliced;
                for (const auto& b : kp.bars) {
                    if (b.time >= *start) sliced.push_back(b);
                }
                if (sliced.size() >= 2) kp.bars = std::move(sliced);
                else if (kp.bars.size() > 2) kp.bars.erase(kp.bars.begin(), kp.bars.end() - 2);
            }
            Json j = kp.to_json();
            Json out = Json::object();
            out["symbol"] = s;
            out["quote"] = kp.quote ? quote_json(*kp.quote) : Json();
            out["bars"] = j["bars"];
            out["data_source"] = j["data_source"];
            Json h = Json::object();
            h["range"] = rk ? Json(*rk) : Json();
            for (auto it = j["history"].begin(); it != j["history"].end(); ++it) h[it.key()] = it.value();
            out["history"] = std::move(h);
            return out;
        },
        timeout));
}

// etf_bot.simulate_custom_etf_nav: scale every constituent's simulated price so the NAV lands on the target.
Json simulate_etf_nav(engine::EngineContext& e, feeds::MarketDataProvider& md, const storage::CustomEtf& etf,
                      std::optional<core::Px> target) {
    std::set<std::string> syms;
    for (const auto& c : etf.constituents) syms.insert(c.symbol);
    for (const auto& b : e.db().list_bots_safe().valid) {
        if (b.custom_etf_id && *b.custom_etf_id == etf.id) {
            for (const auto& c : b.etf_constituents) {
                if (c.shares.is_positive()) syms.insert(c.symbol);
            }
        }
    }
    const auto nav_now = [&]() {
        engine::etf::QuoteMap qm;
        for (const auto& c : etf.constituents) qm[c.symbol] = e.broker().get_quote(c.symbol);
        return engine::etf::evaluate_virtual_nav(e, etf, qm);
    };
    if (!target) {
        for (const auto& s : syms) md.clear_override(s);
    } else {
        const auto ev = nav_now();
        if (ev.held || !ev.nav.is_positive()) {
            std::string bad;
            for (const auto& x : ev.missing) bad += (bad.empty() ? "" : "、") + x;
            for (const auto& x : ev.unverified) bad += (bad.empty() ? "" : "、") + x;
            throw engine::EngineError("自組 ETF " + etf.ticker + " 無法模擬：成分股 " + (bad.empty() ? std::string("—") : bad) +
                                      " 報價或拆合股尚未驗證");
        }
        for (const auto& s : syms) {
            const core::Px px = e.broker().get_quote(s).price;
            md.set_override(s, core::Px::from_raw(core::mul_div_or_throw(px.raw(), target->raw(), ev.nav.raw(), core::Round::HalfEven)));
        }
    }
    const core::Px nav = engine::r2(nav_now().nav);
    Json q = Json::object();
    q["symbol"] = etf.ticker;
    for (const char* k : {"price", "prev_close"}) q[k] = codec::raw_to_json(nav.raw(), core::Px::kDecimals);
    q["change_pct"] = codec::raw_to_json(0, 2);
    for (const char* k : {"high_52w", "low_52w"}) q[k] = codec::raw_to_json(nav.raw(), core::Px::kDecimals);
    q["drawdown_pct"] = codec::raw_to_json(0, 2);
    q["timestamp"] = e.now_iso();
    q["source"] = "custom_etf_nav";
    q["is_override"] = target.has_value();
    q["is_stale"] = false;
    q["high_52w_is_live"] = true;
    q["extended_price"] = nullptr;
    q["extended_change_pct"] = nullptr;
    q["extended_session"] = nullptr;
    q["extended_hours_supported"] = false;
    q["rth_session_ready"] = true;
    q["is_halted"] = false;
    q["split_adjusted_through_date"] = "";
    return q;
}

HttpResponse simulate(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    const std::string raw_sym = m.str("symbol");
    const auto price = m.opt_dec<core::Px>("price");
    v.check();
    const auto sym = codec::normalize_symbol(raw_sym);
    if (!sym) throw HttpError(400, "無效的標的代號格式");
    feeds::MarketDataProvider* md = md_of(ctx, a);
    const bool paper = core::is_paper(a);
    if (price) {
        if (!paper || md == nullptr || !md->allow_overrides()) {
            throw HttpError(403, "模擬調價僅限紙上模擬（Paper）帳號使用；永豐模擬／實盤與 IBKR 帳號使用真實行情，已鎖定禁止覆寫報價");
        }
        if (!price->is_positive()) throw HttpError(400, "模擬價格必須大於 0");
    }
    storage::DataStore& store = ctx.store;
    MutationOptions o;
    o.unknown_outcome_on_timeout = false;
    o.on_late = [&ctx, a](const Json& r) {
        if (r.contains("events") && r["events"].is_array() && !r["events"].empty()) {
            ctx.notify_json(a, r["events"]);
            ctx.refresh(a, r["events"]);
        } else {
            ctx.refresh(a);
        }
    };
    Json res;
    auto sim_stamp = std::make_shared<storage::LedgerStamp>();
    try {
        res = ctx.mutate(a, o, [md, &store, a, s = *sym, price, paper, sim_stamp](engine::EngineContext& e, engine::OrderGateway& gw) -> Json {
            std::optional<storage::CustomEtf> etf;
            if (md != nullptr && md->allow_overrides()) {
                for (const auto& x : e.db().list_custom_etfs_safe().valid) {
                    if (core::text::ascii_upper(x.ticker) == s) etf = x;
                }
            }
            Json q;
            if (etf) {
                q = simulate_etf_nav(e, *md, *etf, price);
            } else if (price) {
                q = quote_json(md->set_override(s, *price));
            } else {
                q = quote_json(md != nullptr && md->allow_overrides() ? md->clear_override(s) : e.broker().get_quote(s));
            }
            Json evs = Json::array();
            if (paper) {
                auto bot_evs = engine::evaluate_bots(e, gw);
                auto prot_evs = engine::evaluate_position_protections(e, gw, s);
                bot_evs.insert(bot_evs.end(), prot_evs.begin(), prot_evs.end());
                evs = events_to_json(bot_evs);
            }
            e.touch();
            storage::LedgerStamp pre_s, post_s;
            try { pre_s = e.db().mutation_stamp(); } catch (const std::exception&) {}
            const DashboardLive live = collect_dashboard_live(e, md);
            Json out = Json::object();
            out["quote"] = std::move(q);
            out["events"] = std::move(evs);
            out["dashboard"] = dto::dashboard(store, a, e.now_ms(), e.now_iso(), &live, /*read_only_snapshot=*/true);
            try { post_s = e.db().mutation_stamp(); } catch (const std::exception&) {}
            *sim_stamp = (pre_s.valid && post_s.valid && pre_s == post_s) ? post_s : storage::LedgerStamp{};
            return out;
        });
    } catch (const engine::EngineError& e) { throw HttpError(400, std::string(e.what())); }
    catch (const std::logic_error& e) { throw HttpError(400, std::string(e.what())); }
    if (ctx.dashboards != nullptr) ctx.dashboards->invalidate(a);
    if (!res["events"].empty()) ctx.notify_json(a, res["events"]);
    ctx.refresh(a, res["events"]);
    const auto post_sim = ctx.actor(a).snapshot();
    const std::uint64_t sim_ver = post_sim ? post_sim->version : 0;
    const bool sim_stale = !sim_stamp->valid;
    res["dashboard"]["global_live_summary"] =
        global_live_summary(ctx, a, &res["dashboard"], sim_stale, std::nullopt, sim_ver, *sim_stamp);
    if (sim_stale && res["dashboard"].contains("summary") && res["dashboard"]["summary"].is_object()) {
        res["dashboard"]["summary"]["valuation_stale"] = true;
    }
    fold_live_kill_switch(ctx, a, res["dashboard"]);
    apply_live_combined_total_capital(res["dashboard"], a);
    return ok_json(res);
}

HttpResponse orderbook(AppContext& ctx, const HttpRequest& req, const RouteParams& p) {
    const BrokerType a = ctx.account_of(req);
    const auto sym_opt = codec::normalize_symbol(p.at("symbol"));
    if (!sym_opt) throw HttpError(400, "無效的標的代號格式");
    const core::Market mkt = core::market_of(a);
    std::string sym = *sym_opt;
    if (mkt == core::Market::TW) {
        for (const std::string_view suf : {std::string_view(".TWO"), std::string_view(".TW")}) {
            if (sym.size() > suf.size() && sym.compare(sym.size() - suf.size(), suf.size(), suf) == 0) {
                sym = sym.substr(0, sym.size() - suf.size());
                break;
            }
        }
    }
    const std::string raw_lot = core::text::ascii_lower(core::text::py_strip(req.query_param("lot").value_or("common")));
    if (!raw_lot.empty() && raw_lot != "common" && raw_lot != "odd") {
        throw HttpError(400, "無效的盤口類型，僅支援 common 或 odd");
    }
    const bool odd = (mkt == core::Market::TW) && (raw_lot == "odd");
    // P1-05: If Paper / PaperTw has a simulated price override on this symbol, NEVER mix real broker orderbook data!
    if (a == BrokerType::Paper || a == BrokerType::PaperTw) {
        if (feeds::MarketDataProvider* md = md_of(ctx, a)) {
            const auto ovs = md->overrides();
            if (const auto oit = ovs.find(sym); oit != ovs.end()) {
                return ok_json(Json{
                    {"symbol", sym}, {"market", mkt == core::Market::TW ? "TW" : "US"},
                    {"lot", odd ? "odd" : "common"}, {"tier", "sim"}, {"live_subscribed", false},
                    {"depth_levels", mkt == core::Market::TW ? 5 : 1}, {"source", "simulated_override"},
                    {"stale", true}, {"session", ""}, {"updated_at", core::format_iso_utc(ctx.now_ms())},
                    {"bids", Json::array()}, {"asks", Json::array()}, {"total_bid_vol", 0}, {"total_ask_vol", 0},
                    {"bid_ratio_pct", nullptr}, {"ask_ratio_pct", nullptr}, {"spread", nullptr},
                    {"spread_pct", nullptr}, {"bid_side_total_vol", nullptr}, {"ask_side_total_vol", nullptr},
                    {"last_price", codec::raw_to_json(oit->second.raw(), core::Px::kDecimals)},
                    {"change_pct", nullptr}, {"trades", Json::array()},
                });
            }
        }
    }
    // P1-05: strict simulation/live isolation — ONLY ShioajiLive/TwLive & ShioajiSim/TwSim may control broker focus or
    // MarketBookHub::focus_.  Paper / PaperTw / Ibkr get a strictly read-only cache view (ZERO sidecar RPC / focus theft).
    bool is_live = true;
    bool can_control_focus = false;
    BrokerType stream_acct = a;
    if (a == BrokerType::ShioajiLive || a == BrokerType::ShioajiTwLive) {
        is_live = true;
        can_control_focus = true;
    } else if (a == BrokerType::ShioajiSim || a == BrokerType::ShioajiTwSim) {
        is_live = false;
        can_control_focus = true;
    } else if (a == BrokerType::Paper || a == BrokerType::Ibkr) {
        stream_acct = BrokerType::ShioajiLive;
        is_live = true;
    } else if (a == BrokerType::PaperTw) {
        stream_acct = BrokerType::ShioajiTwLive;
        is_live = true;
    }
    std::shared_ptr<broker::IBroker> stream_br = ctx.existing_broker ? ctx.existing_broker(stream_acct) : nullptr;
    bool live_subscribed = false;
    std::optional<broker::LiveBookEvent> fallback_hint;
    std::optional<feeds::Quote> quote_hint;
    if (stream_br) {
        if (can_control_focus) {
            try {
                live_subscribed = stream_br->set_book_focus(sym, odd);
            } catch (const std::exception&) {
                live_subscribed = false;
            }
        }
        if (!odd) {  // P2-03: never use common-lot snapshot hint for TW odd-lot book
            try {
                fallback_hint = stream_br->snapshot_book_hint(sym);
            } catch (const std::exception&) {
            }
        }
        try {
            quote_hint = stream_br->get_cached_quote(sym);
        } catch (const std::exception&) {
        }
        if (can_control_focus && !fallback_hint && !quote_hint && stream_br->is_healthy()) {
            try {
                feeds::Quote q = stream_br->get_browse_quote(sym);
                if (q.price.is_positive()) quote_hint = std::move(q);
                if (!odd) fallback_hint = stream_br->snapshot_book_hint(sym);
            } catch (const std::exception&) {
            }
        }
    }
    if (!quote_hint) {
        if (feeds::MarketDataProvider* md = md_of(ctx, a)) {
            const feeds::Quote q = md->cached_raw_quote_no_override(sym);
            if (q.price.is_positive()) quote_hint = q;
        }
    }
    if (ctx.market_book == nullptr) {
        return ok_json(Json{{"symbol", sym}, {"market", mkt == core::Market::TW ? "TW" : "US"}, {"lot", odd ? "odd" : "common"},
                            {"live_subscribed", false}, {"depth_levels", mkt == core::Market::TW ? 5 : 1},
                            {"source", "unavailable"}, {"bids", Json::array()}, {"asks", Json::array()}, {"trades", Json::array()}});
    }
    if (can_control_focus) ctx.market_book->set_focus(mkt, is_live, sym, odd);
    return ok_json(ctx.market_book->snapshot_json(mkt, is_live, sym, odd, fallback_hint, quote_hint, live_subscribed, ctx.now_ms()));
}

HttpResponse signals_gone(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    (void)ctx.account_of(req);
    throw HttpError(410, "已移除半自動待放行訊號機制，所有機器人委託皆由系統自動送出");
}

}  // namespace

void register_dashboard_routes(RouteTable& t) {
    t.add("GET", "/api/dashboard", dashboard);
    t.add("GET", "/api/watchlist", watchlist);
    t.add("POST", "/api/watchlist", add_watchlist_symbol);
    t.add("DELETE", "/api/watchlist/{symbol}", remove_watchlist_symbol);
    t.add("GET", "/api/market/kbars/{symbol}", kbars);
    t.add("GET", "/api/market/orderbook/{symbol}", orderbook);
    t.add("POST", "/api/market/simulate", simulate);
    t.add("GET", "/api/signals", [](AppContext& ctx, const HttpRequest& req, const RouteParams&) {
        (void)ctx.account_of(req);
        return ok_json(Json::array());
    });
    t.add("POST", "/api/signals/{signal_id}/approve", signals_gone);
    t.add("POST", "/api/signals/{signal_id}/dismiss", signals_gone);
}

}  // namespace gt::api
