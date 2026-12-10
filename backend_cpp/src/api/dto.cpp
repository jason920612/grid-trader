// GridTrader route C - read-only API bodies, part 1: accounts, global live summary, custom ETFs, watchlist,
// ledger CSV, health (see dto.hpp).
#include "api/dto.hpp"

#include "core/text.hpp"
#include "storage/codec_common.hpp"
#include "storage/codec_etf.hpp"
#include "storage/codec_settings.hpp"
#include "storage/kill_marker.hpp"

#include <algorithm>
#include <set>

namespace gt::api::dto {
using core::BrokerType;
using core::Money;
using core::Px;
using core::Round;
using storage::codec::raw_to_double;

namespace {

Money abs_m(Money m) { return m.is_negative() ? -m : m; }

Money cost_value(core::Shares shares, Px avg) { return round2(core::notional(avg, shares)); }

}  // namespace

std::string_view default_account_label(BrokerType aid) noexcept {
    switch (aid) {
        case BrokerType::Paper: return "美股紙上模擬";
        case BrokerType::ShioajiSim: return "永豐美股模擬";
        case BrokerType::ShioajiLive: return "永豐美股實盤";
        case BrokerType::Ibkr: return "IBKR";
        case BrokerType::PaperTw: return "台股紙上模擬";
        case BrokerType::ShioajiTwSim: return "永豐台股模擬";
        case BrokerType::ShioajiTwLive: return "永豐台股實盤";
    }
    return "";
}

bool is_paper_account(BrokerType aid) noexcept { return core::is_paper(aid); }
bool is_live_account(BrokerType aid) noexcept { return aid == BrokerType::ShioajiLive || aid == BrokerType::ShioajiTwLive; }
std::string_view currency_of(BrokerType aid) noexcept { return core::market_of(aid) == core::Market::TW ? "TWD" : "USD"; }

Json money(Money m) { return Json(raw_to_double(m.raw(), Money::kDecimals)); }
Money round2(Money m) { return core::round_to(m, 2, Round::HalfEven); }
Json money2(Money m) { return money(round2(m)); }

Money to_usd(Money native, BrokerType aid, std::int64_t fx_raw) {
    if (core::market_of(aid) != core::Market::TW) return native;
    const std::int64_t fx = fx_raw > 0 ? fx_raw : kDefaultUsdTwdRateRaw;
    return Money::from_raw(core::mul_div_or_throw(native.raw(), core::Ratio::kScale, fx, Round::HalfEven));
}

// ------------------------------------------------------------------------------------------- account summary
namespace {

Json fallback_summary(storage::DataStore& store, BrokerType aid, BrokerType active, const std::string& err) {
    std::optional<bool> persisted;
    try {
        persisted = store.ledger(aid).kill_switch_flag();
    } catch (const std::exception&) {
        persisted.reset();
    }
    const bool latched = storage::kill_marker_present(store.data_dir(), aid);
    const bool kill_on = persisted ? (*persisted || latched) : latched;
    const bool mem_only = persisted ? (latched && !*persisted) : latched;
    const std::string state = mem_only ? "on_memory_only" : (persisted ? (kill_on ? "on" : "off") : "unknown");
    Json a = Json::object();
    a["account_id"] = std::string(core::to_string(aid));
    a["label"] = std::string(default_account_label(aid));
    a["default_label"] = std::string(default_account_label(aid));
    a["broker_type"] = std::string(core::to_string(aid));
    a["market"] = std::string(core::to_string(core::market_of(aid)));
    a["currency"] = std::string(currency_of(aid));
    a["is_active"] = aid == active;
    a["is_live"] = is_live_account(aid);
    a["is_paper"] = is_paper_account(aid);
    a["is_simulation"] = storage::codec::is_simulation_account(aid);
    a["is_monitored_in_background"] = aid != active && !is_paper_account(aid);
    a["kill_switch"] = kill_on;
    a["kill_switch_in_memory_only"] = mem_only;
    a["kill_switch_state"] = state;
    a["kill_switch_unknown"] = !persisted && !latched;
    a["has_credentials"] = false;
    a["connected"] = false;
    a["broker_healthy"] = false;
    a["broker_account_id"] = "";
    a["broker_message"] = "帳本讀取異常：" + err;
    a["subscribed_count"] = 0;
    a["subscription_limit"] = 150;
    for (const char* k : {"usage_bytes", "usage_limit_bytes", "usage_remaining_bytes"}) a[k] = nullptr;
    for (const char* k : {"broker_cash_native", "emergency_cash_native", "skimmed_cash_pool_native", "sgov_parked_native"}) a[k] = 0.0;
    a["holdings_value_native"] = nullptr;
    a["net_worth_native"] = nullptr;
    for (const char* k : {"broker_cash_usd", "emergency_cash_usd", "skimmed_cash_pool_usd", "sgov_parked_usd"}) a[k] = 0.0;
    a["holdings_value_usd"] = nullptr;
    a["net_worth_usd"] = nullptr;
    a["valuation_uses_cost_fallback"] = false;
    a["valuation_stale"] = false;
    a["valuation_as_of"] = nullptr;
    a["balance_unconfirmed"] = false;
    a["corrupt_etfs_count"] = 0;
    a["valuation_incomplete"] = true;
    for (const char* k : {"bots_count", "active_bots_count", "custom_etfs_count", "positions_count", "open_orders_count",
                          "needs_review_count", "pending_signals_count", "queued_compensation_count"}) {
        a[k] = 0;
    }
    a["reconciliation_status"] = "error";
    a["db_file"] = storage::utf8_path(store.ledger_path(aid).filename());
    a["summary_error"] = err;
    return a;
}

}  // namespace

Json account_summary(storage::DataStore& store, BrokerType aid, BrokerType active, const std::string& now_iso,
                     std::int64_t fx_raw) {
    try {
        storage::LedgerDb& ledger = store.ledger(aid);
        const storage::AppSettings s = store.settings_for(aid);
        const storage::PortfolioSnapshot snap = ledger.portfolio_snapshot(now_iso);
        if (!snap.bots.corrupt.empty() || !snap.manual_positions.corrupt.empty()) {  // fail_on_corrupt_bot_or_manual
            const auto& c = !snap.bots.corrupt.empty() ? snap.bots.corrupt.front() : snap.manual_positions.corrupt.front();
            return fallback_summary(store, aid, active, "Corrupt row in " + c.table + " id=" + c.id + ": " + c.error);
        }
        const auto open_orders = ledger.list_open_orders();
        const auto needs_review = ledger.list_needs_review_orders();
        std::int64_t queued = 0;
        for (const auto& c : ledger.list_compensation_orders_safe().valid) {
            queued += (c.status == core::CompStatus::Queued || c.status == core::CompStatus::RestingLimit) ? 1 : 0;
        }
        std::int64_t active_bots = 0;
        std::int64_t positions = 0;
        Money holdings;
        bool cost_fallback = false;
        const auto value_at_cost = [&](core::Shares shares, Px avg, Money tcb) {
            if (!shares.is_positive()) return;
            cost_fallback = true;
            if (tcb.is_positive()) holdings += round2(tcb);
            else if (avg.is_positive()) holdings += cost_value(shares, avg);
        };
        for (const auto& b : snap.bots.valid) {
            if (!b.is_paused && b.status != core::BotStatus::Paused) ++active_bots;
            if (b.total_shares.is_positive()) ++positions;
            if (b.custom_etf_id) {
                for (const auto& c : b.etf_constituents) value_at_cost(c.shares, c.avg_cost, c.total_cost_basis);
            } else if (b.total_shares.is_positive()) {
                value_at_cost(b.total_shares, b.avg_cost, Money{});
            }
        }
        for (const auto& m : snap.manual_positions.valid) {
            if (m.shares.is_positive()) {
                ++positions;
                value_at_cost(m.shares, m.avg_cost, Money{});
            }
        }
        for (const auto& e : snap.custom_etfs.valid) {
            for (const auto& c : e.constituents) {
                if (c.shares.is_positive()) ++positions;
                value_at_cost(c.shares, c.avg_cost, c.total_cost_basis);
            }
        }
        holdings = round2(holdings);
        const auto& p = snap.pools;
        const Money net = round2(p.emergency_cash_usd + p.broker_cash_usd + p.sgov_parked_usd + p.skimmed_cash_pool_usd + holdings);
        const bool has_creds = is_paper_account(aid) ||
                               (storage::codec::is_shioaji_account(aid) && !core::text::py_strip(s.shioaji_api_key).empty() &&
                                !core::text::py_strip(s.shioaji_secret_key).empty());
        const std::string label(core::text::py_strip(s.account_label));
        const bool latched = storage::kill_marker_present(store.data_dir(), aid);
        const bool kill_on = s.kill_switch || latched;
        const bool mem_only = latched && !s.kill_switch;
        Json a = Json::object();
        a["account_id"] = std::string(core::to_string(aid));
        a["label"] = label.empty() ? std::string(default_account_label(aid)) : label;
        a["default_label"] = std::string(default_account_label(aid));
        a["broker_type"] = std::string(core::to_string(aid));
        a["market"] = std::string(core::to_string(core::market_of(aid)));
        a["currency"] = std::string(currency_of(aid));
        a["is_active"] = aid == active;
        a["is_live"] = is_live_account(aid);
        a["is_paper"] = is_paper_account(aid);
        a["is_simulation"] = storage::codec::is_simulation_account(aid);
        a["is_monitored_in_background"] = false;  // M2 runs no monitor loop
        a["kill_switch"] = kill_on;
        a["kill_switch_in_memory_only"] = mem_only;
        a["kill_switch_state"] = mem_only ? "on_memory_only" : (kill_on ? "on" : "off");
        a["kill_switch_unknown"] = false;
        a["has_credentials"] = has_creds;
        a["connected"] = false;
        a["broker_healthy"] = false;
        a["broker_account_id"] = "";
        a["broker_message"] = "";
        a["subscribed_count"] = 0;
        a["subscription_limit"] = 150;
        for (const char* k : {"usage_bytes", "usage_limit_bytes", "usage_remaining_bytes"}) a[k] = nullptr;
        a["broker_cash_native"] = money2(p.broker_cash_usd);
        a["emergency_cash_native"] = money2(p.emergency_cash_usd);
        a["skimmed_cash_pool_native"] = money2(p.skimmed_cash_pool_usd);
        a["sgov_parked_native"] = money2(p.sgov_parked_usd);
        a["holdings_value_native"] = money(holdings);
        a["net_worth_native"] = money(net);
        a["broker_cash_usd"] = money2(to_usd(p.broker_cash_usd, aid, fx_raw));
        a["emergency_cash_usd"] = money2(to_usd(p.emergency_cash_usd, aid, fx_raw));
        a["skimmed_cash_pool_usd"] = money2(to_usd(p.skimmed_cash_pool_usd, aid, fx_raw));
        a["sgov_parked_usd"] = money2(to_usd(p.sgov_parked_usd, aid, fx_raw));
        a["holdings_value_usd"] = money2(to_usd(holdings, aid, fx_raw));
        a["net_worth_usd"] = money2(to_usd(net, aid, fx_raw));
        a["valuation_uses_cost_fallback"] = cost_fallback;
        a["valuation_stale"] = false;
        a["valuation_as_of"] = nullptr;
        a["balance_unconfirmed"] = storage::codec::is_pools_unconfirmed(p, storage::codec::is_simulation_account(aid));
        a["corrupt_etfs_count"] = snap.custom_etfs.corrupt.size();
        a["valuation_incomplete"] = !snap.custom_etfs.corrupt.empty();
        a["bots_count"] = snap.bots.valid.size();
        a["active_bots_count"] = active_bots;
        a["custom_etfs_count"] = snap.custom_etfs.valid.size();
        a["positions_count"] = positions;
        a["open_orders_count"] = open_orders.size();
        a["needs_review_count"] = needs_review.size();
        a["pending_signals_count"] = 0;
        a["queued_compensation_count"] = queued;
        a["reconciliation_status"] = is_paper_account(aid) ? "paper_simulated" : "unavailable";
        a["db_file"] = storage::utf8_path(store.ledger_path(aid).filename());
        return a;
    } catch (const std::exception& e) {
        return fallback_summary(store, aid, active, e.what());
    }
}

// --------------------------------------------------------------------------------------- global live summary
namespace {

Money field_raw(const Json& a, const std::string& key) {
    const auto it = a.find(key);
    if (it == a.end() || it->is_null()) return Money{};
    return Money::from_raw(storage::codec::number_to_raw(*it, Money::kDecimals, {}, key));
}

std::pair<Money, Money> native_usd(const Json& a, const std::string& field, std::int64_t fx_raw) {
    const std::int64_t fx = fx_raw > 0 ? fx_raw : kDefaultUsdTwdRateRaw;
    const Money usd = field_raw(a, field + "_usd");
    const auto it = a.find(field + "_native");
    const bool has_native = it != a.end() && !it->is_null();
    if (a.value("currency", std::string("USD")) == "TWD") {
        const Money native = has_native ? field_raw(a, field + "_native")
                                        : Money::from_raw(core::mul_div_or_throw(usd.raw(), fx, core::Ratio::kScale, Round::HalfEven));
        return {native, Money::from_raw(core::mul_div_or_throw(native.raw(), core::Ratio::kScale, fx, Round::HalfEven))};
    }
    return {has_native ? field_raw(a, field + "_native") : usd, usd};
}

std::string error_of(const Json& a) {
    const auto it = a.find("summary_error");
    if (it != a.end() && it->is_string() && !it->get_ref<const std::string&>().empty()) return it->get<std::string>();
    const auto nw = a.find("net_worth_usd");
    return (nw == a.end() || nw->is_null()) ? "實盤帳本淨值無法讀取" : "";
}

Json breakdown(const std::vector<Json>& live, std::optional<Money> total_nw_usd, std::int64_t fx_raw) {
    Json rows = Json::array();
    const std::int64_t fx = fx_raw > 0 ? fx_raw : kDefaultUsdTwdRateRaw;
    for (const auto& a : live) {
        const std::string ccy = a.value("currency", std::string("USD"));
        const std::string err = error_of(a);
        Json r = Json::object();
        r["account_id"] = a["account_id"];
        r["label"] = a.value("label", a["account_id"].get<std::string>());
        r["market"] = a.value("market", std::string(ccy == "TWD" ? "TW" : "US"));
        r["currency"] = ccy;
        for (const char* k : {"connected", "has_credentials", "balance_unconfirmed", "valuation_uses_cost_fallback",
                              "valuation_stale", "valuation_incomplete", "kill_switch", "kill_switch_unknown"}) {
            r[k] = a.value(k, false);
        }
        r["summary_error"] = err.empty() ? Json(nullptr) : Json(err);
        r["net_worth_twd"] = nullptr;
        r["share_pct"] = nullptr;
        for (const std::string f : {"net_worth", "holdings_value", "broker_cash", "emergency_cash", "skimmed_cash_pool", "sgov_parked"}) {
            if (!err.empty()) {
                r[f + "_native"] = nullptr;
                r[f + "_usd"] = nullptr;
                continue;
            }
            const auto [native, usd] = native_usd(a, f, fx);
            r[f + "_native"] = money2(native);
            r[f + "_usd"] = money2(usd);
            if (f == "net_worth") {
                r["net_worth_twd"] =
                    money2(ccy == "TWD" ? native : Money::from_raw(core::mul_div_or_throw(usd.raw(), fx, core::Ratio::kScale, Round::HalfEven)));
                if (total_nw_usd && total_nw_usd->is_positive()) {
                    const Money share = Money::from_raw(core::mul_div_or_throw(usd.raw(), 100 * Money::kScale, total_nw_usd->raw(), Round::HalfEven));
                    r["share_pct"] = money(core::round_to(share, 1, Round::HalfEven));
                }
            }
        }
        for (const char* k : {"positions_count", "active_bots_count", "open_orders_count"}) {
            r[k] = err.empty() ? Json(a.value(k, std::int64_t{0})) : Json(nullptr);
        }
        rows.push_back(std::move(r));
    }
    return rows;
}

}  // namespace

Json global_live_summary(const std::vector<Json>& accounts, const std::vector<BrokerType>& all_ids, std::int64_t fx_raw) {
    const std::int64_t fx = fx_raw > 0 ? fx_raw : kDefaultUsdTwdRateRaw;
    std::vector<Json> live;
    Json included = Json::array();
    for (const auto& a : accounts) {
        if (a.value("is_live", false)) {
            live.push_back(a);
            included.push_back(a["account_id"]);
        }
    }
    Json sim = Json::array();
    Json non_live = Json::array();
    for (const auto id : all_ids) {
        if (storage::codec::is_simulation_account(id)) sim.push_back(std::string(core::to_string(id)));
        else if (!is_live_account(id)) non_live.push_back(std::string(core::to_string(id)));
    }
    Json g = Json::object();
    std::vector<std::string> reasons;
    for (const auto& a : live) {
        const std::string err = error_of(a);
        if (!err.empty()) reasons.push_back(a.value("label", a["account_id"].get<std::string>()) + "：" + err);
    }
    const auto put_common = [&](Json& out) {
        out["usd_twd_rate"] = raw_to_double(core::round_to(core::Ratio::from_raw(fx), 4, Round::HalfEven).raw(), core::Ratio::kDecimals);
        out["accounts_count"] = live.size();
        out["included_account_ids"] = included;
        out["excluded_simulation_account_ids"] = sim;
        out["excluded_non_live_account_ids"] = non_live;
    };
    if (!reasons.empty()) {
        for (const char* k : {"total_net_worth_usd", "total_net_worth_twd", "us_live_net_worth_usd", "tw_live_net_worth_twd",
                              "total_holdings_value_usd", "broker_cash_usd", "emergency_cash_usd", "skimmed_cash_pool_usd",
                              "sgov_parked_usd"}) {
            g[k] = nullptr;
        }
        put_common(g);
        g["valuation_uses_cost_fallback"] = false;
        g["valuation_stale"] = false;
        g["valuation_as_of"] = nullptr;
        g["balance_unconfirmed"] = false;
        g["degraded"] = true;
        std::string joined;
        for (const auto& r : reasons) joined += (joined.empty() ? "" : "；") + r;
        g["degraded_reason"] = joined;
        g["live_accounts"] = breakdown(live, std::nullopt, fx);
        return g;
    }
    Money us, tw, mv, broker, emerg, skim, sgov;
    std::vector<std::string> incomplete;
    bool all_unconfirmed = !live.empty();
    bool any_nonzero_unconfirmed = false;
    for (const auto& a : live) {
        const auto [nw_native, nw_usd] = native_usd(a, "net_worth", fx);
        if (a.value("currency", std::string("USD")) == "TWD") tw += nw_native;
        else us += nw_usd;
        mv += native_usd(a, "holdings_value", fx).second;
        broker += native_usd(a, "broker_cash", fx).second;
        emerg += native_usd(a, "emergency_cash", fx).second;
        skim += native_usd(a, "skimmed_cash_pool", fx).second;
        sgov += native_usd(a, "sgov_parked", fx).second;
        if (a.value("valuation_incomplete", false)) {
            const std::int64_t c = a.value("corrupt_etfs_count", std::int64_t{0});
            const std::string label = a.value("label", a["account_id"].get<std::string>());
            incomplete.push_back(c > 0 ? label + " 含 " + std::to_string(c) + " 筆自組 ETF 帳本異常未計入"
                                       : label + " 部分持倉資料異常未計入");
        }
        const bool unconfirmed = a.value("balance_unconfirmed", false);
        all_unconfirmed = all_unconfirmed && unconfirmed;
        if (unconfirmed && abs_m(nw_native) > Money::from_raw(100)) any_nonzero_unconfirmed = true;
    }
    us = round2(us);
    tw = round2(tw);
    const Money tw_in_usd = Money::from_raw(core::mul_div_or_throw(tw.raw(), core::Ratio::kScale, fx, Round::HalfEven));
    const Money total = round2(us + tw_in_usd);
    const Money us_in_twd = Money::from_raw(core::mul_div_or_throw(us.raw(), fx, core::Ratio::kScale, Round::HalfEven));
    g["total_net_worth_usd"] = money(total);
    g["total_net_worth_twd"] = money(core::round_to(us_in_twd + tw, 0, Round::HalfEven));
    g["us_live_net_worth_usd"] = money(us);
    g["tw_live_net_worth_twd"] = money(tw);
    g["total_holdings_value_usd"] = money2(mv);
    g["broker_cash_usd"] = money2(broker);
    g["emergency_cash_usd"] = money2(emerg);
    g["skimmed_cash_pool_usd"] = money2(skim);
    g["sgov_parked_usd"] = money2(sgov);
    put_common(g);
    bool any_fallback = false;
    bool any_stale = false;
    for (const auto& a : live) {
        any_fallback = any_fallback || a.value("valuation_uses_cost_fallback", false);
        any_stale = any_stale || a.value("valuation_stale", false);
    }
    g["valuation_uses_cost_fallback"] = any_fallback;
    g["valuation_stale"] = any_stale;
    g["valuation_as_of"] = nullptr;
    g["balance_unconfirmed"] = all_unconfirmed || any_nonzero_unconfirmed;
    g["degraded"] = !incomplete.empty();
    std::string joined;
    for (const auto& r : incomplete) joined += (joined.empty() ? "" : "；") + r;
    g["degraded_reason"] = joined;
    g["live_accounts"] = breakdown(live, incomplete.empty() ? std::optional<Money>(total) : std::nullopt, fx);
    return g;
}

Json accounts_body(storage::DataStore& store, const std::string& now_iso) {
    const BrokerType active = store.active_account();
    std::vector<Json> accounts;
    std::vector<BrokerType> ids(storage::kAccountIds.begin(), storage::kAccountIds.end());
    for (const auto aid : ids) {
        Json a = account_summary(store, aid, active, now_iso);
        a["monitor_status"] = "idle";
        a["monitor_last_error"] = "";
        accounts.push_back(std::move(a));
    }
    Json body = Json::object();
    body["active_account_id"] = std::string(core::to_string(active));
    bool legacy = false;
    try {
        legacy = store.config().legacy_credentials_need_assignment();
    } catch (const std::exception&) {
        legacy = false;
    }
    body["legacy_credentials_need_assignment"] = legacy;
    body["accounts"] = Json(accounts);
    body["global_live_summary"] = global_live_summary(accounts, ids);
    return body;
}

}  // namespace gt::api::dto
