// GridTrader route C - M4-A per-account engine context (see engine_context.hpp).
#include "engine/engine_context.hpp"

#include "engine/broker_health.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/fees_tw.hpp"
#include "market/fees_us.hpp"
#include "market/session_tw.hpp"

#include <stdexcept>

namespace gt::engine {

EngineContext::EngineContext(EngineDeps deps)
    : deps_(std::move(deps)),
      profile_(make_profile(deps_.account, deps_.broker ? deps_.broker->broker_type() : deps_.account)),
      kill_(*deps_.ledger, deps_.marker_dir, deps_.account, *deps_.clock) {
    if (deps_.ledger == nullptr || !deps_.broker || deps_.clock == nullptr || deps_.calendar == nullptr) {
        throw std::invalid_argument("EngineContext: ledger, broker, clock and calendar are required");
    }
}

void EngineContext::replace_broker(std::shared_ptr<broker::IBroker> b) {
    if (!b || b->broker_type() != deps_.account) {
        throw EngineError("帳號 " + std::string(core::to_string(deps_.account)) + " 只能替換為同帳號的券商物件（隔離保護）");
    }
    deps_.broker = std::move(b);
    touch();
}

storage::AppSettings EngineContext::load_settings() const {
    if (deps_.settings) return deps_.settings();
    storage::AppSettings s;
    s.broker_type = deps_.account;
    return s;
}

storage::AppSettings EngineContext::settings() const {
    if (settings_scope_ == 0) return load_settings();
    if (!settings_memo_) settings_memo_ = load_settings();  // M5 SettingsSnapshot: read once per evaluation
    return *settings_memo_;
}

market::MarketSessionInfo EngineContext::session(const storage::AppSettings* s) const {
    const int buffer = static_cast<int>(s != nullptr ? s->open_buffer_minutes : settings().open_buffer_minutes);
    market::MarketSessionInfo sess = market::market_session(market(), now_ms(), *calendar(), buffer);
    if (runtime_.session_overlay) runtime_.session_overlay(sess);  // M4-B: TW open facts beat the calendar
    return sess;
}

bool EngineContext::must_queue_for_rth(const market::MarketSessionInfo& sess, const storage::AppSettings& s) const {
    if (sess.can_execute_rth_now) return false;
    if (profile_.shioaji) return true;
    return s.enforce_rth_in_paper;
}

std::string EngineContext::now_iso() const { return core::format_iso_utc(now_ms()); }

std::string EngineContext::year_month() const { return now_iso().substr(0, 7); }

Money EngineContext::monthly_volume(const std::optional<std::string>& exclude_order_id) const {
    return db().monthly_traded_volume(year_month(), exclude_order_id);
}

FeeQuote EngineContext::calc_fees(core::Action action, Shares qty, Px price, std::string_view symbol,
                                  const FeeArgs& args, const storage::AppSettings* s) const {
    const storage::AppSettings owned = s != nullptr ? storage::AppSettings{} : settings();
    const storage::AppSettings& st = s != nullptr ? *s : owned;
    FeeQuote q;
    if (market() == core::Market::TW) {
        market::TwFeeParams p;
        p.fee_discount = st.tw_fee_discount;
        p.odd_lot_min_fee = st.tw_odd_lot_min_fee_twd;
        p.common_lot_min_fee = st.tw_common_lot_min_fee_twd;
        p.stock_tax_rate_pct = st.tw_stock_tax_rate_pct;
        p.etf_tax_rate_pct = st.tw_etf_tax_rate_pct;
        const auto b = market::compute_tw_order_fees(action, qty, price, symbol, p, args.order_type, args.tif, args.actual_lot);
        q.gross = b.gross.money();
        q.commission = b.commission.money();
        q.tax = b.tax.money();
        q.total_fees = b.total_fees.money();
        q.net_settlement = b.net_settlement.money();
        return q;
    }
    market::UsFeeParams p;
    const Money base = args.monthly_base ? *args.monthly_base : monthly_volume(args.exclude_order_id);
    p.monthly_used_before = base + max_money(args.extra_monthly_volume, Money{});
    p.monthly_cap = st.monthly_fee_cap_usd;
    p.promo_fee_rate_pct = st.fee_rate_pct;
    p.overflow_fee_rate_pct = st.overflow_fee_rate_pct;
    p.overflow_min_fee = st.overflow_min_fee_usd;
    p.taf_per_share = st.taf_fee_per_share_usd;
    p.taf_max = st.taf_max_fee_usd;
    p.sec_rate_per_million = st.sec_fee_rate_per_million;
    const auto b = market::compute_us_order_fees(action, qty, price, p);
    q.gross = b.gross.money();
    q.commission = b.commission.money();
    q.tax = (b.taf_fee + b.sec_fee).money();
    q.taf = b.taf_fee.money();
    q.sec = b.sec_fee.money();
    q.total_fees = b.total_fees.money();
    q.net_settlement = b.net_settlement.money();
    return q;
}

storage::AccountPools EngineContext::pools() const { return db().get_pools(now_iso()); }

storage::AccountPools EngineContext::save_pools(const storage::AccountPools& p, std::optional<bool> confirm) {
    storage::AccountPools saved = db().save_pools(p, std::nullopt, confirm, now_iso());
    balance_.cash_backoff_until.clear();  // M5-Fix P1-A: the pools changed -> cash-blocked legs may try again at once
    ++balance_.cash_epoch;                // V-P1-3: wake cash-deferred compensation rows immediately on pool change
    return saved;
}

namespace {

bool ends_with(std::string_view s, std::string_view suf) noexcept {
    return s.size() >= suf.size() && s.substr(s.size() - suf.size()) == suf;
}

bool starts_with(std::string_view s, std::string_view pre) noexcept {
    return s.size() >= pre.size() && s.substr(0, pre.size()) == pre;
}

std::optional<core::LogLevel> alert_log_level(std::string_view kind) noexcept {
    if (kind == "broker_recovered_alert" || kind == "reconcile_recovered_alert" || kind == "bot_eval_recovered" ||
        kind == "buy_cash_recovered" || kind == "unknown_order_bound") {
        return core::LogLevel::Info;
    }
    if (kind == "cash_overdraft_alert" || kind == "ca_expired_alert" || kind == "order_unknown" ||
        kind == "order_needs_review" || kind == "bot_eval_error" || kind == "trailing_stop_unfilled_alert" ||
        kind == "position_protection_failed" || kind == "kill_switch_triggered" || kind == "kill_switch_engaged" ||
        kind == "startup_recovery_corrupt_orders" || kind == "open_mkt_reprice_failed" ||
        kind == "open_mkt_reprice_partial_alert" || starts_with(kind, "corrupt_")) {
        return core::LogLevel::Error;
    }
    if (is_telegram_critical_kind(kind) || kind == "account_mismatch" || kind == "reconcile_mismatch_alert" ||
        kind == "buy_blocked_insufficient_cash" || kind == "compensation_failed" || kind == "etf_basket_aborted" ||
        kind == "corporate_action_detected" || kind == "typhoon_closure_alert") {
        return core::LogLevel::Warn;
    }
    if (kind.find("recovered") == std::string_view::npos &&
        (ends_with(kind, "_alert") || ends_with(kind, "_error") || ends_with(kind, "_failed") ||
         ends_with(kind, "_warning") || ends_with(kind, "_blocked") || ends_with(kind, "_mismatch") ||
         ends_with(kind, "_unknown") || ends_with(kind, "_needs_review"))) {
        return core::LogLevel::Warn;
    }
    return std::nullopt;
}

std::string safe_json_str(const Json& obj, const char* key, std::size_t max_cp = 120) {
    if (!obj.is_object() || !obj.contains(key) || !obj[key].is_string()) return {};
    const std::string clean = core::text::sanitize_sensitive_text(obj[key].get_ref<const std::string&>());
    return std::string(core::text::truncate_utf8_code_points(clean, max_cp));
}

}  // namespace

void EngineContext::log_notable_event(const EngineEvent& ev) const noexcept {
    const auto lvl = alert_log_level(ev.type);
    if (!lvl) return;
    try {
        std::vector<core::LogField> fields;
        fields.emplace_back("account", std::string(core::to_string(deps_.account)));
        fields.emplace_back("alert_kind", ev.type);
        if (ev.payload.is_object()) {
            for (const char* k : {"symbol", "order_id", "bot_id", "comp_id"}) {
                if (const std::string v = safe_json_str(ev.payload, k, 64); !v.empty()) fields.emplace_back(k, v);
            }
            for (const char* mk : {"message", "reason", "error", "detail"}) {
                if (const std::string m = safe_json_str(ev.payload, mk, 200); !m.empty()) {
                    fields.emplace_back("message", m);
                    break;
                }
            }
            if (ev.payload.contains("mismatches") && ev.payload["mismatches"].is_array()) {
                fields.emplace_back("mismatch_count", static_cast<std::int64_t>(ev.payload["mismatches"].size()));
            }
            if (ev.payload.contains("cash") && ev.payload["cash"].is_object()) {
                const Json& c = ev.payload["cash"];
                if (const std::string cs = safe_json_str(c, "status", 32); !cs.empty()) fields.emplace_back("cash_status", cs);
                const auto push_num = [&](const char* k) {
                    if (!c.contains(k) || c[k].is_null()) return;
                    if (c[k].is_number()) fields.emplace_back(k, c[k].dump());
                    else if (c[k].is_string()) {
                        if (const std::string v = safe_json_str(c, k, 32); !v.empty()) fields.emplace_back(k, v);
                    }
                };
                push_num("adjusted_diff_usd");
                push_num("diff_usd");
            }
        }
        log_event(*lvl, "engine_alert", fields);
    } catch (...) {
        // Telemetry must never disrupt trading execution
    }
}

void EngineContext::emit_ws(const EngineEvent& ev) const {
    if (!deps_.on_event) return;
    try {
        deps_.on_event(ev);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "event_sink_failed",
                  {{"event", ev.type}, {"error", core::text::sanitize_sensitive_text(e.what())}});
    }
}

void EngineContext::emit(const EngineEvent& ev) const {
    log_notable_event(ev);
    emit_ws(ev);
    // M4 P1-6: the critical alerts Python pushes at their emitter reach Telegram whoever emits them
    if (is_telegram_critical_kind(ev.type)) notify_impl({ev}, false);
}

void EngineContext::notify_impl(const std::vector<EngineEvent>& evs, bool log_alerts) const {
    if (evs.empty()) return;
    if (log_alerts) {
        for (const auto& ev : evs) log_notable_event(ev);
    }
    if (!deps_.on_notify) return;
    try {
        deps_.on_notify(evs);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "notify_failed", {{"error", core::text::sanitize_sensitive_text(e.what())}});
    }
}

void EngineContext::notify(const std::vector<EngineEvent>& evs) const { notify_impl(evs, true); }

void EngineContext::emit_and_notify(const EngineEvent& ev) const {
    log_notable_event(ev);
    emit_ws(ev);  // exactly one Telegram push, critical kind or not
    notify_impl({ev}, false);
}

}  // namespace gt::engine
