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
Json live_overlay(AppContext& ctx, BrokerType a) {
    feeds::MarketDataProvider* md = ctx.market_data ? ctx.market_data(a) : nullptr;
    storage::DataStore& store = ctx.store;
    return ctx.read(a, [md, &store, a](engine::EngineContext& e, engine::OrderGateway&) -> Json {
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
        const auto snap = e.db().portfolio_snapshot(e.now_iso());
        bool held = false;
        for (const auto& b : snap.bots.valid) held = held || b.total_shares.is_positive();
        for (const auto& m : snap.manual_positions.valid) held = held || m.shares.is_positive();
        for (const auto& x : snap.custom_etfs.valid) {
            for (const auto& c : x.constituents) held = held || c.shares.is_positive();
        }
        if (held) {
            const DashboardLive live = collect_dashboard_live(e, md);
            const Json d = dto::dashboard(store, a, e.now_ms(), e.now_iso(), &live);
            o["summary"] = d["summary"];
        }
        return o;
    });
}

void apply_overlay(Json& row, const Json& o, BrokerType a, BrokerType active, std::int64_t fx_raw) {
    for (const char* k : {"connected", "broker_healthy", "broker_account_id", "broker_message", "subscribed_count", "subscription_limit",
                          "usage_bytes", "usage_limit_bytes", "usage_remaining_bytes", "reconciliation_status"}) {
        if (o.contains(k) && row.contains(k)) row[k] = o[k];
    }
    if (o.value("kill_latched", false) && row.contains("kill_switch")) {
        const bool persisted = row.value("kill_switch_state", std::string()) == "on";
        row["kill_switch"] = true;
        row["kill_switch_in_memory_only"] = !persisted;
        row["kill_switch_state"] = persisted ? "on" : "on_memory_only";
    }
    row["is_active"] = a == active;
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

Json account_row(AppContext& ctx, BrokerType a, BrokerType active, const std::string& now_iso, std::int64_t fx_raw) {
    const std::int64_t fx = fx_raw > 0 ? fx_raw : cached_usd_twd_raw(ctx);
    Json row = dto::account_summary(ctx.store, a, active, now_iso, fx);
    try {
        apply_overlay(row, live_overlay(ctx, a), a, active, fx);
    } catch (const std::exception&) {
        // a busy / failing account keeps its ledger-only summary (Python's per-account bounded summary)
    }
    if (row.contains("label") && row["label"].is_string()) ctx.cache_label(a, row["label"].get<std::string>());
    return row;
}

namespace {

HttpResponse list_accounts(AppContext& ctx, const HttpRequest&, const RouteParams&) {
    const std::string now = ctx.now_iso();
    const BrokerType active = ctx.manager.active_account();
    const std::int64_t fx = cached_usd_twd_raw(ctx);
    std::vector<Json> rows;
    std::vector<BrokerType> ids(storage::kAccountIds.begin(), storage::kAccountIds.end());
    const bool monitor = ctx.monitor_running && ctx.monitor_running();
    for (const auto a : ids) {
        Json row = account_row(ctx, a, active, now, fx);
        row["monitor_status"] = monitor ? (a == active || !core::is_paper(a) ? "ok" : "idle") : "starting";
        row["monitor_last_error"] = "";
        rows.push_back(std::move(row));
    }
    bool legacy = false;
    try {
        legacy = ctx.store.config().legacy_credentials_need_assignment();
    } catch (const std::exception&) {
        legacy = false;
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
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    const BrokerType src = account_literal(m, "source_account_id");
    const BrokerType tgt = account_literal(m, "target_account_id");
    const bool cross = m.boolean("confirm_cross_tier", false);
    v.check();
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
