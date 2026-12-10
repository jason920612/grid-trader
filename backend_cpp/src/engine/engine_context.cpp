// GridTrader route C - M4-A per-account engine context (see engine_context.hpp).
#include "engine/engine_context.hpp"

#include "engine/broker_health.hpp"

#include "core/civil_time.hpp"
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

void EngineContext::emit_ws(const EngineEvent& ev) const {
    if (!deps_.on_event) return;
    try {
        deps_.on_event(ev);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "event_sink_failed", {{"event", ev.type}, {"error", std::string(e.what())}});
    }
}

void EngineContext::emit(const EngineEvent& ev) const {
    emit_ws(ev);
    // M4 P1-6: the critical alerts Python pushes at their emitter reach Telegram whoever emits them
    if (is_telegram_critical_kind(ev.type)) notify({ev});
}

void EngineContext::notify(const std::vector<EngineEvent>& evs) const {
    if (!deps_.on_notify || evs.empty()) return;
    try {
        deps_.on_notify(evs);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "notify_failed", {{"error", std::string(e.what())}});
    }
}

void EngineContext::emit_and_notify(const EngineEvent& ev) const {
    emit_ws(ev);  // exactly one Telegram push, critical kind or not
    notify({ev});
}

}  // namespace gt::engine
