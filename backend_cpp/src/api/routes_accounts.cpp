// GridTrader route C - M4-C2 multi-account routes (backend/main.py 2629-2977, engine/account_manager.py):
//   GET  /api/accounts                          every account summary + the live-only global net worth
//   POST /api/accounts/switch                   foreground account (entering a live account needs confirmation)
//   POST /api/accounts/copy-shioaji-credentials same-tier Shioaji key / CA copy (cross tier only when confirmed)
//   POST /api/accounts/kill-all                 lock-free latch of every target first, then persist + cancel
#include "api/routes_accounts.hpp"

#include "api/dashboard_live.hpp"
#include "api/dto.hpp"
#include "core/text.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "notify/format.hpp"
#include "storage/codec_settings.hpp"
#include "storage/kill_marker.hpp"

namespace gt::api {
namespace {

using core::BrokerType;
namespace codec = storage::codec;

constexpr std::string_view kAccountLiterals[] = {"paper", "shioaji_sim", "shioaji_live", "ibkr", "paper_tw", "shioaji_tw_sim",
                                                 "shioaji_tw_live"};

BrokerType account_literal(BodyModel& m, const char* key) {
    const std::string v = m.literal(key, {kAccountLiterals[0], kAccountLiterals[1], kAccountLiterals[2], kAccountLiterals[3],
                                          kAccountLiterals[4], kAccountLiterals[5], kAccountLiterals[6]});
    return core::parse_enum<BrokerType>(v).value_or(BrokerType::Paper);
}

// The engine half of AccountManager.get_account_summary: broker status, kill latch, reconciliation status and the
// holdings valued exactly like GET /api/dashboard (only when something is held).
Json compute_live_overlay(AppContext& ctx, BrokerType a, std::int64_t deadline_mono, std::uint64_t& rendered_ver,
                          storage::LedgerStamp& rendered_stamp) {
    feeds::MarketDataProvider* md = ctx.market_data ? ctx.market_data(a) : nullptr;
    storage::DataStore& store = ctx.store;
    engine::AccountActor& act = ctx.actor(a);
    struct RenderMeta {
        std::uint64_t ver{0};
        storage::LedgerStamp stamp;
    };
    auto meta = std::make_shared<RenderMeta>();
    const std::int64_t timeout_ms = deadline_mono - ctx.clock.now_mono_ms();
    if (timeout_ms <= 0) throw HttpError(503, "帳號讀取逾時");
    Json out = run_read(
        act, a,
        [&act, md, &store, a, meta, deadline_mono](engine::EngineContext& e, engine::OrderGateway&) -> Json {
            const auto rem_sql_ms = [&]() -> int {
                const std::int64_t rem = deadline_mono - e.mono_ms();
                if (rem <= 0) throw HttpError(503, "帳號讀取逾時");
                return static_cast<int>(std::clamp<std::int64_t>(rem, 1, 50));
            };
            const auto snap_v = act.snapshot();
            meta->ver = snap_v ? snap_v->version : 0;
            Json o = Json::object();
            const auto st = e.broker().get_status();
            o["connected"] = st.connected;
            o["broker_healthy"] = e.broker().is_healthy();
            o["broker_account_id"] = st.account_id;
            o["broker_message"] = st.message;
            o["subscribed_count"] = st.subscribed_count;
            o["subscription_limit"] = st.subscription_limit;
            o["usage_bytes"] = st.usage ? Json(st.usage->bytes) : Json();
            o["usage_limit_bytes"] = st.usage ? Json(st.usage->limit_bytes) : Json();
            o["usage_remaining_bytes"] = st.usage ? Json(st.usage->remaining_bytes) : Json();
            o["kill_latched"] = e.kill().latched();
            const Json& rec = e.runtime().last_reconciliation;
            if (rec.is_object() && rec.contains("status")) o["reconciliation_status"] = rec["status"];
            // R12-19 + R12-20: strictly read-only MVCC + bounded SQLite busy timeout (<= 50ms & remaining deadline) +
            // before/after mutation_stamp bracketing so an ordinary SQLite write lock can NEVER stall the actor strand!
            storage::LedgerStamp pre_stamp;
            storage::LedgerStamp post_stamp;
            storage::PortfolioSnapshot snap;
            storage::AppSettings s;
            bool held = false;
            {
                auto h = store.try_acquire_nonblocking(a, rem_sql_ms());
                if (!h || !h->ledger || !h->ledger->available() || !h->config || !h->config->available())
                    throw HttpError(503, "帳號暫忙");
                try {
                    const auto now_mono = [&e] { return e.mono_ms(); };
                    storage::ScopedReadDeadline ledger_budget(h->ledger->db(), deadline_mono, now_mono);
                    storage::ScopedReadDeadline config_budget(h->config->db(), deadline_mono, now_mono);
                    pre_stamp = h->ledger->mutation_stamp();
                    snap = h->ledger->portfolio_snapshot_readonly(e.now_iso());
                    for (const auto& b : snap.bots.valid) held = held || b.total_shares.is_positive();
                    for (const auto& m : snap.manual_positions.valid) held = held || m.shares.is_positive();
                    for (const auto& x : snap.custom_etfs.valid) {
                        for (const auto& c : x.constituents) held = held || c.shares.is_positive();
                    }
                    if (held) s = store.settings_for_acquired(a, *h->ledger, *h->config, *h->secrets);
                    else post_stamp = h->ledger->mutation_stamp();
                } catch (const storage::SqliteError& err) {
                    if (err.busy()) throw HttpError(503, "帳號暫忙");
                    throw;
                }
            }
            if (held) {
                DashboardLive live;
                try {
                    live = collect_dashboard_live(e, md, &snap, &s, deadline_mono);
                } catch (const storage::SqliteError& err) {
                    if (err.busy()) throw HttpError(503, "帳號暫忙");
                    throw;
                }
                auto h2 = store.try_acquire_nonblocking(a, rem_sql_ms());
                if (!h2 || !h2->ledger || !h2->ledger->available()) throw HttpError(503, "帳號暫忙");
                try {
                    storage::ScopedReadDeadline ledger_budget(h2->ledger->db(), deadline_mono, [&e] { return e.mono_ms(); });
                    const Json d = dto::dashboard(store, a, e.now_ms(), e.now_iso(), &live, /*read_only_snapshot=*/true,
                                                  &s, h2->ledger, &snap);
                    o["summary"] = d["summary"];
                    post_stamp = h2->ledger->mutation_stamp();
                } catch (const storage::SqliteError& err) {
                    if (err.busy()) throw HttpError(503, "帳號暫忙");
                    throw;
                }
            }
            meta->stamp = (pre_stamp.valid && post_stamp.valid && pre_stamp == post_stamp) ? post_stamp
                                                                                            : storage::LedgerStamp{};
            return o;
        },
        timeout_ms);
    rendered_ver = meta->ver;
    rendered_stamp = meta->stamp;
    return out;
}

std::optional<Json> overlay_from_dashboard(const Json& dash) {
    if (!dash.is_object()) return std::nullopt;
    Json o = Json::object();
    if (dash.contains("broker") && dash["broker"].is_object()) {
        const Json& b = dash["broker"];
        for (const char* k : {"connected", "subscribed_count", "subscription_limit",
                              "usage_bytes", "usage_limit_bytes", "usage_remaining_bytes"}) {
            if (b.contains(k)) o[k] = b[k];
        }
        if (b.contains("connected") && b.contains("degraded")) {
            o["broker_healthy"] = b.value("connected", false) && !b.value("degraded", false);
        }
        if (b.contains("account_id")) o["broker_account_id"] = b["account_id"];
        if (b.contains("message")) o["broker_message"] = b["message"];
    }
    if (dash.contains("reconciliation") && dash["reconciliation"].is_object() &&
        dash["reconciliation"].contains("status")) {
        o["reconciliation_status"] = dash["reconciliation"]["status"];
    }
    if (dash.contains("anti_default_guard") && dash["anti_default_guard"].is_object()) {
        o["kill_latched"] = dash["anti_default_guard"].value("kill_switch_in_memory_latched", false);
    }
    if (dash.contains("summary") && dash["summary"].is_object()) o["summary"] = dash["summary"];
    return o;
}

std::optional<DashboardCache::OverlayHit> live_overlay(AppContext& ctx, BrokerType a, bool stale_only,
                                                       std::int64_t max_wait_ms, storage::LedgerStamp expected_stamp) {
    const auto snap = ctx.actor(a).snapshot();
    const std::uint64_t version = snap ? snap->version : 0;
    const std::int64_t mono = ctx.clock.now_mono_ms();
    const auto is_mismatch = [&](std::uint64_t rv, const storage::LedgerStamp& rs) {
        return (version > 0 && rv != version) || !expected_stamp.valid || !rs.valid || rs != expected_stamp;
    };
    if (ctx.dashboards != nullptr) {
        if (auto hit = ctx.dashboards->get_overlay_meta(a, version, mono, false, 300'000, expected_stamp)) return hit;
        auto stale = ctx.dashboards->get_overlay_meta(a, version, mono, true, 300'000, expected_stamp);
        if (stale_only || max_wait_ms <= 0) return stale;
        const std::int64_t wait_ms = stale ? std::min<std::int64_t>(max_wait_ms, 1'500) : max_wait_ms;
        auto [fl, leader] = ctx.dashboards->join_or_start_overlay(a, version);
        if (leader) {
            bool done = false;
            struct OvGuard {
                DashboardCache* cache;
                BrokerType acct;
                std::shared_ptr<DashboardCache::RenderFlight> flight;
                bool& finished;
                ~OvGuard() {
                    if (!finished && cache != nullptr) {
                        cache->finish_overlay(acct, flight, DashboardCache::RenderResult{false, {}, 500, Json("error"), 0, {}});
                    }
                }
            } g{ctx.dashboards, a, fl, done};
            DashboardCache::RenderResult res;
            std::uint64_t rv = version;
            storage::LedgerStamp rs;
            try {
                Json ov = compute_live_overlay(ctx, a, mono + wait_ms, rv, rs);
                if (rv > 0 && rs.valid) ctx.dashboards->put_overlay(a, rv, ctx.clock.now_mono_ms(), ov, fl->epoch, rs);
                res.body = std::make_shared<const Json>(std::move(ov));
                res.version = rv;
                res.ledger_stamp = rs;
                res.ok = true;
            } catch (const HttpError& err) {
                res.ok = false;
                res.error_status = err.status();
                res.error_detail = err.detail();
            } catch (...) {
                res.ok = false;
                res.error_status = 500;
            }
            auto body_sp = res.body;
            const bool ok = res.ok;
            done = true;
            ctx.dashboards->finish_overlay(a, fl, std::move(res));
            if (ok && body_sp) {
                const bool cv = is_mismatch(rv, rs);
                return DashboardCache::OverlayHit{*body_sp, rv, ctx.clock.now_mono_ms(), cv, cv, rs};
            }
            return stale;
        }
        const auto remaining = std::max<std::int64_t>(0, mono + wait_ms - ctx.clock.now_mono_ms());
        if (fl->fut.wait_for(std::chrono::milliseconds(remaining)) == std::future_status::ready) {
            const auto& r = fl->fut.get();
            if (r.ok && r.body) {
                const std::uint64_t rv = r.version > 0 ? r.version : fl->version;
                const bool cv = is_mismatch(rv, r.ledger_stamp);
                return DashboardCache::OverlayHit{*r.body, rv, ctx.clock.now_mono_ms(), cv, cv, r.ledger_stamp};
            }
        }
        return stale;
    }
    if (stale_only || max_wait_ms <= 0) return std::nullopt;
    std::uint64_t rv = 0;
    storage::LedgerStamp rs;
    Json ov = compute_live_overlay(ctx, a, mono + max_wait_ms, rv, rs);
    const bool cv = is_mismatch(rv, rs);
    return DashboardCache::OverlayHit{std::move(ov), rv, ctx.clock.now_mono_ms(), cv, cv, rs};
}

void apply_overlay(Json& row, const DashboardCache::OverlayHit& hit, BrokerType a, BrokerType active,
                   std::int64_t fx_raw) {
    const Json& o = hit.body;
    const bool ks_unknown = row.value("kill_switch_unknown", false);
    // R9-16: merge conservative kill-switch latch FIRST, then refuse overwriting health/valuation on ANY stale,
    // cross-version, or error summary!
    if (o.value("kill_latched", false) && row.contains("kill_switch")) {
        const bool persisted = row.value("kill_switch_state", std::string()) == "on";
        row["kill_switch"] = true;
        row["kill_switch_in_memory_only"] = !persisted && !ks_unknown;
        row["kill_switch_state"] = ks_unknown ? "unknown" : (persisted ? "on" : "on_memory_only");
    }
    row["is_active"] = a == active;
    if (hit.stale_fallback || hit.cross_version || row.contains("summary_error")) {
        row["valuation_stale"] = true;
        return;
    }
    for (const char* k : {"connected", "broker_healthy", "broker_account_id", "broker_message", "subscribed_count", "subscription_limit",
                          "usage_bytes", "usage_limit_bytes", "usage_remaining_bytes", "reconciliation_status"}) {
        if (!o.contains(k) || !row.contains(k)) continue;
        if (ks_unknown && std::string_view(k) == "broker_message" && o[k].is_string() && o[k].get<std::string>().empty()) continue;
        row[k] = o[k];
    }
    if (o.contains("summary")) {
        const Json& s = o["summary"];
        const auto m = [&s](const char* k) { return core::Money::from_raw(codec::number_to_raw(s[k], core::Money::kDecimals, {}, k)); };
        const core::Money holdings = m("total_holdings_value_usd");
        const core::Money net = m("total_net_worth_usd");
        row["holdings_value_native"] = dto::money(holdings);
        row["net_worth_native"] = dto::money(net);
        row["holdings_value_usd"] = dto::money2(dto::to_usd(holdings, a, fx_raw));
        row["net_worth_usd"] = dto::money2(dto::to_usd(net, a, fx_raw));
        row["valuation_uses_cost_fallback"] = s["valuation_uses_cost_fallback"];
        row["valuation_stale"] = s["valuation_stale"];
        row["valuation_as_of"] = s["valuation_as_of"];
    }
}

Json base_account_summary_bounded(AppContext& ctx, BrokerType a, BrokerType active, const std::string& now_iso,
                                  std::int64_t fx, bool deadline_exhausted, std::int64_t rem_ms,
                                  storage::LedgerStamp& out_stamp) {
    out_stamp = {};
    // R7-30 + R8-25 + R8-28 + R9-15 + R9-17 + R11-21 + R11-22: non-blocking multi-lock read with bounded SQLite timeout
    // (<= 50 ms) & DEFERRED MVCC snapshot; falls back to lock-free snapshot on mutex OR SQLite contention!
    if (!deadline_exhausted) {
        const int sql_ms = static_cast<int>(std::clamp<std::int64_t>(rem_ms, 1, 50));
        if (auto fresh = dto::try_account_summary_nonblocking(ctx.store, a, active, now_iso, fx, sql_ms, &out_stamp)) {
            return *fresh;
        }
        out_stamp = {};
    }
    std::string lbl(dto::default_account_label(a));
    if (std::unique_lock<std::mutex> llk(ctx.label_mu, std::try_to_lock); llk.owns_lock()) {
        if (const auto lit = ctx.labels.find(a); lit != ctx.labels.end()) lbl = lit->second;
    }
    const bool live_latched = ctx.actor(a).kill_latched();
    const auto snap = ctx.actor(a).snapshot();
    if (snap && !snap->snapshot_degraded && snap->version > 0) {
        out_stamp = snap->ledger_stamp;
        dto::AccountSummarySnapshotInput in;
        in.pools = snap->pools;
        in.bots = &snap->bots;
        in.manual_positions = &snap->manual_positions;
        in.custom_etfs = &snap->custom_etfs;
        in.open_orders_count = snap->open_orders.size();
        in.needs_review_count = snap->needs_review.size();
        in.queued_compensation_count = snap->queued_compensations;
        in.kill_switch_active = snap->kill_switch_active || live_latched;
        in.kill_switch_persisted = snap->kill_flag_persisted;
        in.kill_latched = snap->kill_latched || live_latched;
        in.kill_flag_unknown = snap->kill_flag_unknown;
        in.connected = snap->broker_live_connected;
        in.broker_healthy = snap->broker_healthy;
        in.valuation_stale = true;
        in.label = lbl;
        return dto::account_summary_from_snapshot(ctx.store, a, active, in, fx);
    }
    const bool kl = (snap ? snap->kill_latched : false) || live_latched;
    const bool ka = (snap ? snap->kill_switch_active : true) || live_latched;
    const bool ku = snap ? (snap->kill_flag_unknown || snap->snapshot_degraded || snap->version == 0) : true;
    return dto::degraded_busy_summary(ctx.store, a, active, "帳本忙碌或讀取逾時，暫以保護摘要顯示", kl, ka, ku, lbl);
}

}  // namespace

std::int64_t cached_usd_twd_raw(AppContext& ctx) {
    if (ctx.market_data) {
        for (const auto a : {BrokerType::ShioajiLive, BrokerType::ShioajiTwLive, BrokerType::Paper}) {
            if (auto* md = ctx.market_data(a)) {
                const core::Px rate = md->cached_usd_twd_rate();
                if (rate.is_positive()) {
                    return core::checked_mul(rate.raw(), core::Ratio::kScale / core::Px::kScale);
                }
            }
        }
    }
    return dto::kDefaultUsdTwdRateRaw;
}

Json account_row(AppContext& ctx, BrokerType a, BrokerType active, const std::string& now_iso, std::int64_t fx_raw,
                 const Json* pre_rendered_dash, bool stale_only, std::int64_t max_wait_ms,
                 std::uint64_t pre_rendered_version, bool pre_rendered_stale, storage::LedgerStamp pre_rendered_stamp) {
    const std::int64_t fx = fx_raw > 0 ? fx_raw : cached_usd_twd_raw(ctx);
    const std::int64_t t_start = ctx.clock.now_mono_ms();
    const auto stamps_bad = [](const storage::LedgerStamp& x, const storage::LedgerStamp& y) {
        return !x.valid || !y.valid || x != y;
    };
    auto pre_snap = ctx.actor(a).snapshot();
    std::uint64_t pre_ver = pre_snap ? pre_snap->version : 0;
    storage::LedgerStamp pre_stamp = pre_snap ? pre_snap->ledger_stamp : storage::LedgerStamp{};
    storage::LedgerStamp base_stamp;
    Json row = base_account_summary_bounded(ctx, a, active, now_iso, fx, max_wait_ms <= 0, max_wait_ms, base_stamp);
    auto post_snap = ctx.actor(a).snapshot();
    std::uint64_t post_ver = post_snap ? post_snap->version : 0;
    storage::LedgerStamp post_stamp = post_snap ? post_snap->ledger_stamp : storage::LedgerStamp{};
    const auto diverged = [&]() {
        if (pre_ver != post_ver || !base_stamp.valid) return true;
        if (pre_ver > 0 && stamps_bad(pre_stamp, base_stamp)) return true;
        if (post_ver > 0 && stamps_bad(post_stamp, base_stamp)) return true;
        return pre_ver > 0 && post_ver > 0 && stamps_bad(pre_stamp, post_stamp);
    };
    // R10-15 + R11-21 + R12-19 + NEW-R12-P3-1: retry once on version/stamp shift or missing stamp; fail closed!
    if (diverged() && max_wait_ms > 0) {
        const std::int64_t el0 = std::max<std::int64_t>(0, ctx.clock.now_mono_ms() - t_start);
        if (el0 < max_wait_ms) {
            pre_ver = post_ver;
            pre_stamp = post_stamp;
            row = base_account_summary_bounded(ctx, a, active, now_iso, fx, false, max_wait_ms - el0, base_stamp);
            post_snap = ctx.actor(a).snapshot();
            post_ver = post_snap ? post_snap->version : 0;
            post_stamp = post_snap ? post_snap->ledger_stamp : storage::LedgerStamp{};
        }
    }
    const std::int64_t elapsed = std::max<std::int64_t>(0, ctx.clock.now_mono_ms() - t_start);
    const std::int64_t rem_wait = std::max<std::int64_t>(0, max_wait_ms - elapsed);
    const bool base_moved = diverged();
    const bool self_stale = pre_rendered_dash != nullptr &&
                            (base_moved || pre_rendered_stale || stamps_bad(base_stamp, pre_rendered_stamp) ||
                             (post_ver > 0 && post_ver != pre_rendered_version));
    try {
        std::optional<DashboardCache::OverlayHit> ov;
        if (pre_rendered_dash != nullptr) {
            if (auto body = overlay_from_dashboard(*pre_rendered_dash)) {
                ov = DashboardCache::OverlayHit{std::move(*body), pre_rendered_version, ctx.clock.now_mono_ms(),
                                                self_stale, self_stale, pre_rendered_stamp};
            }
        } else {
            ov = live_overlay(ctx, a, stale_only, rem_wait, base_stamp);
            if (ov) {
                const bool stamp_bad = stamps_bad(base_stamp, ov->ledger_stamp);
                const bool cv = base_moved || (pre_ver > 0 && ov->version != pre_ver) ||
                                (post_ver > 0 && ov->version != post_ver) || stamp_bad;
                if (cv) {
                    ov->cross_version = true;
                    ov->stale_fallback = true;
                }
            }
        }
        if (ov) apply_overlay(row, *ov, a, active, fx);
        else if (base_moved && row.contains("valuation_stale")) row["valuation_stale"] = true;
    } catch (const std::exception&) {
        if (base_moved && row.contains("valuation_stale")) row["valuation_stale"] = true;
    }
    // R9-17: ALWAYS fold live atomic actor kill_latched() right before returning so a freshly engaged kill switch
    // NEVER renders as "off" even when falling back to an older snapshot or bounded read!
    if (self_stale) row["valuation_stale"] = true;
    if (ctx.actor(a).kill_latched() && row.contains("kill_switch")) {
        const bool ks_unknown = row.value("kill_switch_unknown", false);
        const bool persisted = row.value("kill_switch_state", std::string()) == "on";
        row["kill_switch"] = true;
        row["kill_switch_in_memory_only"] = !persisted && !ks_unknown;
        row["kill_switch_state"] = ks_unknown ? "unknown" : (persisted ? "on" : "on_memory_only");
    }
    if (rem_wait > 0 && row.contains("label") && row["label"].is_string()) {
        if (std::unique_lock<std::mutex> llk(ctx.label_mu, std::try_to_lock); llk.owns_lock()) {
            ctx.labels[a] = row["label"].get<std::string>();
        }
    }
    return row;
}

Json global_live_summary(AppContext& ctx, std::optional<BrokerType> self_acct, const Json* self_dash, bool served_stale,
                         std::optional<std::int64_t> deadline_mono, std::uint64_t self_dash_version,
                         storage::LedgerStamp self_dash_stamp) {
    const BrokerType active = ctx.manager.active_account();
    const std::string now = ctx.now_iso();
    const std::int64_t fx = cached_usd_twd_raw(ctx);
    const std::int64_t dl = deadline_mono.value_or(ctx.clock.now_mono_ms() + kReadTimeoutMs);
    std::vector<Json> rows;
    std::vector<BrokerType> ids(storage::kAccountIds.begin(), storage::kAccountIds.end());
    for (const auto id : ids) {
        if (!dto::is_live_account(id)) continue;
        // H13 + R8-26 + R11-21: reuse already-rendered self dashboard with its exact rendered version, stamp & stale flag!
        const Json* pre = (self_acct && id == *self_acct && self_dash != nullptr) ? self_dash : nullptr;
        const std::int64_t rem_ms = std::max<std::int64_t>(0, dl - ctx.clock.now_mono_ms());
        rows.push_back(account_row(ctx, id, active, now, fx, pre, served_stale, rem_ms,
                                   pre != nullptr ? self_dash_version : 0, pre != nullptr && served_stale,
                                   pre != nullptr ? self_dash_stamp : storage::LedgerStamp{}));
    }
    // A mutation may have happened while fetching the other account after the self row.
    if (self_acct && self_dash && dto::is_live_account(*self_acct)) {
        const auto end = ctx.actor(*self_acct).snapshot();
        if (end && end->version != self_dash_version) served_stale = true;
        if (served_stale) {
            for (auto& row : rows) {
                if (row.value("account_id", "") == core::to_string(*self_acct)) row["valuation_stale"] = true;
            }
        }
    }
    auto summary = dto::global_live_summary(rows, ids, fx);
    for (const auto& row : rows) {
        if (row.value("valuation_stale", false)) summary["valuation_stale"] = true;
    }
    return summary;
}

void apply_live_combined_total_capital(Json& body, BrokerType aid) {
    if (!dto::is_live_account(aid) || !body.is_object() || !body.contains("pools") || !body["pools"].is_object()) return;
    if (!body.contains("global_live_summary") || !body["global_live_summary"].is_object()) return;
    const Json& gls = body["global_live_summary"];
    if (gls.value("valuation_stale", false) || gls.value("degraded", false)) {
        if (body.contains("summary") && body["summary"].is_object()) body["summary"]["valuation_stale"] = true;
        return;
    }
    if (body.contains("summary") && body["summary"].is_object() && body["summary"].value("valuation_stale", false)) return;
    if (!gls.contains("total_net_worth_usd") || !gls["total_net_worth_usd"].is_number()) return;
    const bool tw = core::market_of(aid) == core::Market::TW;
    const Json& v = (tw && gls.contains("total_net_worth_twd") && gls["total_net_worth_twd"].is_number())
                        ? gls["total_net_worth_twd"]
                        : gls["total_net_worth_usd"];
    body["pools"]["total_capital_usd"] = v;
}

void fold_live_kill_switch(AppContext& ctx, BrokerType a, Json& body) {
    bool live_kill = ctx.actor(a).kill_latched() || storage::kill_marker_present(ctx.store.data_dir(), a);
    if (!live_kill) {
        if (const auto s = ctx.actor(a).snapshot();
            s && (s->kill_switch_active || s->kill_latched || s->kill_flag_unknown)) {
            live_kill = true;
        }
    }
    if (!live_kill && body.contains("global_live_summary") && body["global_live_summary"].is_object() &&
        body["global_live_summary"].contains("live_accounts") && body["global_live_summary"]["live_accounts"].is_array()) {
        const std::string aid_s(core::to_string(a));
        for (const auto& ar : body["global_live_summary"]["live_accounts"]) {
            if (ar.is_object() && ar.value("account_id", std::string()) == aid_s &&
                (ar.value("kill_switch", false) || ar.value("kill_switch_unknown", false))) {
                live_kill = true;
                break;
            }
        }
    }
    if (!live_kill) {
        try {
            if (auto h = ctx.store.try_acquire_nonblocking(a, 50)) live_kill = h->ledger->kill_switch_flag();
        } catch (const storage::SqliteError& e) {
            if (!e.busy()) live_kill = true;  // fail closed on corrupt/unreadable DB; busy falls back cleanly
        } catch (const std::exception&) {
            live_kill = true;
        }
    }
    if (live_kill && body.contains("settings") && body["settings"].is_object()) body["settings"]["kill_switch"] = true;
    if (ctx.actor(a).kill_latched() && body.contains("anti_default_guard") && body["anti_default_guard"].is_object()) {
        body["anti_default_guard"]["kill_switch_in_memory_latched"] = true;
    }
}

namespace {

HttpResponse list_accounts(AppContext& ctx, const HttpRequest&, const RouteParams&) {
    const std::string now = ctx.now_iso();
    const BrokerType active = ctx.manager.active_account();
    const std::int64_t fx = cached_usd_twd_raw(ctx);
    const std::int64_t deadline_mono = ctx.clock.now_mono_ms() + kReadTimeoutMs;
    std::vector<Json> rows;
    std::vector<BrokerType> ids(storage::kAccountIds.begin(), storage::kAccountIds.end());
    const bool monitor = ctx.monitor_running && ctx.monitor_running();
    for (const auto a : ids) {
        const std::int64_t rem_ms = std::max<std::int64_t>(0, deadline_mono - ctx.clock.now_mono_ms());
        Json row = account_row(ctx, a, active, now, fx, nullptr, false, rem_ms);
        row["monitor_status"] = monitor ? (a == active || !core::is_paper(a) ? "ok" : "idle") : "starting";
        row["monitor_last_error"] = "";
        rows.push_back(std::move(row));
    }
    bool legacy = false;
    // R10-14 + AG-R10-P3-2 + R11-22: enforce remaining deadline & bounded SQLite busy timeout on legacy flag read!
    if (const std::int64_t leg_rem = deadline_mono - ctx.clock.now_mono_ms(); leg_rem > 0) {
        try {
            const int leg_sql_ms = static_cast<int>(std::clamp<std::int64_t>(leg_rem, 1, 50));
            if (const auto opt_leg = ctx.store.try_legacy_credentials_need_assignment_nonblocking(leg_sql_ms)) {
                legacy = *opt_leg;
            }
        } catch (const std::exception&) {
            legacy = false;
        }
    }
    std::vector<Json> live_rows;
    for (const auto& r : rows) {
        const auto id = core::parse_enum<BrokerType>(r.value("account_id", std::string()));
        if (id && dto::is_live_account(*id)) live_rows.push_back(r);
    }
    Json out = Json::object();
    out["active_account_id"] = std::string(core::to_string(ctx.manager.active_account()));
    out["legacy_credentials_need_assignment"] = legacy;
    Json arr = Json::array();
    for (auto& r : rows) arr.push_back(std::move(r));
    out["accounts"] = std::move(arr);
    out["global_live_summary"] = dto::global_live_summary(live_rows, ids, fx);
    return ok_json(out);
}

HttpResponse switch_account(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    const BrokerType target = account_literal(m, "account_id");
    const bool confirm = m.boolean("confirm_live_switch", false);
    v.check();
    std::optional<BrokerType> caller;
    if (const auto raw = req.header("x-account-id")) {
        const std::string id(core::text::py_strip(*raw));
        if (!id.empty()) {
            caller = core::parse_enum<BrokerType>(id);
            if (!caller) {
                std::string all;
                for (const auto a : storage::kAccountIds) all += (all.empty() ? "" : ", ") + std::string(core::to_string(a));
                throw HttpError(400, "未知的帳號標頭 X-Account-Id (" + id + ")，有效帳號：" + all);
            }
        }
    }
    Json res;
    try {
        res = ctx.manager.switch_account(target, confirm, caller);
    } catch (const engine::EngineError& e) {
        throw HttpError(400, std::string(e.what()));
    }
    if (ctx.dashboards != nullptr) ctx.dashboards->invalidate_all();
    res["account"] = account_row(ctx, target, target, ctx.now_iso());
    res["recovery_events"] = Json::array();
    Json msg = Json::object();
    msg["type"] = "refresh";
    msg["account_id"] = std::string(core::to_string(target));
    msg["account_switched"] = true;
    ctx.broadcast(msg);
    return ok_json(res);
}

HttpResponse copy_credentials(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const auto account = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    const BrokerType src = account_literal(m, "source_account_id");
    const BrokerType tgt = account_literal(m, "target_account_id");
    const bool cross = m.boolean("confirm_cross_tier", false);
    v.check();
    if (account != tgt) throw HttpError(400, "目前帳號與憑證帶入的目標帳號不一致，請重新確認。");
    const std::string s(core::to_string(src)), t(core::to_string(tgt));
    const auto is_sj = [](BrokerType a) { return codec::is_shioaji_account(a); };
    const bool same_tier_pair = (src == BrokerType::ShioajiSim && tgt == BrokerType::ShioajiTwSim) ||
                                (src == BrokerType::ShioajiTwSim && tgt == BrokerType::ShioajiSim) ||
                                (src == BrokerType::ShioajiLive && tgt == BrokerType::ShioajiTwLive) ||
                                (src == BrokerType::ShioajiTwLive && tgt == BrokerType::ShioajiLive);
    if (cross) {
        if (!is_sj(src) || !is_sj(tgt) || src == tgt) throw HttpError(400, "無效的永豐帳號憑證複製組合：" + s + " -> " + t);
    } else if (!same_tier_pair) {
        throw HttpError(400, "僅允許於同環境永豐帳號間帶入憑證（模擬↔模擬 或 實盤↔實盤），禁止跨環境複製：" + s + " -> " + t);
    }
    std::optional<std::string> legacy;
    try {
        if (const auto o = ctx.store.config().legacy_secrets_owner_mode()) legacy = std::string(core::to_string(*o));
    } catch (const std::exception&) {
        legacy.reset();
    }
    std::vector<std::string> copied;
    try {
        const auto vals = ctx.store.secrets().load_all(s, legacy);
        storage::SecretMap to_copy;
        for (const auto f : codec::kBrokerSecretFields) {
            const auto it = vals.find(std::string(f));
            if (it != vals.end() && !core::text::py_strip(it->second).empty()) {
                to_copy[std::string(f)] = it->second;
                copied.emplace_back(f);
            }
        }
        if (!to_copy.empty()) ctx.store.secrets().save_changed(to_copy, t, legacy);
    } catch (const std::exception& e) {
        throw HttpError(400, std::string(e.what()));
    }
    const std::string src_label(notify::default_account_label(src)), tgt_label(notify::default_account_label(tgt));
    if (copied.empty()) throw HttpError(400, "來源帳號「" + src_label + "」尚未儲存永豐 API 金鑰或憑證");
    ctx.refresh_live_configured(tgt);
    Json broker;
    try {
        engine::AccountActor& act = ctx.actor(tgt);
        MutationOptions o;
        o.unknown_outcome_on_timeout = false;
        o.on_late = [&ctx, tgt](const Json&) { ctx.refresh(tgt); };
        broker = ctx.mutate(tgt, o, [&ctx, tgt, &act](engine::EngineContext& e, engine::OrderGateway&) {
            return broker_status_json(ctx.manager.reload_broker_on_strand(tgt, act, e, false));
        });
    } catch (const HttpError&) {
        throw;
    } catch (const std::exception& e) {
        throw HttpError(400, std::string(e.what()));
    }
    Json out = Json::object();
    out["ok"] = true;
    out["source_account_id"] = s;
    out["target_account_id"] = t;
    Json cf = Json::array();
    for (const auto& f : copied) cf.push_back(f);
    out["copied_fields"] = std::move(cf);
    out["broker"] = std::move(broker);
    out["message"] = "已從「" + src_label + "」帶入 " + std::to_string(copied.size()) + " 項永豐 API／CA 設定至「" + tgt_label + "」";
    ctx.refresh(tgt);
    return ok_json(out);
}

HttpResponse kill_all(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const auto body = parse_json_body(req);
    Validation v;
    const Json obj = body && body->is_object() ? *body : Json::object();
    if (body && !body->is_object()) {
        v.add("model_attributes_type", Json::array({"body"}), "Input should be a valid dictionary or object to extract fields from", *body);
    }
    BodyModel m(obj, v);
    const bool include_paper = m.boolean("include_paper", false);
    v.check();
    // M4-Fix-2 P1-18: latch + marker every target right here (no strand, live first) - the same target set as
    // AccountManager::kill_all_accounts, which then latches again (idempotent) and persists + cancels in parallel
    std::vector<BrokerType> targets;
    for (const auto a : {BrokerType::ShioajiLive, BrokerType::ShioajiTwLive, BrokerType::ShioajiSim, BrokerType::ShioajiTwSim,
                         BrokerType::Ibkr, BrokerType::Paper, BrokerType::PaperTw}) {
        if (ctx.manager.has(a) && (include_paper || !core::is_paper(a))) targets.push_back(a);
    }
    for (const auto a : targets) ctx.actor(a).engage_kill_latch_now();  // every latch before any fsync
    for (const auto a : targets) (void)ctx.latch_kill_now(a);           // + the restart-proof markers
    if (ctx.dashboards != nullptr) ctx.dashboards->invalidate_all();    // AG-R10-P2-1: evict pre-kill cache immediately!
    Json res = ctx.manager.kill_all_accounts(include_paper);
    res["errors"] = Json::object();
    for (auto& [aid, entry] : res["accounts"].items()) {
        if (entry.contains("error")) res["errors"][aid] = entry["error"];
    }
    if (ctx.dashboards != nullptr) ctx.dashboards->invalidate_all();
    const std::string scope = include_paper ? "全部 " + std::to_string(storage::kAccountIds.size()) + " 個帳號（含紙上模擬）"
                                            : std::string("所有券商實盤／模擬帳號");
    const bool partial = !res.value("ok", false) || !res["errors"].empty() || !res["failed_persist_accounts"].empty();
    std::string html = partial ? "<b>[⚠️ 跨帳號緊急全停部分異常]</b> 範圍：" + notify::esc(scope)
                               : "<b>[🛑 跨帳號一鍵緊急全停已啟動]</b> 範圍：" + notify::esc(scope);
    html += "\n合計已撤 " + std::to_string(res.value("total_cancelled", std::int64_t{0})) + " 筆、撤單確認中 " +
            std::to_string(res.value("total_cancel_pending", std::int64_t{0})) + " 筆、失敗 " +
            std::to_string(res.value("total_failed", std::int64_t{0})) + " 筆";
    if (!res["failed_persist_accounts"].empty()) {
        std::string ids;
        for (const auto& x : res["failed_persist_accounts"]) ids += (ids.empty() ? "" : ", ") + x.get<std::string>();
        html += "\n❗ 以下帳號急停旗標未成功寫入資料庫（已啟用記憶體緊急鎖阻斷新單，背景持續重試寫入，請立即檢查磁碟／SQLite）：" +
                notify::esc(ids);
    }
    for (const auto& [aid, emsg] : res["errors"].items()) html += "\n• " + notify::esc(aid) + "：" + notify::esc(emsg.get<std::string>());
    ctx.notify_html(html, true);
    Json msg = Json::object();
    msg["type"] = "refresh";
    ctx.broadcast(msg);
    return ok_json(res);
}

}  // namespace

void register_accounts_routes(RouteTable& t) {
    t.add("GET", "/api/accounts", list_accounts);
    t.add("POST", "/api/accounts/switch", switch_account);
    t.add("POST", "/api/accounts/copy-shioaji-credentials", copy_credentials);
    t.add("POST", "/api/accounts/kill-all", kill_all);
}

}  // namespace gt::api
