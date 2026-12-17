// GridTrader route C - read-only API bodies, part 3: GET /api/dashboard (strategy_engine.get_dashboard_snapshot in
// the "broker disconnected, no cached quote" state; see dto.hpp for the M2 scope).
#include "api/dto.hpp"

#include "api/dashboard_live.hpp"
#include "core/civil_time.hpp"

#include "core/text.hpp"
#include "market/calendar_twse.hpp"
#include "market/session_tw.hpp"
#include "storage/codec_bot.hpp"
#include "storage/codec_comp.hpp"
#include "storage/codec_order.hpp"
#include "storage/codec_settings.hpp"
#include "storage/kill_marker.hpp"

namespace gt::api::dto {
using core::BrokerType;
using core::Money;
using core::Round;

namespace {

Json session_json(const market::MarketSessionInfo& s) {
    Json j = Json::object();
    j["session"] = std::string(core::to_string(s.session));
    j["label_zh"] = s.label_zh;
    j["is_rth"] = s.is_rth;
    j["is_open_buffer"] = s.is_open_buffer;
    j["can_execute_rth_now"] = s.can_execute_rth_now;
    j["is_preopen_digest_window"] = s.is_preopen_digest_window;
    j["is_dst"] = s.is_dst;
    j["rth_hours_tw"] = s.rth_hours_tw;
    j["et_time_str"] = s.et_time_str;
    j["tw_time_str"] = s.tw_time_str;
    j["next_rth_exec_tw"] = s.next_rth_exec_tw;
    j["next_rth_exec_iso"] = s.next_rth_exec_iso;
    j["seconds_until_rth_exec"] = s.seconds_until_rth_exec;
    j["open_buffer_minutes"] = s.open_buffer_minutes;
    j["et_date_str"] = s.et_date_str;
    j["effective_et_date_str"] = s.effective_et_date_str;
    j["market"] = std::string(core::to_string(s.market));
    j["is_closing_auction"] = s.is_closing_auction;
    j["is_preopen_auction"] = s.is_preopen_auction;
    return j;
}

Json broker_status(BrokerType aid, const std::string& label) {
    const bool tw = core::market_of(aid) == core::Market::TW;
    Json b = Json::object();
    b["broker_type"] = std::string(core::to_string(aid));
    b["connected"] = false;
    b["account_id"] = "";
    b["mode_label"] = label;
    b["shioaji_installed"] = false;
    b["supports_us_subbrokerage"] = !tw;
    b["degraded"] = false;
    b["quote_fallback_active"] = false;
    b["message"] = "C++ M2 唯讀伺服器：未連線券商（僅提供帳本唯讀檢視）";
    b["market"] = tw ? "TW" : "US";
    b["currency"] = std::string(currency_of(aid));
    b["subscribed_count"] = 0;
    b["subscription_limit"] = 150;
    for (const char* k : {"usage_bytes", "usage_limit_bytes", "usage_remaining_bytes", "usage_connections"}) b[k] = nullptr;
    for (const char* k : {"snapshot_requests", "snapshot_symbols_requested", "free_quote_requests", "browse_cache_hits",
                          "quiet_hold_hits"}) {
        b[k] = 0;
    }
    b["quote_quiet_mode"] = false;
    b["ca_expire_at"] = nullptr;
    b["ca_days_left"] = nullptr;
    b["ca_expiry_warning"] = false;
    b["ca_expired"] = false;
    b["maintenance_window"] = false;
    return b;
}

Json reconciliation(BrokerType aid, std::size_t open_orders, std::size_t needs_review, const storage::PortfolioSnapshot& snap) {
    const bool paper = is_paper_account(aid);
    const bool sim = storage::codec::is_simulation_account(aid);
    const std::string st = paper ? "paper_simulated" : "unavailable";
    std::string cash_msg;
    std::string msg;
    if (paper) {
        cash_msg = "模擬盤本機帳本，免外部券商資金對帳";
        msg = "模擬盤本機撮合，免外部券商對帳";
    } else if (sim) {
        cash_msg = "模擬帳號以本機模擬資金池為準，不與券商餘額對帳";
        msg = "尚未完成首次券商委託／庫存對帳（按「同步」或重新連線後自動更新）";
    } else {
        cash_msg = "尚未取得券商 " + std::string(currency_of(aid)) + " 交割戶餘額（待首次對帳）";
        msg = "尚未完成首次券商委託／庫存對帳（按「同步」或重新連線後自動更新）";
    }
    Json cash = Json::object();
    cash["supported"] = false;
    cash["status"] = st;
    cash["currency"] = std::string(currency_of(aid));
    for (const char* k : {"local_broker_cash_usd", "local_skimmed_pool_usd", "local_expected_broker_usd", "local_reserved_buy_usd"}) {
        cash[k] = 0.0;
    }
    cash["broker_available_cash_usd"] = nullptr;
    cash["broker_total_cash_usd"] = nullptr;
    cash["pending_settlement_usd"] = 0.0;
    cash["diff_usd"] = 0.0;
    cash["tolerance_usd"] = 1.0;
    cash["auto_synced"] = false;
    cash["message"] = cash_msg;
    Json r = Json::object();
    r["status"] = st;
    r["positions_verified"] = false;
    r["last_sync_at"] = nullptr;
    r["open_orders_count"] = open_orders;
    r["needs_review_count"] = needs_review;
    r["mismatches"] = Json::array();
    r["cash"] = std::move(cash);
    r["message"] = msg;
    r["corrupt_bots_count"] = snap.bots.corrupt.size();
    r["corrupt_manual_positions_count"] = snap.manual_positions.corrupt.size();
    r["corrupt_custom_etfs_count"] = snap.custom_etfs.corrupt.size();
    const std::string scope = paper ? "持倉資料" : "真實持倉";
    const auto warn = [&](const char* key, const char* what, const auto& rows) {
        if (rows.empty()) return;
        std::string names;
        for (const auto& c : rows) names += (names.empty() ? "" : "、") + c.label;
        r[key] = "偵測到 " + std::to_string(rows.size()) + " 筆" + what + "帳本資料異常（" + names + "），為保護" + scope +
                 "未自動覆寫，請立即檢查資料庫！";
    };
    warn("corrupt_manual_positions_warning", "手動現股持倉", snap.manual_positions.corrupt);
    warn("corrupt_custom_etfs_warning", "自組 ETF ", snap.custom_etfs.corrupt);
    return r;
}

Json masked_settings(const storage::AppSettings& s, bool kill_latched) {
    Json j = storage::codec::encode_settings(s);
    j["kill_switch"] = s.kill_switch || kill_latched;
    const auto mask = [&j](const char* k, const std::string& v) { j[k] = v.empty() ? "" : "••••••••"; };
    mask("shioaji_api_key", s.shioaji_api_key);
    mask("shioaji_secret_key", s.shioaji_secret_key);
    mask("shioaji_ca_path", s.shioaji_ca_path);
    mask("shioaji_ca_password", s.shioaji_ca_password);
    mask("shioaji_person_id", s.shioaji_person_id);
    mask("telegram_bot_token", s.telegram_bot_token);
    j["has_pin"] = !s.access_pin_hash.empty() || !s.access_pin.empty();
    j["access_pin"] = "";
    j.erase("access_pin_hash");
    return j;
}

bool waiting_like(std::string_view st) { return st == "waiting" || st == "staged" || st == "submitted"; }

// round((a - b) / b * 100, 2) as a JSON number (b > 0).
Json pct_diff(core::Px a, core::Px b) {
    const std::int64_t raw = core::mul_div_or_throw((a - b).raw(), 100 * Money::kScale, b.raw(), Round::HalfEven);
    return money(core::round_to(Money::from_raw(raw), 2, Round::HalfEven));
}

Json pxj(core::Px p) { return Json(storage::codec::raw_to_double(p.raw(), core::Px::kDecimals)); }
Json rj(core::Ratio r) { return Json(storage::codec::raw_to_double(r.raw(), core::Ratio::kDecimals)); }

// round(part / whole * 100, 2) as a JSON number (whole > 0).
Json pct_of2(Money part, Money whole) {
    const std::int64_t raw = core::mul_div_or_throw(part.raw(), 100 * Money::kScale, whole.raw(), Round::HalfEven);
    return money(core::round_to(Money::from_raw(raw), 2, Round::HalfEven));
}

struct Valued {
    Money mv;
    bool no_live_quote{false};
    std::optional<feeds::Quote> shown;  // the displayed quote (valuation quote when held, else the fetched one)
};

// The valuation rule of get_dashboard_snapshot for one holding (bots + manual positions).
Valued value_holding(const DashboardLive& live, const std::string& symbol, core::Shares shares, Money cost_val, bool& cost_fallback,
                     bool& stale, std::optional<std::string>& as_of) {
    Valued v;
    const auto it = live.quotes.find(symbol);
    const LiveQuote empty;
    const LiveQuote& lq = it == live.quotes.end() ? empty : it->second;
    v.no_live_quote = (!live.paper_broker && !lq.valuation) || (!lq.display && !lq.valuation);
    v.shown = shares.is_positive() && lq.valuation ? lq.valuation : lq.display;
    if (shares.is_positive() && v.no_live_quote) {
        v.mv = cost_val;
        cost_fallback = true;
        return v;
    }
    if (!lq.valuation && !lq.display) return v;  // flat, no quote at all
    const feeds::Quote& eff = lq.valuation ? *lq.valuation : *lq.display;
    v.mv = round2(core::notional(eff.price, shares));
    if (shares.is_positive() && !live.paper_broker) {
        stale = stale || lq.valuation_stale;
        if (eff.ts_utc_ms > 0) {
            const std::string ts = core::format_iso_utc(eff.ts_utc_ms);
            if (!as_of || ts < *as_of) as_of = ts;
        }
    }
    return v;
}

}  // namespace

Json dashboard(storage::DataStore& store, BrokerType aid, std::int64_t now_utc_ms, const std::string& now_iso,
               const DashboardLive* live, bool read_only_snapshot,
               const storage::AppSettings* settings_override, storage::LedgerDb* ledger_override,
               const storage::PortfolioSnapshot* snap_override) {
    storage::LedgerDb& ledger = ledger_override != nullptr ? *ledger_override : store.ledger(aid);
    const storage::AppSettings s = settings_override != nullptr ? *settings_override : store.settings_for(aid);
    std::optional<storage::PortfolioSnapshot> owned_snap;
    if (snap_override == nullptr) {
        owned_snap.emplace(read_only_snapshot ? ledger.portfolio_snapshot_readonly(now_iso)
                                              : ledger.portfolio_snapshot(now_iso));
    }
    const storage::PortfolioSnapshot& snap = snap_override != nullptr ? *snap_override : *owned_snap;
    const auto open_orders = ledger.list_open_orders_safe().valid;
    const auto needs_review = ledger.list_needs_review_orders_safe().valid;
    const auto comps = ledger.list_compensation_orders_safe().valid;
    const bool latched = live != nullptr ? live->kill_latched : storage::kill_marker_present(store.data_dir(), aid);
    const std::string label_raw(core::text::py_strip(s.account_label));
    const std::string label = label_raw.empty() ? std::string(default_account_label(aid)) : label_raw;

    Money wide_mv, core_mv, manual_mv, etf_mv, unrealized_total, bot_holdings;
    Money archived_etf_pnl;
    try {
        archived_etf_pnl = ledger.archived_custom_etf_realized_pnl();
    } catch (const std::exception&) {
    }
    Money realized = ledger.total_manual_realized_pnl() + archived_etf_pnl;
    std::int64_t staged_orders = 0, monitored = 0, active_bots = 0, positions = 0;
    bool cost_fallback = false;
    bool stale = false;
    std::optional<std::string> as_of;
    Json bots = Json::array();
    for (const auto& b : snap.bots.valid) {
        const bool paused = b.is_paused || b.status == core::BotStatus::Paused;
        if (!paused) ++active_bots;
        if (b.total_shares.is_positive()) ++positions;
        if (live != nullptr && b.custom_etf_id) {  // _enrich_etf_bot
            const auto it = live->etf_bots.find(b.id);
            Json d = it != live->etf_bots.end() ? it->second : storage::codec::encode_bot(b);
            const Money mv = d.contains("market_value_usd") && d["market_value_usd"].is_number()
                                 ? Money::from_raw(storage::codec::number_to_raw(d["market_value_usd"], Money::kDecimals, {}, "mv"))
                                 : Money{};
            const Money un = d.contains("unrealized_pnl_usd") && d["unrealized_pnl_usd"].is_number()
                                 ? Money::from_raw(storage::codec::number_to_raw(d["unrealized_pnl_usd"], Money::kDecimals, {}, "u"))
                                 : Money{};
            ((b.strategy_type == storage::StrategyType::WideGrid || b.strategy_type == storage::StrategyType::ClassicGrid) ? wide_mv : core_mv) += mv;
            bot_holdings += mv;
            unrealized_total += un;
            realized += b.realized_profit_usd;
            for (const char* k : {"tranches", "tp_tiers"}) {
                if (!d.contains(k)) continue;
                for (const auto& leg : d[k]) {
                    const std::string st = leg.value("status", std::string());
                    if (st == "submitted" || st == "cancel_pending" || st == "unknown") ++staged_orders;
                    else if ((st == "waiting" || st == "armed") && leg.value("planned_shares", std::int64_t{0}) > 0 && !b.is_paused) ++monitored;
                }
            }
            bots.push_back(std::move(d));
            continue;
        }
        Money cost_val = round2(core::notional(b.avg_cost, b.total_shares));
        if (b.custom_etf_id) {
            cost_val = Money{};
            for (const auto& c : b.etf_constituents) {
                if (c.shares.is_positive()) cost_val += c.total_cost_basis.is_positive() ? round2(c.total_cost_basis)
                                                                                        : round2(core::notional(c.avg_cost, c.shares));
            }
        }
        Valued v;
        if (live != nullptr) {
            v = value_holding(*live, b.symbol, b.total_shares, cost_val, cost_fallback, stale, as_of);
        } else {
            v.mv = b.total_shares.is_positive() ? cost_val : Money{};
            v.no_live_quote = true;
            if (b.total_shares.is_positive()) cost_fallback = true;
        }
        const Money mv = v.mv;
        const Money unrealized = b.total_shares.is_positive() && live != nullptr ? round2(mv - cost_val) : Money{};
        (b.strategy_type == storage::StrategyType::WideGrid ? wide_mv : core_mv) += mv;
        bot_holdings += mv;
        unrealized_total += unrealized;
        realized += b.realized_profit_usd;
        const std::optional<core::Px> qpx =
            live != nullptr && !v.no_live_quote && v.shown ? std::optional<core::Px>(v.shown->price) : std::nullopt;
        std::optional<core::Px> fetched;
        if (live != nullptr) {
            const auto lq_it = live->quotes.find(b.symbol);
            if (lq_it != live->quotes.end() && lq_it->second.display) fetched = lq_it->second.display->price;
        }
        Json d = storage::codec::encode_bot(b);
        for (auto& tr : d["tranches"]) {
            const std::string st = tr["status"].get<std::string>();
            const core::Px trig = tr["trigger_price"].is_number()
                                      ? core::Px::from_raw(storage::codec::number_to_raw(tr["trigger_price"], core::Px::kDecimals, {}, "trig"))
                                      : core::Px{};
            if (waiting_like(st)) {
                tr["distance_pct"] = (!v.no_live_quote && fetched && trig.is_positive()) ? pct_diff(*fetched, trig) : Json();
            }
            const std::int64_t rem = tr["planned_shares"].get<std::int64_t>() - tr["filled_shares"].get<std::int64_t>();
            if ((st == "staged" || st == "submitted" || st == "cancel_pending" || st == "unknown")) {
                if (rem > 0) ++staged_orders;
            } else if (st == "waiting" && tr["planned_shares"].get<std::int64_t>() > 0 && !paused) {
                ++monitored;
            }
        }
        for (auto& tp : d["tp_tiers"]) {
            const std::string st = tp["status"].get<std::string>();
            const core::Px targ = tp["target_price"].is_number()
                                      ? core::Px::from_raw(storage::codec::number_to_raw(tp["target_price"], core::Px::kDecimals, {}, "targ"))
                                      : core::Px{};
            if (waiting_like(st) || st == "armed") {
                tp["distance_pct"] = (!v.no_live_quote && fetched && targ.is_positive()) ? pct_diff(targ, *fetched) : Json();
            }
            const bool planned = tp["planned_shares"].get<std::int64_t>() > 0;
            if ((st == "staged" || st == "submitted" || st == "cancel_pending" || st == "unknown") && planned) ++staged_orders;
            else if ((st == "waiting" || st == "armed") && planned && !paused) ++monitored;
        }
        d["current_price"] = qpx ? pxj(*qpx) : Json();
        d["change_pct"] = qpx ? rj(v.shown->change_pct) : Json();
        d["drawdown_from_high_pct"] = qpx ? rj(v.shown->drawdown_pct) : Json();
        d["quote_unavailable"] = live == nullptr || v.no_live_quote;
        d["is_simulated_override"] = qpx ? v.shown->is_override : false;
        d["market_value_usd"] = money(mv);
        d["unrealized_pnl_usd"] = money(unrealized);
        d["unrealized_pnl_pct"] = cost_val.is_positive() && live != nullptr ? pct_of2(unrealized, cost_val) : Json(0.0);
        bots.push_back(std::move(d));
    }
    Json manual = Json::array();
    Money non_core_manual;
    for (const auto& m : snap.manual_positions.valid) {
        const Money cost_val = round2(core::notional(m.avg_cost, m.shares));
        if (m.shares.is_positive()) ++positions;
        Valued v;
        if (live != nullptr) {
            v = value_holding(*live, m.symbol, m.shares, cost_val, cost_fallback, stale, as_of);
        } else {
            v.mv = m.shares.is_positive() ? cost_val : Money{};
            v.no_live_quote = true;
            if (m.shares.is_positive()) cost_fallback = true;
        }
        const Money unrealized = m.shares.is_positive() && live != nullptr ? round2(v.mv - cost_val) : Money{};
        manual_mv += v.mv;
        unrealized_total += unrealized;
        if (m.symbol == "TSLA" || m.symbol == "SPCX") core_mv += v.mv;
        else non_core_manual += v.mv;
        const bool shown = live != nullptr && !v.no_live_quote && v.shown.has_value();
        Json d = storage::codec::encode_manual_position(m);
        d["current_price"] = shown ? pxj(v.shown->price) : Json();
        d["change_pct"] = shown ? rj(v.shown->change_pct) : Json();
        d["quote_unavailable"] = !shown;
        d["market_value_usd"] = money(v.mv);
        d["unrealized_pnl_usd"] = money(unrealized);
        d["unrealized_pnl_pct"] = cost_val.is_positive() && live != nullptr ? pct_of2(unrealized, cost_val) : Json(0.0);
        manual.push_back(std::move(d));
    }
    Json etfs = Json::array();
    for (const auto& e : snap.custom_etfs.valid) {
        Json d;
        if (live != nullptr) {
            const auto it = live->etf_items.find(e.id);
            d = it != live->etf_items.end() ? it->second : enrich_custom_etf(ledger, e);
        } else {
            d = enrich_custom_etf(ledger, e);
        }
        const auto field = [&d](const char* k) {
            return d.contains(k) && d[k].is_number() ? Money::from_raw(storage::codec::number_to_raw(d[k], Money::kDecimals, {}, k)) : Money{};
        };
        etf_mv += field("market_value_usd");
        unrealized_total += field("unrealized_pnl_usd");
        realized += field("realized_pnl_usd");
        cost_fallback = cost_fallback || d.value("valuation_uses_cost_fallback", false);
        stale = stale || d.value("valuation_stale", false);
        if (d.contains("valuation_as_of") && d["valuation_as_of"].is_string()) {
            const std::string ts(core::text::py_strip(d["valuation_as_of"].get<std::string>()));
            if (!ts.empty() && (!as_of || ts < *as_of)) as_of = ts;
        }
        for (const auto& c : e.constituents) positions += c.shares.is_positive() ? 1 : 0;
        etfs.push_back(std::move(d));
    }
    const auto& p = snap.pools;
    const Money invested = round2(wide_mv + core_mv + non_core_manual + etf_mv);
    const Money net = round2(p.emergency_cash_usd + p.broker_cash_usd + p.sgov_parked_usd + p.skimmed_cash_pool_usd + invested);
    Money staged_reserved;
    if (live != nullptr) {
        staged_reserved = live->staged_buy_reserved;
    } else {
        // M2 offline approximation of _get_buy_reservations: remaining BUY notional without fees.
        for (const auto& o : ledger.list_reserved_orders_safe().valid) {
            if (o.action != core::Action::Buy) continue;
            const auto rem = o.quantity.count() - o.filled_quantity.count();
            if (rem > 0) staged_reserved += core::notional(o.limit_price, core::Shares::of(rem));
        }
        staged_reserved = round2(staged_reserved);
    }
    const Money free_cash = (live != nullptr && live->reservation_degraded)
                                ? Money{}
                                : round2(core::max_of(p.broker_cash_usd - staged_reserved, Money{}));
    std::int64_t queued = 0, resting = 0;
    Json comp_rows = Json::array();
    for (const auto& c : comps) {
        queued += c.status == core::CompStatus::Queued ? 1 : 0;
        resting += c.status == core::CompStatus::RestingLimit ? 1 : 0;
        comp_rows.push_back(storage::codec::encode_comp(c));
    }
    const std::string ym = core::format_iso_utc(now_utc_ms).substr(0, 7);
    const Money volume = ledger.monthly_traded_volume(ym);
    const Money cap = core::max_of(s.monthly_fee_cap_usd, Money::from_units(1));

    static const market::TwseCalendar kCal;
    Json out = Json::object();
    Json account = Json::object();
    account["account_id"] = std::string(core::to_string(aid));
    account["label"] = label;
    account["broker_type"] = std::string(core::to_string(aid));
    account["market"] = std::string(core::to_string(core::market_of(aid)));
    account["currency"] = std::string(currency_of(aid));
    account["is_live"] = is_live_account(aid);
    account["is_paper"] = is_paper_account(aid);
    account["is_simulation"] = storage::codec::is_simulation_account(aid);
    account["db_file"] = storage::utf8_path(store.ledger_path(aid).filename());
    out["account"] = std::move(account);
    out["broker"] = live != nullptr && !live->broker.empty() ? live->broker : broker_status(aid, label);
    out["market_session"] = session_json(live != nullptr && live->has_session
                                             ? live->session
                                             : market::market_session(core::market_of(aid), now_utc_ms, kCal,
                                                                      static_cast<int>(s.open_buffer_minutes)));
    Json recon = reconciliation(aid, open_orders.size(), needs_review.size(), snap);
    if (live != nullptr && live->reconciliation.is_object()) {
        Json r = live->reconciliation;
        for (const char* k : {"open_orders_count", "needs_review_count", "corrupt_bots_count", "corrupt_manual_positions_count",
                              "corrupt_custom_etfs_count", "corrupt_manual_positions_warning", "corrupt_custom_etfs_warning"}) {
            if (recon.contains(k)) r[k] = recon[k];
        }
        if (r.contains("cash") && r["cash"].is_object() && r["cash"].contains("local_reserved_buy_usd")) {
            r["cash"]["local_reserved_buy_usd"] = money2(staged_reserved);
        }
        recon = std::move(r);
    }
    if (recon.value("status", "") == "matched" && !recon.value("positions_verified", false)) {
        recon["status"] = "unverified";
        recon["positions_verified"] = false;
        recon["message"] = "券商庫存尚未確認，請重新同步。";
    }
    out["reconciliation"] = std::move(recon);
    Json guard = Json::object();
    guard["strict_live_balance_check"] = s.strict_live_balance_check;
    guard["block_buy_on_cash_mismatch"] = s.block_buy_on_cash_mismatch;
    guard["buy_cash_buffer_pct"] = storage::codec::raw_to_double(s.buy_cash_buffer_pct.raw(), core::Ratio::kDecimals);
    guard["supports_live_balance_check"] = live != nullptr && live->supports_live_balance_check;
    guard["local_free_cash_usd"] = money(free_cash);
    guard["broker_available_cash_usd"] = live != nullptr && live->broker_available ? money(round2(*live->broker_available)) : Json();
    guard["effective_free_cash_usd"] = money(live != nullptr && live->effective_free ? *live->effective_free : free_cash);
    guard["cash_block_active"] = live != nullptr && live->cash_block_active;
    guard["cash_block_reason"] = live != nullptr ? live->cash_block_reason : std::string();
    Json notices = Json::array();
    if (live != nullptr) {
        for (const auto& n : live->cash_insufficient_orders) {
            notices.push_back({{"symbol", n.symbol}, {"required_net_usd", money(n.required_net)}, {"reason", n.reason}});
        }
    }
    guard["cash_insufficient_orders"] = std::move(notices);
    out["anti_default_guard"] = std::move(guard);
    out["settings"] = masked_settings(s, latched);
    out["pools"] = storage::codec::encode_pools(p);
    Json sum = Json::object();
    sum["market"] = std::string(core::to_string(core::market_of(aid)));
    sum["currency"] = std::string(currency_of(aid));
    sum["usd_twd_rate"] = live != nullptr ? pxj(live->usd_twd_rate) : Json(32.5);
    sum["total_net_worth_usd"] = money(net);
    sum["total_holdings_value_usd"] = money(invested);
    sum["bot_holdings_value_usd"] = money2(bot_holdings);
    sum["wide_grid_market_value_usd"] = money2(wide_mv);
    sum["core_stock_market_value_usd"] = money2(core_mv);
    sum["manual_positions_market_value_usd"] = money2(manual_mv);
    sum["custom_etfs_market_value_usd"] = money2(etf_mv);
    sum["custom_etfs_count"] = etfs.size();
    sum["available_broker_cash_usd"] = money2(p.broker_cash_usd);
    sum["staged_buy_reserved_usd"] = money2(staged_reserved);
    sum["free_unencumbered_cash_usd"] = money(free_cash);
    sum["staged_orders_count"] = staged_orders;
    sum["open_orders_count"] = open_orders.size();
    sum["needs_review_count"] = needs_review.size();
    sum["software_monitored_orders_count"] = monitored;
    sum["total_cash_all_usd"] = money2(p.broker_cash_usd + p.emergency_cash_usd + p.skimmed_cash_pool_usd);
    sum["total_unrealized_pnl_usd"] = money2(unrealized_total);
    sum["total_realized_pnl_usd"] = money2(realized);
    sum["manual_realized_pnl_usd"] = money(ledger.total_manual_realized_pnl());
    sum["total_skimmed_profit_usd"] = money2(p.skimmed_cash_pool_usd);
    sum["monthly_traded_volume_usd"] = money(volume);
    sum["monthly_fee_cap_usd"] = money(s.monthly_fee_cap_usd);
    sum["monthly_quota_pct"] = money(core::round_to(
        Money::from_raw(core::mul_div_or_throw(volume.raw(), 100 * Money::kScale, cap.raw(), Round::HalfEven)), 1, Round::HalfEven));
    sum["active_bots_count"] = active_bots;
    sum["pending_signals_count"] = 0;
    sum["queued_compensation_count"] = queued;
    sum["resting_compensation_count"] = resting;
    sum["valuation_uses_cost_fallback"] = cost_fallback;
    sum["valuation_stale"] = stale;
    sum["valuation_as_of"] = as_of ? Json(*as_of) : Json();
    sum["balance_unconfirmed"] = storage::codec::is_pools_unconfirmed(p, storage::codec::is_simulation_account(aid));
    sum["valuation_incomplete"] = !snap.bots.corrupt.empty() || !snap.manual_positions.corrupt.empty() || !snap.custom_etfs.corrupt.empty();
    out["summary"] = std::move(sum);
    out["bots"] = std::move(bots);
    out["custom_etfs"] = std::move(etfs);
    out["manual_positions"] = std::move(manual);
    out["pending_signals"] = Json::array();
    out["compensation_queue"] = std::move(comp_rows);
    out["velocity_guards"] = Json::object();
    out["price_overrides"] = live != nullptr ? live->price_overrides : Json::object();
    (void)positions;
    if (live == nullptr) {
        // main.py attaches the real-only global summary (all live accounts); the live server overwrites it.
        std::vector<Json> live_rows;
        std::vector<BrokerType> ids(storage::kAccountIds.begin(), storage::kAccountIds.end());
        const BrokerType active = store.active_account();
        for (const auto id : ids) {
            if (is_live_account(id)) live_rows.push_back(account_summary(store, id, active, now_iso));
        }
        out["global_live_summary"] = global_live_summary(live_rows, ids);
        if (is_live_account(aid) && out.contains("pools") && out["pools"].is_object()) {
            const Json& gls = out["global_live_summary"];
            if (gls.is_object() && !gls.value("degraded", false) && gls.contains("total_net_worth_usd") &&
                gls["total_net_worth_usd"].is_number()) {
                const bool tw = core::market_of(aid) == core::Market::TW;
                const Json& v = (tw && gls.contains("total_net_worth_twd") && gls["total_net_worth_twd"].is_number())
                                    ? gls["total_net_worth_twd"]
                                    : gls["total_net_worth_usd"];
                out["pools"]["total_capital_usd"] = v;
            }
        }
    }
    return out;
}

}  // namespace gt::api::dto
