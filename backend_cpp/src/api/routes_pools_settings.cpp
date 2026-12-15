// GridTrader route C - M4-C2 ledger / pools / settings / broker / Telegram routes (backend/main.py 3906-4516):
//   GET  /api/ledger, /api/ledger/export.csv        cashflow ledger (CSV: UTF-8 BOM, CRLF, currency columns)
//   PATCH /api/pools, PUT /api/pools                optimistic version lock (409 on a stale version)
//   POST /api/pools/sync-broker-balance, /api/pools/withdraw-skimmed (X-Idempotency-Key required, replayable)
//   POST /api/kill-switch                           latch first (lock-free), then persist + cancel in parallel (15 s)
//   PUT  /api/settings                              validated patch, PIN hashing off the strand, session re-issue
//   POST /api/paper/reset                           paper accounts only (403)
//   POST /api/broker/reconnect | sync | apply-cash-sync
//   POST /api/telegram/test
#include "api/routes_pools_settings.hpp"

#include "api/dashboard_live.hpp"
#include "api/dto.hpp"
#include "core/crypto.hpp"
#include "core/text.hpp"
#include "engine/account_ops.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/pools.hpp"
#include "engine/reconcile.hpp"
#include "engine/recovery.hpp"
#include "notify/format.hpp"
#include "notify/telegram_notifier.hpp"
#include "storage/codec_order.hpp"
#include "storage/codec_settings.hpp"

#include <atomic>
#include <memory>

namespace gt::api {
namespace {

using core::BrokerType;
using core::Money;
using core::Ratio;
namespace codec = storage::codec;

feeds::MarketDataProvider* md_of(AppContext& ctx, BrokerType a) { return ctx.market_data ? ctx.market_data(a) : nullptr; }

void invalidate(AppContext& ctx, BrokerType a) {
    if (ctx.dashboards != nullptr) ctx.dashboards->invalidate(a);
}

HttpResponse list_ledger(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    Json out = Json::array();
    for (const auto& e : ctx.store.ledger(a).list_ledger(200)) out.push_back(codec::encode_cashflow(e));
    return ok_json(out);
}

HttpResponse export_csv(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    HttpResponse r;
    r.status = 200;
    r.body = dto::ledger_csv(ctx.store.ledger(a).list_ledger(1000), a);
    r.set("content-type", "text/csv; charset=utf-8");
    r.set("content-disposition", "attachment; filename=grid_cashflow_ledger_" + std::string(core::to_string(a)) + ".csv");
    return r;
}

[[noreturn]] void version_error(const std::exception& e) {
    const std::string msg = e.what();
    const bool conflict = msg.find("版本") != std::string::npos || core::text::ascii_lower(msg).find("version") != std::string::npos;
    throw HttpError(conflict ? 409 : 400, msg);
}

HttpResponse patch_pools(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    engine::PoolPatch p;
    p.expected_version = m.opt_int("expected_version");
    p.total_capital_usd = m.opt_dec<Money>("total_capital_usd", NumBounds{"", "0", "", ""});
    p.core_stock_target_pct = m.opt_dec<Ratio>("core_stock_target_pct", NumBounds{"", "0", "", "100"});
    p.emergency_reserve_target_pct = m.opt_dec<Ratio>("emergency_reserve_target_pct", NumBounds{"", "0", "", "100"});
    p.wide_grid_target_pct = m.opt_dec<Ratio>("wide_grid_target_pct", NumBounds{"", "0", "", "100"});
    p.emergency_cash_usd = m.opt_dec<Money>("emergency_cash_usd", NumBounds{"", "0", "", ""});
    p.broker_cash_usd = m.opt_dec<Money>("broker_cash_usd");
    p.skimmed_cash_pool_usd = m.opt_dec<Money>("skimmed_cash_pool_usd", NumBounds{"", "0", "", ""});
    p.sgov_parked_usd = m.opt_dec<Money>("sgov_parked_usd", NumBounds{"", "0", "", ""});
    p.confirm_balance = m.opt_bool("confirm_balance");
    v.check();
    if ((p.broker_cash_usd || p.skimmed_cash_pool_usd) && !p.expected_version) {
        throw HttpError(400, "修改交割戶可用現金或抽水池時必須攜帶 expected_version 樂觀鎖版本號");
    }
    Json res;
    try {
        res = ctx.mutate(a, {}, [p](engine::EngineContext& e, engine::OrderGateway&) {
            Json r = engine::patch_pools(e, p);
            e.touch();
            return r;
        });
    } catch (const engine::EngineError& e) {
        version_error(e);
    } catch (const std::invalid_argument& e) {
        version_error(e);
    }
    invalidate(ctx, a);
    ctx.refresh(a);
    return ok_json(res);
}

HttpResponse put_pools(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    for (const char* k : {"total_capital_usd", "core_stock_target_pct", "emergency_reserve_target_pct", "wide_grid_target_pct",
                          "emergency_cash_usd", "broker_cash_usd", "skimmed_cash_pool_usd", "sgov_parked_usd"}) {
        (void)m.opt_dec<Money>(k);
    }
    (void)m.opt_int("version");
    (void)m.opt_bool("balance_confirmed");
    v.check();
    storage::AccountPools pools;
    try {
        pools = codec::decode_pools(body);
    } catch (const std::exception& e) {
        Validation bad;
        bad.add("value_error", Json::array({"body"}), std::string("Value error, ") + e.what(), Json());
        bad.check();
    }
    const bool cb = !(pools.balance_confirmed.has_value() && !*pools.balance_confirmed);
    MutationOptions o;
    o.unknown_outcome_on_timeout = false;
    Json res;
    try {
        res = ctx.mutate(a, o, [pools, cb](engine::EngineContext& e, engine::OrderGateway&) {
            const auto saved = e.db().save_pools(pools, pools.version, cb, e.now_iso());
            engine::reset_unconfirmed_tw_t0_watch(e);  // P2-05: PUT /api/pools must also reset unconfirmed T=0 watch
            engine::invalidate_live_balance_cache(e);
            engine::check_cash_block_recovery_after_pool_change(e);
            e.touch();
            return codec::encode_pools(saved);
        });
    } catch (const engine::EngineError& e) {
        version_error(e);
    } catch (const std::invalid_argument& e) {
        version_error(e);
    } catch (const std::runtime_error& e) {
        if (dynamic_cast<const HttpError*>(&e) != nullptr) throw;
        version_error(e);
    }
    invalidate(ctx, a);
    ctx.refresh(a);
    return ok_json(res);
}

HttpResponse sync_balance(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    bool confirm_t0 = false;
    if (!req.body.empty()) {
        const Json body = Json::parse(req.body, nullptr, false);
        if (body.is_object() && body.contains("confirm_tw_t0_settled") && body["confirm_tw_t0_settled"].is_boolean()) {
            confirm_t0 = body["confirm_tw_t0_settled"].get<bool>();
        }
    }
    MutationOptions o;
    o.unknown_outcome_on_timeout = false;
    Json res = ctx.mutate(a, o, [confirm_t0](engine::EngineContext& e, engine::OrderGateway&) {
        return engine::sync_broker_balance_to_pools(e, confirm_t0);
    });
    invalidate(ctx, a);
    ctx.refresh(a);
    return ok_json(res);
}

HttpResponse withdraw(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    const Money amount = m.dec<Money>("amount_usd", std::nullopt, NumBounds{"0", "", "", ""});
    const std::string dest = m.literal("destination", {"external", "emergency"}, "external");
    const auto body_key = m.opt_str("idempotency_key", 128);
    v.check();
    const std::string key = require_idempotency_key(req, body_key);
    return with_replay(ctx, a, key, req, [&](bool /*replayed*/) {
        MutationOptions o;
        o.idempotency_key = key;
        Json res = ctx.mutate(a, o, [amount, dest, key](engine::EngineContext& e, engine::OrderGateway&) {
            Json r = engine::withdraw_skimmed_cash(e, amount, dest, key);
            e.touch();
            return r;
        });
        invalidate(ctx, a);
        ctx.refresh(a);
        return ok_json(res);
    });
}

HttpResponse kill_switch(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    const bool enabled = m.boolean("enabled");
    v.check();
    const std::string aid(core::to_string(a));
    Json res = Json::object();
    if (enabled) {
        (void)ctx.latch_kill_now(a);  // layer 1 first (latch + marker, no strand): no new order passes from here on
        res["ok"] = true;
        res["account_id"] = aid;
        res["kill_switch"] = true;
        res["kill_switch_persisted"] = false;
        res["kill_switch_in_memory_latched"] = true;
        res["cancelled"] = 0;
        res["cancel_pending"] = 0;
        res["failed"] = 0;
        const auto append_err = [&res](const std::string& msg) {
            res["ok"] = false;
            const std::string prev = res.value("error", std::string());
            res["error"] = prev.empty() ? msg : prev + "；" + msg;
        };
        try {
            const Json r = ctx.read(
                a, [](engine::EngineContext& e, engine::OrderGateway&) { return engine::engage_kill_switch(e, "帳號急停啟動，自動撤銷此帳號所有在途掛單釋放圈存資金"); },
                15'000);
            const bool persisted = r.value("persisted", false);
            res["kill_switch_persisted"] = persisted;
            std::int64_t failed = 0;
            if (!persisted) {
                ++failed;
                append_err("寫入資料庫急停旗標失敗（已啟用記憶體緊急鎖阻斷新單，背景將持續重試寫入）：" + r.value("persist_error", std::string()));
            }
            const Json sweep = r.contains("sweep") && r["sweep"].is_object() ? r["sweep"] : Json::object();
            res["cancelled"] = sweep.value("cancelled", std::int64_t{0});
            res["cancel_pending"] = sweep.value("cancel_pending", std::int64_t{0});
            const std::int64_t cf = sweep.value("failed", std::int64_t{0});
            failed += cf;
            if (cf > 0) {
                append_err("有 " + std::to_string(cf) + " 筆在途委託撤單失敗，" +
                           std::string(dto::is_live_account(a) || a == BrokerType::Ibkr ? "請立即登入券商 App 手動確認" : "請至歷史委託手動確認"));
            }
            res["failed"] = failed;
        } catch (const HttpError&) {
            res["failed"] = 2;
            append_err("寫入資料庫急停旗標逾時（已啟用記憶體緊急鎖阻斷新單，背景將持續重試寫入）");
            append_err("撤單等待逾時（急停已鎖定，背景仍持續撤單）");
        }
    } else {
        // V-P1-22: route kill-switch UNLOCK through WriteGuard (`ctx.mutate`) so a 503/504 timeout cancels the queued
        // unlock BEFORE it runs (JobState::phase==2) instead of silently unlocking live trading in the background!
        MutationOptions uo;
        uo.unknown_outcome_on_timeout = false;
        uo.on_late = [&ctx, a](const Json&) {
            invalidate(ctx, a);
            ctx.refresh(a);
        };
        try {
            (void)ctx.mutate(a, uo, [](engine::EngineContext& e, engine::OrderGateway&) {
                engine::unlock_kill_switch(e);
                e.touch();
                return Json(true);
            });
        } catch (const engine::EngineError& e) {
            throw HttpError(409, std::string(e.what()));
        }
        res["ok"] = true;
        res["account_id"] = aid;
        res["kill_switch"] = false;
        res["kill_switch_persisted"] = true;
        res["kill_switch_in_memory_latched"] = false;
    }
    invalidate(ctx, a);
    const std::string prefix = notify::account_badge_prefix(a, ctx.label(a));
    if (enabled) {
        const std::string err = res.value("error", std::string());
        ctx.notify_html(prefix + "<b>[🛑 帳號急停已啟動]</b> 已處理在途單：已撤 " + std::to_string(res["cancelled"].get<std::int64_t>()) +
                        " 筆、撤單確認中 " + std::to_string(res["cancel_pending"].get<std::int64_t>()) + " 筆、失敗 " +
                        std::to_string(res["failed"].get<std::int64_t>()) + " 筆" + (err.empty() ? "" : "\n⚠️ 警告：" + notify::esc(err)),
                        true);
    } else {
        ctx.notify_html(prefix + "<b>[✅ 帳號急停已解除]</b> 此帳號恢復監控與交易。");
    }
    ctx.refresh(a);
    return ok_json(res);
}

struct SettingField {
    const char* name;
    enum Kind { Str, Bool, Num, Int, Lit } kind;
    NumBounds bounds;
    std::initializer_list<std::string_view> lits;
    std::optional<std::size_t> max_len;
};

// A static array (never copied): the initializer_list members keep their backing arrays for the program's lifetime.
const SettingField kSettingFields[] = {
        {"broker_type", SettingField::Lit, {}, {"paper", "shioaji_sim", "shioaji_live", "ibkr", "paper_tw", "shioaji_tw_sim", "shioaji_tw_live"}, {}},
        {"account_label", SettingField::Str, {}, {}, 40},
        {"color_scheme", SettingField::Lit, {}, {"tw", "us"}, {}},
        {"fee_rate_pct", SettingField::Num, {"", "0", "", "5"}, {}, {}},
        {"monthly_fee_cap_usd", SettingField::Num, {"", "0", "", "10000000"}, {}, {}},
        {"overflow_fee_rate_pct", SettingField::Num, {"", "0", "", "10"}, {}, {}},
        {"overflow_min_fee_usd", SettingField::Num, {"", "0", "", "500"}, {}, {}},
        {"sec_fee_rate_per_million", SettingField::Num, {"", "0", "", "500"}, {}, {}},
        {"tw_fee_discount", SettingField::Num, {"", "0", "", "1"}, {}, {}},
        {"tw_odd_lot_min_fee_twd", SettingField::Num, {"", "0", "", "500"}, {}, {}},
        {"tw_common_lot_min_fee_twd", SettingField::Num, {"", "0", "", "500"}, {}, {}},
        {"tw_stock_tax_rate_pct", SettingField::Num, {"", "0", "", "5"}, {}, {}},
        {"tw_etf_tax_rate_pct", SettingField::Num, {"", "0", "", "5"}, {}, {}},
        {"default_currency", SettingField::Lit, {}, {"USD", "TWD"}, {}},
        {"open_buffer_minutes", SettingField::Int, {"", "0", "", "30"}, {}, {}},
        {"max_buy_gap_chase_pct", SettingField::Num, {"", "0.1", "", "25"}, {}, {}},
        {"max_sell_gap_drop_pct", SettingField::Num, {"", "0.1", "", "25"}, {}, {}},
        {"protect_sell_avg_cost", SettingField::Bool, {}, {}, {}},
        {"enforce_rth_in_paper", SettingField::Bool, {}, {}, {}},
        {"proximity_stage_pct", SettingField::Num, {"", "0", "", "10"}, {}, {}},
        {"proximity_withdraw_pct", SettingField::Num, {"", "0.2", "", "25"}, {}, {}},
        {"approach_alert_pct", SettingField::Num, {"", "0.2", "", "25"}, {}, {}},
        {"velocity_guard_enabled", SettingField::Bool, {}, {}, {}},
        {"velocity_threshold_pct", SettingField::Num, {"", "0.5", "", "25"}, {}, {}},
        {"velocity_window_minutes", SettingField::Num, {"", "0.5", "", "60"}, {}, {}},
        {"velocity_reversal_pct", SettingField::Num, {"", "0.1", "", "10"}, {}, {}},
        {"velocity_cooldown_minutes", SettingField::Num, {"", "0.5", "", "60"}, {}, {}},
        {"reconcile_interval_minutes", SettingField::Int, {"", "1", "", "120"}, {}, {}},
        {"cash_reconcile_tolerance_usd", SettingField::Num, {"", "0", "", "100000"}, {}, {}},
        {"auto_sync_broker_cash", SettingField::Bool, {}, {}, {}},
        {"strict_live_balance_check", SettingField::Bool, {}, {}, {}},
        {"block_buy_on_cash_mismatch", SettingField::Bool, {}, {}, {}},
        {"protect_active_bot_reserve", SettingField::Bool, {}, {}, {}},
        {"buy_cash_buffer_pct", SettingField::Num, {"", "0", "", "20"}, {}, {}},
        {"shioaji_api_key", SettingField::Str, {}, {}, {}},
        {"shioaji_secret_key", SettingField::Str, {}, {}, {}},
        {"shioaji_ca_path", SettingField::Str, {}, {}, {}},
        {"shioaji_ca_password", SettingField::Str, {}, {}, {}},
        {"shioaji_person_id", SettingField::Str, {}, {}, {}},
        {"telegram_bot_token", SettingField::Str, {}, {}, {}},
        {"telegram_chat_id", SettingField::Str, {}, {}, {}},
        {"access_pin", SettingField::Str, {}, {}, {}},
};

// SettingsPatchRequest.model_dump(exclude_none=True, exclude={"confirm_live_switch"}).
Json read_settings_patch(const Json& body, bool& confirm) {
    Validation v;
    BodyModel m(body, v);
    confirm = m.boolean("confirm_live_switch", false);
    Json patch = Json::object();
    for (const auto& f : kSettingFields) {
        const Json* r = m.raw(f.name);
        if (r == nullptr || r->is_null()) continue;
        const std::size_t before = v.errors().size();
        switch (f.kind) {
            case SettingField::Str: {
                const auto s = m.opt_str(f.name, f.max_len);
                if (v.errors().size() == before && s) patch[f.name] = *s;
                break;
            }
            case SettingField::Bool: {
                const auto b = m.opt_bool(f.name);
                if (v.errors().size() == before && b) patch[f.name] = *b;
                break;
            }
            case SettingField::Num: {
                const auto d = m.opt_dec<Ratio>(f.name, f.bounds);
                if (v.errors().size() == before && d) patch[f.name] = codec::raw_to_json(d->raw(), Ratio::kDecimals);
                break;
            }
            case SettingField::Int: {
                const auto i = m.opt_int(f.name, f.bounds);
                if (v.errors().size() == before && i) patch[f.name] = *i;
                break;
            }
            case SettingField::Lit: {
                const auto l = m.opt_literal(f.name, f.lits);
                if (v.errors().size() == before && l) patch[f.name] = *l;
                break;
            }
        }
    }
    v.check();
    return patch;
}

HttpResponse put_settings(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    bool confirm = false;
    Json patch = read_settings_patch(body, confirm);
    for (const char* f : {"shioaji_api_key", "shioaji_secret_key", "shioaji_ca_path", "shioaji_ca_password", "shioaji_person_id",
                          "telegram_bot_token"}) {
        if (patch.contains(f) && patch[f].get<std::string>().find("\xE2\x80\xA2") != std::string::npos) {
            throw HttpError(400, "敏感欄位 " + std::string(f) + " 不可包含遮罩字元 (•)，若不修改請留空略過或輸入完整新值");
        }
    }
    std::optional<std::string> pin_hash;
    std::string new_pin;
    bool clear_pin = false;
    if (patch.contains("access_pin")) {
        new_pin = std::string(core::text::py_strip(patch["access_pin"].get<std::string>()));
        patch.erase("access_pin");
        if (!new_pin.empty()) {
            std::size_t n = 0;
            for (const char c : new_pin) n += (static_cast<unsigned char>(c) & 0xC0U) != 0x80U ? 1 : 0;
            if (n < 8) throw HttpError(400, "存取 PIN 碼長度至少需 8 碼以上（建議英數混合以防暴力猜解）");
            pin_hash = core::crypto::hash_pin(new_pin);
        } else {
            clear_pin = true;
        }
        ctx.auth.pin_cache().clear();
    }
    if (patch.contains("broker_type")) {
        const std::string bt = patch["broker_type"].get<std::string>();
        patch.erase("broker_type");
        if (bt != std::string(core::to_string(a))) throw HttpError(400, "多帳號模式不可透過 /api/settings 切換券商帳號，請改用 /api/accounts/switch");
    }
    storage::DataStore& store = ctx.store;
    MutationOptions o;
    o.unknown_outcome_on_timeout = false;
    // D07-P2-3: if PUT /api/settings late-commits after 504, still revoke WS/tickets and invalidate caches!
    const bool pin_changed = pin_hash.has_value() || clear_pin;
    o.on_late = [&ctx, a, pin_changed](const Json& r) {
        if (pin_changed) {
            ctx.auth.pin_cache().clear();
            ctx.auth.tickets().clear();
            if (ctx.revoke_all_ws) ctx.revoke_all_ws();
        }
        if (r.is_boolean() && r.get<bool>()) ctx.refresh_live_configured(a);
        invalidate(ctx, a);
        ctx.refresh(a);
    };
    Json res;
    try {
        res = ctx.mutate(a, o, [&store, patch, confirm, pin_hash, clear_pin](engine::EngineContext& e, engine::OrderGateway&) -> Json {
            const auto r = engine::apply_settings(e, store, patch, confirm, pin_hash, clear_pin);
            e.touch();
            return Json(r.broker_changed);
        });
    } catch (const engine::EngineError& e) {
        throw HttpError(400, std::string(e.what()));
    }
    const bool broker_changed = res.is_boolean() && res.get<bool>();
    Json out = Json::object();
    out["ok"] = true;
    out["broker_changed"] = broker_changed;
    if (patch.contains("account_label")) {
        ctx.forget_label(a);
        (void)ctx.label(a);
    }
    const std::string now = ctx.now_iso();
    if (pin_hash || clear_pin) {
        // P1-27: revoke all pending WS tickets and close all active WS sessions immediately on PIN set/change/clear.
        ctx.auth.tickets().clear();
        if (ctx.revoke_all_ws) ctx.revoke_all_ws();
    }
    if (pin_hash) {
        ctx.store.config().set_kv("access_pin_len", std::to_string(new_pin.size()), now);
        ctx.auth.pin_cache().seed(*pin_hash, new_pin, ctx.auth.mono_now_ms());
        out["session_token"] = ctx.auth.issue_session(ctx.auth.settings()).value_or("");
    } else if (clear_pin) {
        ctx.store.config().set_kv("access_pin_len", "0", now);
        out["session_token"] = "";
    }
    if ((patch.contains("telegram_bot_token") || patch.contains("telegram_chat_id")) && ctx.on_telegram_settings_changed) {
        ctx.on_telegram_settings_changed();
    }
    if (broker_changed) {
        ctx.refresh_live_configured(a);
        engine::AccountActor& act = ctx.actor(a);
        MutationOptions ro;
        ro.unknown_outcome_on_timeout = false;
        ro.on_late = [&ctx, a](const Json&) {
            invalidate(ctx, a);
            ctx.refresh(a);
        };
        try {
            out["broker"] = ctx.mutate(a, ro, [&ctx, a, &act](engine::EngineContext& e, engine::OrderGateway&) {
                return broker_status_json(ctx.manager.reload_broker_on_strand(a, act, e, true));
            });
        } catch (const engine::EngineError& e) {
            throw HttpError(400, std::string(e.what()));
        }
    } else {
        out["broker"] = ctx.read(a, [](engine::EngineContext& e, engine::OrderGateway&) { return broker_status_json(e.broker().get_status()); });
    }
    invalidate(ctx, a);
    ctx.refresh(a);
    return ok_json(out);
}

HttpResponse paper_reset(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    feeds::MarketDataProvider* md = md_of(ctx, a);
    Json res;
    try {
        res = ctx.mutate(a, {}, [md](engine::EngineContext& e, engine::OrderGateway&) { return engine::reset_paper_sandbox(e, md); });
    } catch (const engine::EngineError& e) {
        throw HttpError(403, std::string(e.what()));
    }
    invalidate(ctx, a);
    ctx.refresh(a);
    return ok_json(res);
}

HttpResponse reconnect(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    auto tracker = ctx.reconnect_tracker;
    {
        const std::lock_guard<std::mutex> lock(tracker->mu);
        if (!tracker->in_flight.insert(a).second) {
            throw HttpError(409, "帳號 " + std::string(core::to_string(a)) + " 正在重新連線中，請稍候再試");
        }
    }
    auto release = std::shared_ptr<void>(nullptr, [tracker, a](void*) {
        const std::lock_guard<std::mutex> lock(tracker->mu);
        tracker->in_flight.erase(a);
    });
    engine::AccountActor& act = ctx.actor(a);
    MutationOptions o;
    o.unknown_outcome_on_timeout = false;
    o.on_late = [&ctx, a](const Json&) {
        invalidate(ctx, a);
        ctx.refresh(a);
    };
    Json st;
    try {
        st = ctx.mutate(a, o, [&ctx, a, &act, release = std::move(release)](engine::EngineContext& e, engine::OrderGateway&) {
            return broker_status_json(ctx.manager.reload_broker_on_strand(a, act, e, true));
        });
    } catch (const engine::EngineError& e) {
        throw HttpError(400, std::string(e.what()));
    }
    invalidate(ctx, a);
    ctx.refresh(a);
    return ok_json(st);
}

HttpResponse broker_sync(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    MutationOptions o;
    o.unknown_outcome_on_timeout = false;
    o.on_late = [&ctx, a](const Json& r) {
        const Json evs = r.value("synced_events", Json::array());
        if (!evs.empty()) ctx.notify_json(a, evs);
        ctx.refresh(a, evs);
    };
    Json res = ctx.mutate(a, o, [](engine::EngineContext& e, engine::OrderGateway&) {
        Json out = Json::object();
        // P1-4 + REG-P1-01: never bypass !recovery_complete() on non-paper accounts; attempt full startup recovery first!
        if (!e.profile().paper && !e.recovery_complete()) {
            if (e.broker().session_connected_for_recovery()) (void)engine::run_startup_recovery(e);
            if (!e.recovery_complete()) {
                out["synced_events"] = Json::array();
                Json rec = Json::object();
                rec["last_sync_at"] = e.now_iso();
                rec["status"] = "unavailable";
                rec["mismatches"] = Json::array();
                rec["message"] = "啟動復原尚未完成（可能存在損毀列或券商連線異常），已阻斷同步對帳以防狀態錯亂";
                out["reconciliation"] = std::move(rec);
                e.touch();
                return out;
            }
        }
        // V-14 + REG-P1-01: pass &sync_had_err so POST /api/broker/sync NEVER runs reconcile / auto_sync after order_settle_failed,
        // and unlocks any pending strand resync once manual order sync succeeds cleanly!
        bool sync_had_err = false;
        const std::int64_t sync_gen = e.broker().session_generation();
        out["synced_events"] = events_to_json(engine::sync_broker_orders(e, false, false, &sync_had_err));
        if (!sync_had_err && !e.profile().paper) e.broker().complete_strand_resync(sync_gen);
        if (sync_had_err && !e.profile().paper) {
            Json rec = Json::object();
            rec["last_sync_at"] = e.now_iso();
            rec["status"] = "unavailable";
            rec["mismatches"] = Json::array();
            rec["message"] = "委託同步發生異常或存在損毀紀錄，已暫停庫存與資金對帳（防重複記帳）";
            out["reconciliation"] = std::move(rec);
        } else {
            out["reconciliation"] = engine::reconcile_positions(e);
        }
        e.touch();
        return out;
    });
    if (!res["synced_events"].empty()) ctx.notify_json(a, res["synced_events"]);
    invalidate(ctx, a);
    ctx.refresh(a, res["synced_events"]);
    return ok_json(res);
}

HttpResponse apply_cash_sync(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    bool confirm_t0 = false;
    if (!req.body.empty()) {
        const Json body = Json::parse(req.body, nullptr, false);
        if (body.is_object() && body.contains("confirm_tw_t0_settled") && body["confirm_tw_t0_settled"].is_boolean()) {
            confirm_t0 = body["confirm_tw_t0_settled"].get<bool>();
        }
    }
    Json res = ctx.mutate(a, {}, [confirm_t0](engine::EngineContext& e, engine::OrderGateway&) {
        Json r = engine::apply_broker_cash_sync(e, confirm_t0);
        e.touch();
        return r;
    });
    invalidate(ctx, a);
    ctx.refresh(a);
    return ok_json(res);
}

HttpResponse wallet_withdrawable(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const bool refresh = query_bool(req, "refresh", false);
    Json res = ctx.read(a, [refresh](engine::EngineContext& e, engine::OrderGateway&) {
        return engine::compute_safe_withdrawable(e, refresh);
    });
    return ok_json(res);
}

HttpResponse acknowledge_cash_deficit(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    const Json body = require_object_body(req);
    Validation v;
    BodyModel m(body, v);
    const std::string reason = m.str("reason", std::nullopt, 512);
    const bool reduce_capital = m.boolean("reduce_total_capital", true);
    const bool deduct_skimmed = m.boolean("deduct_skimmed_first", false);
    const bool confirm_t0 = m.boolean("confirm_tw_t0_settled", false);
    const auto body_key = m.opt_str("idempotency_key", 128);
    v.check();
    const std::string key = require_idempotency_key(req, body_key);
    return with_replay(ctx, a, key, req, [&](bool replayed) {
        MutationOptions o;
        o.idempotency_key = key;
        auto db_replayed = std::make_shared<std::atomic<bool>>(false);
        Json res = ctx.mutate(a, o, [reason, reduce_capital, deduct_skimmed, confirm_t0, key, db_replayed](engine::EngineContext& e, engine::OrderGateway&) {
            bool local_replayed = false;
            std::vector<engine::EngineEvent> synced_evs;
            Json r = engine::acknowledge_cash_deficit(e, reason, reduce_capital, key, deduct_skimmed, &local_replayed, &synced_evs, confirm_t0);
            db_replayed->store(local_replayed, std::memory_order_relaxed);
            if (!synced_evs.empty()) r["synced_events"] = events_to_json(synced_evs);
            e.touch();
            return r;
        });
        invalidate(ctx, a);
        const Json synced_evs = res.value("synced_events", Json::array());
        if (!replayed && !db_replayed->load(std::memory_order_relaxed)) {
            if (!synced_evs.empty()) ctx.notify_json(a, synced_evs);
            const std::string prefix = notify::account_badge_prefix(a, ctx.label(a));
            const std::string r_txt = res.value("reason", reason);
            const std::string msg = res.value("message", std::string());
            ctx.notify_html(prefix + "<b>[🧾 資金短少已登記對齊]</b> 原因：" + notify::esc(r_txt) +
                            (msg.empty() ? "" : "\n" + notify::esc(msg)));
        }
        ctx.refresh(a, synced_evs.empty() ? std::optional<Json>{} : std::optional<Json>(synced_evs));
        return ok_json(res);
    });
}

HttpResponse telegram_test(AppContext& ctx, const HttpRequest& req, const RouteParams&) {
    const BrokerType a = ctx.account_of(req);
    ctx.forget_label(a);
    const std::string label = ctx.label(a);
    if (ctx.notifier == nullptr) throw HttpError(400, "尚未設定 Telegram Bot Token 或 Chat ID");
    const auto r = ctx.notifier->send_test(a, label);
    if (!r.ok) throw HttpError(400, r.message);
    Json out = Json::object();
    out["ok"] = true;
    out["message"] = r.message;
    return ok_json(out);
}

}  // namespace

void register_pools_settings_routes(RouteTable& t) {
    t.add("GET", "/api/ledger", list_ledger);
    t.add("GET", "/api/ledger/export.csv", export_csv);
    t.add("PATCH", "/api/pools", patch_pools);
    t.add("PUT", "/api/pools", put_pools);
    t.add("POST", "/api/pools/sync-broker-balance", sync_balance);
    t.add("POST", "/api/pools/withdraw-skimmed", withdraw);
    t.add("POST", "/api/kill-switch", kill_switch);
    t.add("PUT", "/api/settings", put_settings);
    t.add("POST", "/api/paper/reset", paper_reset);
    t.add("POST", "/api/broker/reconnect", reconnect);
    t.add("POST", "/api/broker/sync", broker_sync);
    t.add("POST", "/api/broker/apply-cash-sync", apply_cash_sync);
    t.add("GET", "/api/wallet/withdrawable", wallet_withdrawable);
    t.add("POST", "/api/broker/cash-sync/acknowledge-deficit", acknowledge_cash_deficit);
    t.add("POST", "/api/telegram/test", telegram_test);
}

}  // namespace gt::api
