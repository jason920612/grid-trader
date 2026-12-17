// GridTrader route C - M4-C1 custom-ETF CRUD (see etf_crud.hpp).
#include "engine/etf/etf_crud.hpp"

#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/etf/etf_bot_plan.hpp"
#include "engine/etf/etf_themes.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_guards.hpp"
#include "engine/order_sync.hpp"
#include "engine/reservations.hpp"
#include "engine/tentative_price.hpp"
#include "storage/idempotency.hpp"

#include <algorithm>
#include <array>
#include <set>

namespace gt::engine::etf {
namespace {

// backend/brokers/paper.py WATCHLIST_CATALOG + TW_WATCHLIST_CATALOG symbols (a custom ticker may not shadow them)
constexpr std::array<std::string_view, 21> kCatalog{"SMH",  "GRID", "QQQM", "ITA",  "PAVE",  "CIBR",  "TSLA",  "SPCX", "SGOV", "2330",  "0050",
                                                    "006208", "0056", "00878", "00919", "00713", "2454", "2317", "2382", "2308", "00679B"};

bool tw_numeric_ticker(const std::string& t) {  // ^\d{4,6}[A-Z]?$
    std::size_t n = 0;
    while (n < t.size() && t[n] >= '0' && t[n] <= '9') ++n;
    if (n < 4 || n > 6) return false;
    return t.size() == n || (t.size() == n + 1 && t[n] >= 'A' && t[n] <= 'Z');
}

std::string clean_name(const std::string& raw) {
    std::string n(core::text::py_strip(raw));
    if (n.empty()) throw EngineError("自組 ETF 名稱不可為空");
    return n;
}

Ratio clean_slippage(Ratio r) {
    if (r.is_negative() || r > Ratio::from_units(5)) throw EngineError("滑價上限須介於 0% 至 5% 之間");
    return core::round_to(r, 2, core::Round::HalfEven);
}

}  // namespace

std::vector<ConstituentInput> validate_constituents(EngineContext& ctx, const std::vector<ConstituentInput>& items) {
    if (items.size() < 2 || items.size() > 12) throw EngineError("自組 ETF 成分股數量須介於 2 至 12 檔之間");
    std::vector<ConstituentInput> out;
    std::set<std::string> seen;
    Ratio total;
    for (const auto& c : items) {
        ConstituentInput r = c;
        r.symbol = validate_symbol_for_market(ctx.market(), c.symbol);  // P1-13: market isolation
        r.target_weight_pct = core::round_to(c.target_weight_pct, 2, core::Round::HalfEven);
        if (r.target_weight_pct < Ratio::from_raw(1'000'000) || r.target_weight_pct > Ratio::from_units(100)) {
            throw EngineError("成分股目標權重須介於 0.01% 至 100% 之間");
        }
        r.name_zh = std::string(core::text::py_strip(c.name_zh));
        r.role = std::string(core::text::py_strip(c.role));
        if (!seen.insert(r.symbol).second) throw EngineError("成分股 " + r.symbol + " 重複，每檔標的僅能出現一次");
        total = total + r.target_weight_pct;
        out.push_back(std::move(r));
    }
    const Ratio diff = total - Ratio::from_units(100);
    if ((diff.is_negative() ? -diff : diff) > Ratio::from_raw(10'000'000)) {
        throw EngineError("成分股目標權重總和必須為 100%（目前為 " + core::format_scaled_fixed(total.raw(), Ratio::kDecimals, 2, core::Round::HalfEven) +
                          "%）");
    }
    return out;
}

Json create_custom_etf(EngineContext& ctx, const CreateEtfRequest& req) {
    const std::string key(core::text::py_strip(req.idempotency_key));
    if (key.find('|') != std::string::npos) throw EngineError("無效的 X-Idempotency-Key 格式");
    const auto ticker_opt = storage::codec::normalize_symbol(req.ticker);
    if (!ticker_opt) throw EngineError("無效的自組 ETF 代號：" + req.ticker);
    const std::string ticker = *ticker_opt;
    const std::string name = clean_name(req.name);
    const Ratio slip = clean_slippage(req.slippage_limit_pct);
    const auto items = validate_constituents(ctx, req.constituents);
    std::vector<std::string> syms;
    for (const auto& c : items) syms.push_back(c.symbol);
    const QuoteMap quotes = fetch_quotes(ctx, syms);
    if (!ctx.profile().paper) {
        // R5-P2-3: force-refetch Yahoo quotes + splits first so the divergence check runs against fresh data
        if (feeds::MarketDataProvider* md = ctx.market_data()) md->sync_splits(syms, effective_base_date(ctx), true, false);
        check_live_vs_yahoo_divergence(ctx, syms, quotes, "建立自組 ETF");
    }
    if (!key.empty()) {
        if (auto cached = storage::get_idempotency_result(ctx.db(), key)) {
            if (cached->value("kind", "") != "custom_etf") throw EngineError("此 X-Idempotency-Key 已被其他操作使用，請重新產生識別碼");
            if (cached->contains("etf_id") && (*cached)["etf_id"].is_string()) {
                if (auto existing = get_etf(ctx, (*cached)["etf_id"].get<std::string>())) return enrich_custom_etf(ctx, *existing, &quotes);
            }
        }
    }
    const auto all = ctx.db().list_custom_etfs_safe();
    const bool dup = std::any_of(all.valid.begin(), all.valid.end(), [&](const auto& e) { return upper_strip(e.ticker) == ticker; }) ||
                     std::any_of(all.corrupt.begin(), all.corrupt.end(), [&](const auto& r) { return upper_strip(r.label) == ticker; });
    if (dup) throw EngineError("此帳號已存在代號為 " + ticker + " 的自組 ETF，請更換其他代號或直接交易既有 ETF");
    if (std::find(syms.begin(), syms.end(), ticker) != syms.end()) {
        throw EngineError("自組 ETF 代號 " + ticker + " 不可與成分股代號相同，請改用專屬代號（如加前綴或連字號）");
    }
    if (std::find(kCatalog.begin(), kCatalog.end(), ticker) != kCatalog.end()) throw EngineError("自組 ETF 代號 " + ticker + " 與系統內建市場標的重複，請更換專屬代號");
    if (ctx.profile().tw() && tw_numeric_ticker(ticker)) {
        throw EngineError("台股自組 ETF 代號 " + ticker + " 不可使用純數字上市櫃個股代號格式，請改用英數代號（如 TW-AI）");
    }
    const std::string theme_id(core::text::py_strip(req.theme_id));
    const EtfTheme* meta = find_theme(theme_id);
    storage::CustomEtf etf;
    etf.id = new_id("etf-" + core::text::ascii_lower(ticker) + "-", 6);
    etf.ticker = ticker;
    etf.name = name;
    etf.theme_id = theme_id.empty() ? "custom" : theme_id;
    const std::string label(core::text::py_strip(req.theme_label));
    etf.theme_label = !label.empty() ? label : (meta != nullptr ? meta->category_badge : "自訂主題");
    const std::string thesis(core::text::py_strip(req.thesis));
    etf.bipartisan_thesis = !thesis.empty() ? thesis : (meta != nullptr ? meta->thesis : "");
    etf.broker_mode = ctx.broker().broker_type();
    etf.slippage_limit_pct = slip;
    const std::string eff = effective_base_date(ctx);
    std::string min_d;
    for (const auto& c : items) {
        const feeds::Quote& q = quotes.at(c.symbol);
        if (usable_nav_quote(ctx, q)) {
            etf.base_prices[c.symbol] = q.price;
            const std::string d = quote_effective_date(ctx, &q, eff);
            etf.base_prices_dates[c.symbol] = d;
            etf.base_prices_sources[c.symbol] = classify_base_source(&q);
            if (min_d.empty() || d < min_d) min_d = d;
        }
        storage::EtfConstituent row;
        row.symbol = c.symbol;
        row.name_zh = c.name_zh;
        if (row.name_zh.empty()) {
            if (const auto fb = us_fallback_quote(c.symbol)) row.name_zh = fb->name_zh;
        }
        row.role = c.role;
        row.target_weight_pct = c.target_weight_pct;
        etf.constituents.push_back(std::move(row));
    }
    etf.base_prices_date = min_d;
    if (!key.empty()) etf.idempotency_key = key;
    ctx.db().atomic([&] {
        etf = ctx.db().save_custom_etf(etf, ctx.now_iso());
        if (!key.empty()) {
            Json payload = Json::object();
            payload["kind"] = "custom_etf";
            payload["etf_id"] = etf.id;
            storage::save_idempotency_result(ctx.db(), key, payload, ctx.now_iso());
        }
    });
    ctx.touch();
    Json enriched = enrich_custom_etf(ctx, etf, &quotes);
    ctx.emit(make_event("custom_etf_created", enriched));
    return enriched;
}

std::optional<Json> update_custom_etf(EngineContext& ctx, const std::string& etf_id, const UpdateEtfRequest& req) {
    std::optional<storage::CustomEtf> pre;
    try {
        pre = get_etf(ctx, etf_id);
    } catch (const std::exception&) {
        throw EngineError("自組 ETF " + etf_id + " 帳本資料損毀，禁止編輯，請先人工檢查資料庫");
    }
    if (!pre) return std::nullopt;
    std::optional<std::vector<ConstituentInput>> items;
    if (req.constituents) {
        items = validate_constituents(ctx, *req.constituents);
        for (const auto& c : *items) {
            if (c.symbol == upper_strip(pre->ticker)) throw EngineError("成分股代號不可與自組 ETF 本身代號 " + pre->ticker + " 相同");
        }
    }
    std::vector<std::string> syms = constituent_symbols(*pre);
    if (items) {
        for (const auto& c : *items) {
            if (std::find(syms.begin(), syms.end(), c.symbol) == syms.end()) syms.push_back(c.symbol);
        }
    }
    const QuoteMap quotes = fetch_quotes(ctx, syms);
    storage::CustomEtf etf = require_etf(ctx, etf_id);
    if (req.name) etf.name = clean_name(*req.name);
    if (req.slippage_limit_pct) etf.slippage_limit_pct = clean_slippage(*req.slippage_limit_pct);
    if (items) {
        std::set<std::string> new_syms;
        for (const auto& c : *items) new_syms.insert(c.symbol);
        for (const auto& old : etf.constituents) {
            if (new_syms.count(old.symbol) != 0) continue;
            const std::string& r = old.symbol;
            if (old.shares.is_positive()) throw EngineError("成分股 " + r + " 尚持有 " + std::to_string(old.shares.count()) + " 股，請先賣出清倉後再自 ETF 移除");
            if (const auto n = reserved_orders(ctx, etf.id, r).size(); n > 0) {
                throw EngineError("成分股 " + r + " 尚有 " + std::to_string(n) + " 筆在途或待核對委託，禁止自 ETF 移除");
            }
            if (const auto n = active_comps(ctx, etf.id, r).size(); n > 0) {
                throw EngineError("成分股 " + r + " 尚有 " + std::to_string(n) + " 筆預約開盤補償單，請先取消後再自 ETF 移除");
            }
            if (const auto n = tentative_orders(ctx, etf.id, r).size(); n > 0) {
                throw EngineError("成分股 " + r + " 尚有 " + std::to_string(n) + " 筆待確認成交均價之委託，請待券商明細確認後再移除");
            }
        }
        std::map<std::string, Ratio> old_w, new_w;
        for (const auto& c : etf.constituents) old_w[c.symbol] = c.target_weight_pct;
        for (const auto& c : *items) new_w[c.symbol] = c.target_weight_pct;
        std::vector<storage::EtfConstituent> updated;
        for (const auto& c : *items) {
            storage::EtfConstituent row;
            if (const auto* prev = find_constituent(etf, c.symbol)) {
                row = *prev;
                if (!c.name_zh.empty()) row.name_zh = c.name_zh;
                if (!c.role.empty()) row.role = c.role;
            } else {
                row.symbol = c.symbol;
                row.name_zh = c.name_zh;
                if (row.name_zh.empty()) {
                    if (const auto fb = us_fallback_quote(c.symbol)) row.name_zh = fb->name_zh;
                }
                row.role = c.role;
            }
            row.target_weight_pct = c.target_weight_pct;
            updated.push_back(std::move(row));
        }
        if (old_w != new_w) {
            // R3-P2-1: a weight change force-refetches the split history first (late-published ex-date splits)
            if (feeds::MarketDataProvider* md = ctx.market_data(); md != nullptr && !etf.base_prices.empty()) {
                md->sync_splits(syms, effective_base_date(ctx), true, false);
            }
            validate_etf_weights_for_bots(ctx, etf, updated, quotes);
            rebase_nav(ctx, etf, quotes, &updated, !ctx.profile().paper);  // R2-2: rebase BEFORE the definition changes
        }
        etf.constituents = std::move(updated);
    }
    etf = save_etf(ctx, etf);
    const std::int64_t synced = items ? sync_etf_definition_to_bots(ctx, etf, quotes) : 0;
    Json enriched = enrich_custom_etf(ctx, etf, &quotes);
    enriched["synced_bots"] = synced;
    ctx.emit(make_event("custom_etf_updated", enriched));
    return enriched;
}

bool delete_custom_etf(EngineContext& ctx, const std::string& etf_id, bool transfer_shares_to_manual) {
    std::optional<storage::CustomEtf> found;
    try {
        found = get_etf(ctx, etf_id);
    } catch (const std::exception&) {
        throw EngineError("自組 ETF " + etf_id + " 帳本資料損毀，為保護潛在持倉禁止刪除");
    }
    if (!found) return false;
    storage::CustomEtf etf = std::move(*found);
    assert_etf_deletable(ctx, etf);
    sync_broker_orders(ctx);
    const auto join_ids = [](const std::vector<storage::OrderRecord>& v) {
        std::string s;
        for (std::size_t i = 0; i < v.size(); ++i) s += (i > 0 ? ", " : "") + (v[i].broker_order_id.empty() ? v[i].id : v[i].broker_order_id);
        return s;
    };
    const auto check_etf_pending_guards = [&](const storage::CustomEtf& cur) {
        if (const auto tent = tentative_orders(ctx, etf_id); !tent.empty()) {
            throw EngineError("自組 ETF " + cur.ticker + " 仍有 " + std::to_string(tent.size()) + " 筆待確認最終成交均價之委託（" +
                              join_ids(tent) + "），請待券商明細確認後再刪除！");
        }
        assert_no_pending_price_finalization(ctx, etf_id, {}, true, "自組 ETF " + cur.ticker + " ");
        std::vector<storage::EtfConstituent> held_now;
        for (const auto& c : cur.constituents) {
            if (c.shares.is_positive()) held_now.push_back(c);
        }
        // R8-27 + AG-R8-P2-1: block BEFORE cancelling live orders if ETF still holds shares without transfer_shares_to_manual!
        if (!held_now.empty() && !transfer_shares_to_manual) {
            std::string d;
            for (std::size_t i = 0; i < held_now.size(); ++i) {
                d += (i > 0 ? "、" : "") + held_now[i].symbol + " " + std::to_string(held_now[i].shares.count()) + " 股";
            }
            throw EngineError("自組 ETF " + cur.ticker + " 尚持有成分股（" + d + "），請先賣出或勾選「轉入手動現股持倉」後再刪除");
        }
        if (transfer_shares_to_manual) {
            for (const auto& c : held_now) {
                assert_no_pending_price_finalization(ctx, std::nullopt, c.symbol, false, "目標手動現股 " + c.symbol + " ");
            }
        }
    };
    // R7-32 + R7-11 + R8-27: fail BEFORE cancelling live orders on holdings or pending price finalization!
    etf = get_etf(ctx, etf_id).value_or(etf);
    check_etf_pending_guards(etf);
    for (const auto& o : ctx.db().list_open_orders()) {
        if (o.bot_id.value_or("") == etf_id && o.leg_type == storage::LegType::CustomEtf) {
            request_cancel_order(ctx, o.id, "刪除自組 ETF " + etf.ticker + " 自動撤單");
        }
    }
    if (const auto left = reserved_orders(ctx, etf_id); !left.empty()) {
        throw EngineError("自組 ETF " + etf.ticker + " 仍有 " + std::to_string(left.size()) + " 筆未確認撤銷／待核對委託（" + join_ids(left) + "），禁止刪除！");
    }
    std::size_t processing = 0;
    for (const auto& c : active_comps(ctx, etf_id)) processing += c.status == core::CompStatus::Processing ? 1 : 0;
    if (processing > 0) throw EngineError("自組 ETF " + etf.ticker + " 有 " + std::to_string(processing) + " 筆開盤補償單正在送單處理中，請稍後再刪除！");
    etf = get_etf(ctx, etf_id).value_or(etf);
    check_etf_pending_guards(etf);  // Re-check after cancel settles!
    std::vector<storage::EtfConstituent> held;
    for (const auto& c : etf.constituents) {
        if (c.shares.is_positive()) held.push_back(c);
    }
    std::int64_t cancelled_comps = 0;
    ctx.db().atomic([&] {
        for (const auto& c : held) {
            const auto pos = ctx.db().get_manual_position(c.symbol);
            storage::ManualPosition p;
            p.symbol = c.symbol;
            const Shares prev = pos ? pos->shares : Shares{};
            p.shares = prev + c.shares;
            p.total_cost_basis = r2((pos ? pos->total_cost_basis : Money{}) + c.total_cost_basis);
            const Money combined_gross = r2((pos ? held_gross(*pos) : Money{}) + held_gross(c));
            p.pure_cost = combined_gross;
            p.avg_cost = per_share_2dp(combined_gross, p.shares.count());
            p.realized_pnl_usd = pos ? pos->realized_pnl_usd : Money{};
            ctx.db().save_manual_position(p, ctx.now_iso());
            // R12-11: persist reconstructible opening-share & cost-basis checkpoint for dual HalfEven buy replay!
            record_manual_transfer_checkpoint(ctx, c.symbol, p.shares, p.total_cost_basis, combined_gross);
            if (ctx.market() == core::Market::TW) {
                // V-P1-01: carry today's TW T+0 buy lock on custom-ETF shares transferred into manual_positions
                const Shares moved_t0 = min_shares(c.shares, t0_locked(ctx, T0Owner{std::nullopt, false, etf_id, c.symbol}));
                record_manual_t0_transfer_lock(ctx, c.symbol, moved_t0);
            }
        }
        if (!etf.realized_pnl_usd.is_zero()) ctx.db().add_archived_custom_etf_realized_pnl(etf.realized_pnl_usd, ctx.now_iso());
        cancelled_comps = ctx.db().cancel_compensation_orders_for_bot(
            etf_id, "自組 ETF " + etf.ticker + " 已刪除，自動取消預約開盤補償單", ctx.now_iso(), std::nullopt, storage::LegType::CustomEtf);
        ctx.db().delete_custom_etf(etf_id);
    });
    if (cancelled_comps > 0) notify_local_buy_reservation_released(ctx);
    ctx.touch();
    Json p = Json::object();
    p["id"] = etf_id;
    p["ticker"] = etf.ticker;
    ctx.emit(make_event("custom_etf_deleted", std::move(p)));
    return true;
}

Json list_custom_etfs(EngineContext& ctx) {
    const auto all = ctx.db().list_custom_etfs_safe();
    std::vector<std::string> syms;
    for (const auto& e : all.valid) {
        for (const auto& c : e.constituents) {
            if (std::find(syms.begin(), syms.end(), c.symbol) == syms.end()) syms.push_back(c.symbol);
        }
    }
    const QuoteMap quotes = fetch_quotes(ctx, syms);
    Json out = Json::array();
    for (const auto& e : all.valid) out.push_back(enrich_custom_etf(ctx, e, &quotes));
    return out;
}

}  // namespace gt::engine::etf
