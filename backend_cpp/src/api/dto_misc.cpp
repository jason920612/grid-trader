// GridTrader route C - read-only API bodies, part 2: custom ETF enrichment, watchlist, ledger CSV, health.
#include "api/dto.hpp"

#include "core/text.hpp"
#include "storage/codec_common.hpp"
#include "storage/codec_etf.hpp"
#include "storage/codec_settings.hpp"
#include "storage/config_db.hpp"

#include <set>

namespace gt::api::dto {
using core::BrokerType;
using core::Money;
using core::Px;
using core::Round;

namespace {

Money pct_of(Money a, Money b) {  // round(a / b * 100, 2), b > 0
    if (!b.is_positive()) return Money{};
    return round2(Money::from_raw(core::mul_div_or_throw(a.raw(), 100 * Money::kScale, b.raw(), Round::HalfEven)));
}

Json px_json(Px p) { return Json(storage::codec::raw_to_double(p.raw(), Px::kDecimals)); }


struct CatalogItem {
    const char* symbol;
    const char* name_zh;
    const char* theme;
    const char* category;
    const char* price;
    const char* high;
    const char* low;
    const char* tag;
};

// backend/brokers/paper.py WATCHLIST_CATALOG / TW_WATCHLIST_CATALOG (static metadata + placeholder prices)
constexpr CatalogItem kUsCatalog[] = {
    {"SMH", "VanEck 半導體 ETF", "半導體與 AI 算力", "wide_grid", "449.22", "671.83", "338.06", "第一批優先 · 深跌 -33%"},
    {"GRID", "First Trust 智慧電網 ETF", "AI 電力與智慧電網", "wide_grid", "156.36", "199.99", "144.67", "第一批優先 · 國會電網剛需"},
    {"QQQM", "Invesco 納斯達克 100 ETF", "納斯達克 100 穩健底盤", "wide_grid", "270.85", "314.12", "228.75", "穩健底盤 · 內扣 0.15%"},
    {"ITA", "iShares 美國航太國防 ETF", "國防航太軍工 (NDAA)", "wide_grid", "71.19", "85.53", "65.79", "備選 · 跨黨派國防預算"},
    {"PAVE", "Global X 美國基建 ETF", "美國本土基建", "wide_grid", "52.52", "60.43", "47.71", "備選 · 基建許可改革"},
    {"CIBR", "First Trust 網路安全 ETF", "網路安全 / 國安科技", "wide_grid", "101.2", "110.68", "60.07", "暫緩追高 · 等 $92-$95"},
    {"TSLA", "Tesla 特斯拉", "核心個股 · 馬斯克生態系", "core_stock", "414", "488.5", "248", "核心個股池 (10%) · 分批進場"},
    {"SPCX", "SpaceX 航太科技", "核心個股 · 馬斯克生態系", "core_stock", "138", "172", "104", "核心個股池 (10%) · 合併波動"},
    {"SGOV", "iShares 0-3 月美債 ETF", "待機資金停泊 (需 QI)", "parking", "100.45", "100.75", "100.12", "待機停泊 · 超短債領息"},
};
constexpr CatalogItem kTwCatalog[] = {
    {"2330", "台積電", "AI 先進製程龍頭", "core_stock", "1050", "1160", "780", "權值核心 · 先進製程護城河"},
    {"0050", "元大台灣50", "台灣市值前 50 大 ETF", "wide_grid", "195", "205.5", "152", "台股大盤寬網格核心"},
    {"006208", "富邦台50", "台灣市值前 50 大 ETF", "wide_grid", "112", "118.5", "89", "低內扣 · 台灣 50 追蹤"},
    {"0056", "元大高股息", "台灣高股息現金流 ETF", "wide_grid", "37.5", "42.5", "33.5", "季配息 · 高息寬網格"},
    {"00878", "國泰永續高股息", "ESG 高股息 ETF", "wide_grid", "22.8", "24.5", "20.5", "季配息 · 低波動高息"},
    {"00919", "群益台灣精選高息", "精選高息 ETF", "wide_grid", "23.6", "27", "21.5", "季配息 · 高殖利率精選"},
    {"00713", "元大台灣高息低波", "高息低波動防禦 ETF", "wide_grid", "55.2", "59", "50.5", "防禦寬網格 · 低波動因子"},
    {"2454", "聯發科", "AI 晶片與手機 SoC", "core_stock", "1380", "1550", "1050", "IC 設計龍頭 · 邊緣 AI"},
    {"2317", "鴻海", "AI 伺服器組裝龍頭", "core_stock", "198", "234.5", "145", "GB200/GB300 AI 機櫃主力"},
    {"2382", "廣達", "雲端 AI 伺服器", "core_stock", "292", "345", "230", "CSP 伺服器核心供應商"},
    {"2308", "台達電", "AI 資料中心電源與散熱", "core_stock", "410", "440", "315", "電源管理與液冷雙引擎"},
    {"00679B", "元大美債20年", "長天期美債停泊（免證交稅）", "parking", "29.8", "32.5", "27.5", "債券 ETF · 賣出免徵證交稅"},
};

std::string csv_field(const std::string& f) {
    if (f.find_first_of(",\"\r\n") == std::string::npos) return f;
    std::string out = "\"";
    for (const char c : f) {
        if (c == '"') out += "\"\"";
        else out.push_back(c);
    }
    return out + "\"";
}

// M4-Fix-2 P2-30 (OWASP CSV injection): a FREE-TEXT cell (bot name, symbol, tier label, timestamp) starting with
// = + - @ TAB CR is prefixed with a single quote so a spreadsheet never evaluates it as a formula.  Numeric
// columns are rendered by repr_px / repr_money and are NOT passed through here: a negative amount such as
// "-120.5" stays a number.  Intentional divergence from backend/main.py (plain csv.writer) - only for such
// hostile text; every ordinary row is byte-identical (tools/parity/api_diff.py ledger_csv: 0 diffs).
std::string csv_text(const std::string& f) {
    if (!f.empty() && std::string_view("=+-@\t\r").find(f.front()) != std::string_view::npos) return "'" + f;
    return f;
}

std::string repr_px(Px p) { return storage::codec::python_float_repr(p.raw(), Px::kDecimals); }
std::string repr_money(Money m) { return storage::codec::python_float_repr(m.raw(), Money::kDecimals); }

}  // namespace

Json enrich_custom_etf(storage::LedgerDb& ledger, const storage::CustomEtf& etf) {
    std::vector<storage::OrderRecord> open_orders;
    for (auto& o : ledger.list_reserved_orders()) {
        if (o.bot_id == etf.id && o.leg_type == storage::LegType::CustomEtf) open_orders.push_back(std::move(o));
    }
    std::int64_t active_comps = 0;
    for (const auto& c : ledger.list_compensation_orders_safe().valid) {
        const bool live = c.status == core::CompStatus::Queued || c.status == core::CompStatus::Processing ||
                          c.status == core::CompStatus::RestingLimit;
        if (live && (c.custom_etf_id == etf.id || (c.source == storage::CompSource::CustomEtf && c.bot_id == etf.id))) {
            ++active_comps;
        }
    }
    Money total_mv;
    Money total_cost;
    std::int64_t total_shares = 0;
    bool cost_fallback = false;
    Json rows = Json::array();
    std::vector<Money> mvs;
    for (const auto& c : etf.constituents) {
        const bool held = c.shares.is_positive();
        const Money cost_val = held ? round2(c.total_cost_basis) : Money{};
        Money mv;
        if (held) {
            mv = cost_val.is_positive() ? cost_val : round2(core::notional(c.avg_cost, c.shares));
            cost_fallback = true;
        }
        const Money unrealized = held ? round2(mv - cost_val) : Money{};
        total_mv += mv;
        total_cost += cost_val;
        total_shares += c.shares.count();
        std::int64_t reserved_sell = 0;
        std::int64_t open_for_sym = 0;
        for (const auto& o : open_orders) {
            if (core::text::ascii_upper(o.symbol) != c.symbol) continue;
            ++open_for_sym;
            if (o.action == core::Action::Sell) {
                const auto rem = o.quantity.count() - o.filled_quantity.count();
                reserved_sell += rem > 0 ? rem : 0;
            }
        }
        Json row = storage::codec::encode_constituent(c);
        row["current_price"] = nullptr;
        row["change_pct"] = nullptr;
        row["quote_unavailable"] = true;
        row["is_stale"] = true;
        row["is_simulated_override"] = false;
        row["market_value_usd"] = money(mv);
        row["unrealized_pnl_usd"] = money(unrealized);
        row["unrealized_pnl_pct"] = money(cost_val.is_positive() ? pct_of(unrealized, cost_val) : Money{});
        row["free_sell_shares"] = std::max<std::int64_t>(c.shares.count() - reserved_sell, 0);
        row["open_orders_count"] = open_for_sym;
        rows.push_back(std::move(row));
        mvs.push_back(mv);
    }
    total_mv = round2(total_mv);
    total_cost = round2(total_cost);
    const Money total_unrealized = total_shares > 0 ? round2(total_mv - total_cost) : Money{};
    Money max_drift;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const Money actual = total_mv.is_positive() ? pct_of(mvs[i], total_mv) : Money{};
        const Money target = Money::from_raw(etf.constituents[i].target_weight_pct.raw() / 10'000);
        const Money drift = total_mv.is_positive() ? round2(actual - target) : Money{};
        rows[i]["actual_weight_pct"] = money(actual);
        rows[i]["drift_pct"] = money(drift);
        if (total_mv.is_positive()) max_drift = core::max_of(max_drift, drift.is_negative() ? -drift : drift);
    }
    // No quote at all: the NAV is held at its base; reason text exactly as _enrich_custom_etf's missing-quote branch.
    std::set<std::string> missing;
    std::set<std::string> missing_live;
    for (const auto& c : etf.constituents) {
        missing.insert(c.symbol);
        const auto it = etf.base_prices.find(c.symbol);
        if (it != etf.base_prices.end() && it->second.is_positive()) missing_live.insert(c.symbol);
    }
    const auto join = [](const std::set<std::string>& s) {
        std::string out;
        for (const auto& x : s) out += (out.empty() ? "" : ", ") + x;
        return out;
    };
    std::string reason;
    if (!missing_live.empty()) reason = "成分股 " + join(missing_live) + " 缺乏即時或歷史報價，淨值暫維持上次基準";
    else if (!missing.empty()) reason = "成分股 " + join(missing) + " 尚未建立基準價，待行情完整後將自動補齊基準";
    std::int64_t needs_review = 0;
    for (const auto& o : open_orders) {
        needs_review += (o.status == core::OrderStatus::PendingSubmit || o.status == core::OrderStatus::Unknown ||
                         o.status == core::OrderStatus::NeedsReview) ? 1 : 0;
    }
    Json out = storage::codec::encode_custom_etf(etf);
    out["constituents"] = std::move(rows);
    out["virtual_nav"] = px_json(core::round_to(etf.base_nav, 2, Round::HalfEven));
    out["nav_return_pct"] = 0.0;
    out["nav_verified"] = missing.empty();
    out["nav_unverified_reason"] = reason;
    out["day_change_pct"] = 0.0;
    out["total_shares"] = total_shares;
    out["market_value_usd"] = money(total_mv);
    out["total_market_value_usd"] = money(total_mv);
    out["total_cost_basis_usd"] = money(total_cost);
    out["unrealized_pnl_usd"] = money(total_unrealized);
    out["unrealized_pnl_pct"] = money(total_cost.is_positive() ? pct_of(total_unrealized, total_cost) : Money{});
    out["max_abs_drift_pct"] = money(max_drift);
    out["open_orders_count"] = open_orders.size();
    out["needs_review_count"] = needs_review;
    out["queued_comps_count"] = active_comps;
    out["valuation_uses_cost_fallback"] = cost_fallback;
    out["valuation_stale"] = false;
    out["valuation_as_of"] = nullptr;
    return out;
}

Json custom_etfs(storage::DataStore& store, core::BrokerType aid) {
    storage::LedgerDb& ledger = store.ledger(aid);
    Json out = Json::array();
    for (const auto& e : ledger.list_custom_etfs_safe().valid) out.push_back(enrich_custom_etf(ledger, e));
    return out;
}

Json watchlist(storage::DataStore& store, core::BrokerType aid) {
    const bool tw = core::market_of(aid) == core::Market::TW;
    const char* shared_key = tw ? "shared_watchlist:TW" : "shared_watchlist:US";
    std::set<std::string> removed;
    Json user_added = Json::array();
    if (const auto raw = [&]() -> std::optional<std::string> {
            if (auto s = store.config().get_kv(shared_key)) return s;
            return store.ledger(aid).get_kv("watchlist");
        }()) {
        const Json parsed = Json::parse(*raw, nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object()) {
            if (parsed.contains("removed") && parsed["removed"].is_array()) {
                for (const auto& r : parsed["removed"]) {
                    if (r.is_string()) removed.insert(r.get<std::string>());
                }
            }
            if (parsed.contains("added") && parsed["added"].is_array()) user_added = parsed["added"];
        }
    }
    std::set<std::string> seen;
    Json out = Json::array();
    const auto add_catalog = [&out, &removed, &seen](const CatalogItem& c) {
        if (removed.count(c.symbol) != 0 || !seen.insert(c.symbol).second) return;
        Json i = Json::object();
        i["symbol"] = c.symbol;
        i["name_zh"] = c.name_zh;
        i["theme"] = c.theme;
        i["category"] = c.category;
        i["price"] = px_json(core::parse_px(c.price).value());
        i["change_pct"] = 0.0;
        i["high_52w"] = px_json(core::parse_px(c.high).value());
        i["low_52w"] = px_json(core::parse_px(c.low).value());
        i["drawdown_pct"] = 0.0;
        i["tag"] = c.tag;
        i["is_simulated_override"] = false;
        i["source"] = "unavailable";
        i["is_stale"] = true;
        i["quote_unavailable"] = true;
        i["sparkline"] = Json::array();
        i["is_custom_etf"] = false;
        i["custom_etf_id"] = nullptr;
        i["constituent_count"] = 0;
        out.push_back(std::move(i));
    };
    if (tw) {
        for (const auto& c : kTwCatalog) add_catalog(c);
    } else {
        for (const auto& c : kUsCatalog) add_catalog(c);
    }
    for (const auto& a : user_added) {
        if (!a.is_object() || !a.contains("symbol") || !a["symbol"].is_string()) continue;
        const std::string sym = a["symbol"].get<std::string>();
        if (sym.empty() || removed.count(sym) != 0 || !seen.insert(sym).second) continue;
        const std::string name = a.value("name_zh", std::string());
        const std::string sec = a.value("sector", std::string());
        const std::string note = a.value("note", std::string());
        const std::string cat = a.value("category", std::string("core_stock"));
        const std::string theme = !sec.empty() ? sec : (!note.empty() ? note : std::string("自選標的"));
        Json i = Json::object();
        i["symbol"] = sym;
        i["name_zh"] = name.empty() ? sym : name;
        i["theme"] = theme;
        i["category"] = (cat == "wide_grid" || cat == "parking") ? cat : std::string("core_stock");
        i["price"] = 0.0;
        i["change_pct"] = 0.0;
        i["high_52w"] = 0.0;
        i["low_52w"] = 0.0;
        i["drawdown_pct"] = 0.0;
        i["tag"] = !sec.empty() ? ("自選 · " + sec) : std::string("自選股");
        i["is_simulated_override"] = false;
        i["source"] = "unavailable";
        i["is_stale"] = true;
        i["quote_unavailable"] = true;
        i["sparkline"] = Json::array();
        i["is_custom_etf"] = false;
        i["custom_etf_id"] = nullptr;
        i["constituent_count"] = 0;
        out.push_back(std::move(i));
    }
    for (const auto& etf : store.ledger(aid).list_custom_etfs_safe().valid) {
        const std::string n = std::to_string(etf.constituents.size());
        Json i = Json::object();
        i["symbol"] = etf.ticker;
        i["name_zh"] = etf.name;
        i["theme"] = (etf.theme_label.empty() ? std::string("自訂主題") : etf.theme_label) + " · " + n + " 檔成分股";
        i["category"] = "custom_etf";
        i["price"] = px_json(core::round_to(etf.base_nav, 2, Round::HalfEven));
        i["change_pct"] = 0.0;
        i["high_52w"] = 0.0;
        i["low_52w"] = 0.0;
        i["drawdown_pct"] = 0.0;
        i["tag"] = "自組ETF · " + n + "檔";
        i["is_simulated_override"] = false;
        i["source"] = "snapshot";
        i["is_stale"] = true;
        i["quote_unavailable"] = true;
        i["sparkline"] = Json::array();
        i["is_custom_etf"] = true;
        i["custom_etf_id"] = etf.id;
        i["constituent_count"] = etf.constituents.size();
        out.push_back(std::move(i));
    }
    return out;
}

std::string ledger_csv(const std::vector<storage::CashflowEntry>& entries, core::BrokerType aid) {
    const std::string ccy(currency_of(aid));
    std::vector<std::string> head = {"時間 (UTC)", "機器人", "標的", "輪次", "停利階層", "賣出股數", "持倉均價", "賣出價",
                                     "總成交額(" + ccy + ")", "手續費與稅(" + ccy + ")", "已實現淨利(" + ccy + ")",
                                     "歸回網格本金(" + ccy + ")", "抽離現金池利潤(" + ccy + ")", "滾存複利(" + ccy + ")"};
    std::string out = "\xEF\xBB\xBF";  // "﻿"
    const auto row = [&out](const std::vector<std::string>& cells) {
        for (std::size_t i = 0; i < cells.size(); ++i) out += (i == 0 ? "" : ",") + csv_field(cells[i]);
        out += "\r\n";
    };
    row(head);
    for (const auto& e : entries) {
        row({csv_text(e.created_at), csv_text(e.bot_name), csv_text(e.symbol), std::to_string(e.cycle_count), csv_text(e.tier_label),
             std::to_string(e.shares_sold.count()), repr_px(e.avg_cost), repr_px(e.sell_price),
             repr_money(e.gross_proceeds_usd), repr_money(e.fee_usd), repr_money(e.realized_profit_usd),
             repr_money(e.principal_returned_usd), repr_money(e.profit_skimmed_usd), repr_money(e.profit_compounded_usd)});
    }
    return out;
}

Json health(storage::DataStore& store) {
    bool has_pin = false;
    core::BrokerType active = core::BrokerType::Paper;
    try {
        const auto s = store.pin_auth_settings();
        has_pin = !core::text::py_strip(s.access_pin_hash).empty() || !core::text::py_strip(s.access_pin).empty();
        active = store.active_account();
    } catch (const storage::ConfigCorruptError&) {
        has_pin = true;  // M2 red-team P2-7: fail closed - never advertise "no PIN" for an unreadable settings row
    } catch (const std::exception&) {
        has_pin = false;  // Python falls back to AppSettings() defaults
    }
    Json tasks = Json::object();
    for (const auto aid : storage::kAccountIds) {
        Json t = Json::object();
        t["alive"] = false;
        t["monitored"] = false;
        t["status"] = "idle";
        t["last_tick_age_sec"] = nullptr;
        t["last_success_age_sec"] = nullptr;
        tasks[std::string(core::to_string(aid))] = std::move(t);
    }
    Json h = Json::object();
    h["status"] = "ok";
    h["app"] = "GridTrader";
    h["has_pin"] = has_pin;
    h["broker_type"] = std::string(core::to_string(active));
    h["active_account_id"] = std::string(core::to_string(active));
    h["monitor_healthy"] = true;
    h["telegram_worker_alive"] = false;
    h["watchdog_alive"] = false;
    h["hung_steps"] = Json::array();
    h["monitor_tasks"] = std::move(tasks);
    return h;
}

}  // namespace gt::api::dto
