// GridTrader route C - M4-B / Phase 2 shared per-market watchlist (see watchlist.hpp).
#include "engine/watchlist.hpp"

#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/order_guards.hpp"

#include <algorithm>
#include <array>
#include <set>

namespace gt::engine {
namespace {

struct CatalogRow {
    const char* symbol;
    const char* name_zh;
    const char* sector;
    const char* category;
};

// backend/brokers/paper.py WATCHLIST_CATALOG / TW_WATCHLIST_CATALOG (symbols + names; the order is the UI order)
constexpr std::array<CatalogRow, 9> kUs{{{"SMH", "VanEck 半導體 ETF", "半導體 ETF", "wide_grid"},
                                         {"GRID", "First Trust 智慧電網 ETF", "能源與電網 ETF", "wide_grid"},
                                         {"QQQM", "Invesco 納斯達克 100 ETF", "大盤指數 ETF", "wide_grid"},
                                         {"ITA", "iShares 美國航太國防 ETF", "航太國防 ETF", "wide_grid"},
                                         {"PAVE", "Global X 美國基建 ETF", "基礎建設 ETF", "wide_grid"},
                                         {"CIBR", "First Trust 網路安全 ETF", "資安科技 ETF", "wide_grid"},
                                         {"TSLA", "Tesla 特斯拉", "電動車與 AI", "core_stock"},
                                         {"SPCX", "SpaceX 航太科技", "航太科技", "core_stock"},
                                         {"SGOV", "iShares 0-3 月美債 ETF", "債券 ETF", "parking"}}};
constexpr std::array<CatalogRow, 12> kTw{{{"2330", "台積電", "半導體業", "core_stock"},
                                          {"0050", "元大台灣50", "ETF", "wide_grid"},
                                          {"006208", "富邦台50", "ETF", "wide_grid"},
                                          {"0056", "元大高股息", "ETF", "wide_grid"},
                                          {"00878", "國泰永續高股息", "ETF", "wide_grid"},
                                          {"00919", "群益台灣精選高息", "ETF", "wide_grid"},
                                          {"00713", "元大台灣高息低波", "ETF", "wide_grid"},
                                          {"2454", "聯發科", "半導體業", "core_stock"},
                                          {"2317", "鴻海", "其他電子業", "core_stock"},
                                          {"2382", "廣達", "電腦及週邊設備業", "core_stock"},
                                          {"2308", "台達電", "電子零組件業", "core_stock"},
                                          {"00679B", "元大美債20年", "債券 ETF", "parking"}}};

Json parse_watchlist_doc(const std::optional<std::string>& raw) {
    Json j = Json::object();
    if (raw) {
        Json parsed = Json::parse(*raw, nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object()) j = std::move(parsed);
    }
    if (!j.contains("added") || !j["added"].is_array()) j["added"] = Json::array();
    if (!j.contains("removed") || !j["removed"].is_array()) j["removed"] = Json::array();
    return j;
}

Json load(EngineContext& ctx) {
    if (storage::ConfigDb* cfg = ctx.config_db()) {
        if (const auto shared = cfg->get_kv(shared_watchlist_kv_key(ctx.market()))) {
            return parse_watchlist_doc(shared);
        }
    }
    return parse_watchlist_doc(ctx.db().get_kv(kWatchlistKv));
}

void store(EngineContext& ctx, const Json& j) {
    const std::string dump = j.dump();
    const std::string now = ctx.now_iso();
    if (storage::ConfigDb* cfg = ctx.config_db()) {
        cfg->atomic([&] { cfg->set_kv(shared_watchlist_kv_key(ctx.market()), dump, now); });
    } else {
        ctx.db().set_kv(kWatchlistKv, dump, now);
    }
    ctx.touch();
}

template <class F>
void for_catalog(EngineContext& ctx, F&& f) {
    if (ctx.market() == core::Market::TW) {
        for (const auto& r : kTw) f(r);
    } else {
        for (const auto& r : kUs) f(r);
    }
}

std::string clean_meta(std::string_view raw, std::size_t max_bytes = 64) {
    std::string s = std::string(core::text::py_strip(raw));
    if (s.size() > max_bytes) s = std::string(core::text::truncate_utf8_code_points(s, 32));
    return s;
}

}  // namespace

std::vector<WatchlistEntry> watchlist_entries(EngineContext& ctx) {
    const Json j = load(ctx);
    std::set<std::string> removed;
    for (const auto& r : j["removed"]) {
        if (r.is_string()) removed.insert(r.get<std::string>());
    }
    std::vector<WatchlistEntry> out;
    std::set<std::string> seen;
    for_catalog(ctx, [&](const CatalogRow& r) {
        if (removed.count(r.symbol) != 0 || !seen.insert(r.symbol).second) return;
        out.push_back(WatchlistEntry{r.symbol, r.name_zh, "", "", true, r.sector, r.category});
    });
    for (const auto& a : j["added"]) {
        if (!a.is_object() || !a.contains("symbol") || !a["symbol"].is_string()) continue;
        const std::string sym = a["symbol"].get<std::string>();
        if (removed.count(sym) != 0 || !seen.insert(sym).second) continue;
        out.push_back(WatchlistEntry{sym, a.value("name_zh", std::string()), a.value("note", std::string()),
                                     a.value("added_at", std::string()), false, a.value("sector", std::string()),
                                     a.value("category", std::string("core_stock"))});
    }
    return out;
}

std::vector<std::string> watchlist_symbols(EngineContext& ctx) {
    std::vector<std::string> out;
    for (const auto& e : watchlist_entries(ctx)) out.push_back(e.symbol);
    return out;
}

std::vector<WatchlistEntry> watchlist_add_batch(EngineContext& ctx, const std::vector<WatchlistAddItem>& raw_items) {
    if (raw_items.empty()) throw EngineError("請提供要加入自選的標的代號");
    if (raw_items.size() > kMaxWatchlistSymbols) {
        throw EngineError("單次批次加入不可超過 " + std::to_string(kMaxWatchlistSymbols) + " 檔標的");
    }
    // Validate every symbol up front before touching storage (all-or-nothing).
    std::vector<WatchlistAddItem> items;
    items.reserve(raw_items.size());
    for (const auto& it : raw_items) {
        WatchlistAddItem clean = it;
        clean.symbol = validate_symbol_for_market(ctx.market(), it.symbol);
        items.push_back(std::move(clean));
    }

    const auto apply_one = [&](Json& j, const WatchlistAddItem& it) -> std::pair<WatchlistEntry, bool> {
        const std::string& sym = it.symbol;
        Json removed = Json::array();
        bool restored = false;
        for (const auto& r : j["removed"]) {
            if (r.is_string() && r.get<std::string>() == sym) {
                restored = true;
            } else if (r.is_string()) {
                removed.push_back(r);
            }
        }
        j["removed"] = std::move(removed);

        bool builtin = false;
        WatchlistEntry builtin_entry;
        for_catalog(ctx, [&](const CatalogRow& r) {
            if (sym == r.symbol) {
                builtin = true;
                builtin_entry = WatchlistEntry{r.symbol, r.name_zh, "", "", true, r.sector, r.category};
            }
        });
        if (builtin) return {builtin_entry, restored};

        for (auto& a : j["added"]) {
            if (!a.is_object() || a.value("symbol", std::string()) != sym) continue;
            bool meta_updated = false;
            const std::string cn = clean_meta(it.name_zh);
            const std::string cs = clean_meta(it.sector);
            if (!cn.empty() && a.value("name_zh", std::string()).empty()) {
                a["name_zh"] = cn;
                meta_updated = true;
            }
            if (!cs.empty() && a.value("sector", std::string()).empty()) {
                a["sector"] = cs;
                meta_updated = true;
            }
            return {WatchlistEntry{sym, a.value("name_zh", std::string()), a.value("note", std::string()),
                                   a.value("added_at", std::string()), false, a.value("sector", std::string()),
                                   a.value("category", std::string("core_stock"))},
                    meta_updated || restored};
        }

        std::size_t current_total = j["added"].size();
        for_catalog(ctx, [&](const CatalogRow& r) {
            bool is_rem = false;
            for (const auto& rem : j["removed"]) {
                if (rem.is_string() && rem.get<std::string>() == r.symbol) is_rem = true;
            }
            if (!is_rem) ++current_total;
        });
        if (current_total >= kMaxWatchlistSymbols) {
            throw EngineError("自選股清單上限為 " + std::to_string(kMaxWatchlistSymbols) + " 檔（確保即時報價串流額度充裕）");
        }

        const std::string cat = (it.category == "wide_grid" || it.category == "parking" || it.category == "core_stock")
                                    ? it.category
                                    : std::string("core_stock");
        WatchlistEntry e{sym, clean_meta(it.name_zh), clean_meta(it.note, 96), ctx.now_iso(), false, clean_meta(it.sector), cat};
        Json a = Json::object();
        a["symbol"] = e.symbol;
        a["name_zh"] = e.name_zh;
        a["note"] = e.note;
        a["sector"] = e.sector;
        a["category"] = e.category;
        a["added_at"] = e.added_at;
        j["added"].push_back(std::move(a));
        return {e, true};
    };

    const auto apply_all = [&](Json j) -> std::tuple<Json, std::vector<WatchlistEntry>, bool> {
        std::vector<WatchlistEntry> out;
        out.reserve(items.size());
        bool dirty = false;
        for (const auto& it : items) {
            auto [entry, changed] = apply_one(j, it);
            out.push_back(std::move(entry));
            dirty = dirty || changed;
        }
        return {std::move(j), std::move(out), dirty};
    };

    std::vector<WatchlistEntry> out;
    bool changed = false;
    if (storage::ConfigDb* cfg = ctx.config_db()) {
        cfg->atomic([&] {
            const char* key = shared_watchlist_kv_key(ctx.market());
            const auto existing = cfg->get_kv(key);
            // P3-4: migrate legacy per-account watchlist on first shared write so prior symbols are never dropped.
            const bool migrated = !existing.has_value() && ctx.db().get_kv(kWatchlistKv).has_value();
            Json base = parse_watchlist_doc(existing ? existing : ctx.db().get_kv(kWatchlistKv));
            auto [next, entries, dirty] = apply_all(std::move(base));
            out = std::move(entries);
            changed = dirty || migrated;
            if (changed) cfg->set_kv(key, next.dump(), ctx.now_iso());
        });
        if (changed) ctx.touch();
    } else {
        auto [next, entries, dirty] = apply_all(load(ctx));
        out = std::move(entries);
        changed = dirty;
        if (dirty) store(ctx, next);
    }
    if (changed) {
        Json syms = Json::array();
        for (const auto& e : out) syms.push_back(e.symbol);
        ctx.emit(make_event("watchlist_updated",
                            Json::object({{"action", "add"}, {"symbol", out.front().symbol}, {"symbols", std::move(syms)}})));
    }
    return out;
}

WatchlistEntry watchlist_add(EngineContext& ctx, const std::string& symbol, const std::string& name_zh, const std::string& note,
                             const std::string& sector, const std::string& category) {
    return watchlist_add_batch(ctx, {{symbol, name_zh, note, sector, category}}).front();
}

bool watchlist_remove(EngineContext& ctx, const std::string& symbol) {
    const std::string sym = core::text::ascii_upper(core::text::py_strip(symbol));
    if (sym.empty()) return false;
    const auto do_remove = [&](Json& j) -> bool {
        bool changed = false;
        Json added = Json::array();
        for (const auto& a : j["added"]) {
            if (a.is_object() && a.value("symbol", std::string()) == sym) {
                changed = true;
                continue;
            }
            added.push_back(a);
        }
        j["added"] = std::move(added);
        bool builtin = false;
        for_catalog(ctx, [&](const CatalogRow& r) { builtin = builtin || sym == r.symbol; });
        if (builtin) {
            bool already = false;
            for (const auto& r : j["removed"]) already = already || (r.is_string() && r.get<std::string>() == sym);
            if (!already) {
                j["removed"].push_back(sym);
                changed = true;
            }
        }
        return changed;
    };

    bool changed = false;
    if (storage::ConfigDb* cfg = ctx.config_db()) {
        cfg->atomic([&] {
            const char* key = shared_watchlist_kv_key(ctx.market());
            const auto existing = cfg->get_kv(key);
            Json j = parse_watchlist_doc(existing ? existing : ctx.db().get_kv(kWatchlistKv));
            changed = do_remove(j);
            if (changed) cfg->set_kv(key, j.dump(), ctx.now_iso());
        });
        if (changed) ctx.touch();
    } else {
        Json j = load(ctx);
        changed = do_remove(j);
        if (changed) store(ctx, j);
    }
    if (changed) {
        ctx.emit(make_event("watchlist_updated", Json::object({{"action", "remove"}, {"symbol", sym}})));
    }
    return changed;
}

Json watchlist_json(EngineContext& ctx) {
    Json out = Json::array();
    for (const auto& e : watchlist_entries(ctx)) {
        std::optional<feeds::Quote> q;
        try {
            q = ctx.broker().get_cached_quote(e.symbol);
        } catch (const std::exception&) {
            q.reset();
        }
        const bool usable = q && quote_usable_for_valuation(ctx, *q);
        Json i = Json::object();
        i["symbol"] = e.symbol;
        i["name_zh"] = e.name_zh;
        i["note"] = e.note;
        i["sector"] = e.sector;
        i["builtin"] = e.builtin;
        i["price"] = usable ? px_json(q->price) : Json();
        i["change_pct"] = usable ? storage::codec::raw_to_json(q->change_pct.raw(), Ratio::kDecimals) : Json();
        i["source"] = usable ? std::string(feeds::to_string(q->source)) : std::string("unavailable");
        i["is_stale"] = !usable || q->is_stale;
        i["quote_unavailable"] = !usable;
        out.push_back(std::move(i));
    }
    return out;
}

}  // namespace gt::engine
