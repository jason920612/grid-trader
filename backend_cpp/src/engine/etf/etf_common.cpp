// GridTrader route C - M4-C1 custom-ETF shared helpers (see etf_common.hpp).
#include "engine/etf/etf_common.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/bot_rules.hpp"
#include "engine/reservations.hpp"
#include "market/fees_tw.hpp"
#include "storage/ledger_db_engine.hpp"

#include <set>

namespace gt::engine::etf {

void WideAcc::add_product(std::int64_t a, std::int64_t b) {
    core::I128 prod = core::I128::from_i64(0);
    if (!core::I128::mul(core::I128::from_i64(a), core::I128::from_i64(b), prod) || !core::I128::add(v_, prod, v_)) {
        core::throw_fixed_overflow("etf wide accumulation");
    }
}

std::int64_t WideAcc::narrow(std::int64_t d, core::Round mode) const {
    const auto r = core::narrow(v_, d, mode);
    if (!r) core::throw_fixed_overflow("etf wide narrowing");
    return *r;
}

bool WideAcc::positive() const { return core::I128::from_i64(0) < v_; }

std::string upper_strip(std::string_view s) { return core::text::ascii_upper(std::string(core::text::py_strip(s))); }

std::string owner_name(const storage::CustomEtf& etf) { return "自組ETF " + etf.ticker; }

const storage::EtfConstituent* find_constituent(const storage::CustomEtf& etf, std::string_view symbol) {
    for (const auto& c : etf.constituents) {
        if (c.symbol == symbol) return &c;
    }
    return nullptr;
}

storage::EtfConstituent* find_constituent(storage::CustomEtf& etf, std::string_view symbol) {
    for (auto& c : etf.constituents) {
        if (c.symbol == symbol) return &c;
    }
    return nullptr;
}

std::vector<std::string> constituent_symbols(const storage::CustomEtf& etf) {
    std::vector<std::string> out;
    out.reserve(etf.constituents.size());
    for (const auto& c : etf.constituents) out.push_back(c.symbol);
    return out;
}

std::optional<storage::CustomEtf> get_etf(EngineContext& ctx, const std::string& etf_id) {
    if (etf_id.empty()) return std::nullopt;
    return ctx.db().get_custom_etf(etf_id);
}

storage::CustomEtf require_etf(EngineContext& ctx, const std::string& etf_id) {
    auto etf = get_etf(ctx, etf_id);
    if (!etf) throw EngineError("找不到該自組 ETF");
    return std::move(*etf);
}

storage::CustomEtf save_etf(EngineContext& ctx, const storage::CustomEtf& etf) {
    auto saved = ctx.db().save_custom_etf(etf, ctx.now_iso());
    ctx.touch();
    return saved;
}

bool reserved_status(core::OrderStatus s) noexcept {
    switch (s) {
        case core::OrderStatus::PendingSubmit:
        case core::OrderStatus::Submitted:
        case core::OrderStatus::PartiallyFilled:
        case core::OrderStatus::CancelPending:
        case core::OrderStatus::Unknown:
        case core::OrderStatus::NeedsReview: return true;
        case core::OrderStatus::Filled:
        case core::OrderStatus::Cancelled:
        case core::OrderStatus::Rejected:
        case core::OrderStatus::Expired: return false;
    }
    return false;
}

std::vector<storage::OrderRecord> reserved_orders(EngineContext& ctx, const std::string& etf_id, const std::string& symbol) {
    const std::string sym = symbol.empty() ? std::string() : upper_strip(symbol);
    std::vector<storage::OrderRecord> out;
    auto safe = ctx.db().list_reserved_orders_safe(true);
    if (!safe.corrupt.empty()) throw EngineError("委託資料損毀，暫時無法確認自組 ETF 可用股數");
    for (auto& o : safe.valid) {
        if (o.bot_id.value_or("") != etf_id || o.leg_type != storage::LegType::CustomEtf) continue;
        if (!sym.empty() && upper_strip(o.symbol) != sym) continue;
        if (!core::is_terminal(o.status) || reserved_quantity(ctx, o).is_positive()) out.push_back(std::move(o));
    }
    return out;
}

std::string order_et_date(EngineContext& ctx, const storage::OrderRecord& o) {
    if (o.effective_et_date && !o.effective_et_date->empty()) return *o.effective_et_date;
    if (o.submitted_et_date && !o.submitted_et_date->empty()) return *o.submitted_et_date;
    if (o.created_at.empty()) return {};
    const auto ms = core::parse_iso8601_utc_ms(o.created_at, core::NaiveTz::Utc);
    if (!ms) return {};
    return ctx.market() == core::Market::TW ? core::to_iso(core::to_taipei(*ms).local.date)
                                            : core::to_iso(core::to_new_york(*ms).local.date);
}

std::vector<storage::OrderRecord> tentative_orders(EngineContext& ctx, const std::string& etf_id, const std::string& symbol) {
    const std::string sym = symbol.empty() ? std::string() : upper_strip(symbol);
    const std::string cutoff = core::format_iso_utc(ctx.now_ms() - 5 * core::kMsPerDay);
    std::vector<storage::OrderRecord> out;
    std::set<std::string> seen;
    const auto add_if = [&](storage::OrderRecord o) {
        if (o.bot_id.value_or("") != etf_id || o.leg_type != storage::LegType::CustomEtf) return;
        if (!sym.empty() && upper_strip(o.symbol) != sym) return;
        if (seen.insert(o.id).second) out.push_back(std::move(o));
    };
    for (auto& o : ctx.db().list_orders_needing_sync(cutoff)) {
        if (o.tentative_fill_price && o.filled_quantity.is_positive()) add_if(std::move(o));
    }
    // H20: also block custom ETF delete while deals_gross_pending:<oid> is still awaiting exact broker deals!
    for (const auto& [k, _] : ctx.db().list_kv_prefix("deals_gross_pending:")) {
        if (auto o = ctx.db().get_order_by_id(k.substr(20))) add_if(std::move(*o));
    }
    return out;
}

std::vector<storage::QueuedCompensationOrder> active_comps(EngineContext& ctx, const std::string& etf_id, const std::string& symbol) {
    const std::string sym = symbol.empty() ? std::string() : upper_strip(symbol);
    std::vector<storage::QueuedCompensationOrder> out;
    for (const char* st : {"queued", "processing", "resting_limit"}) {
        for (auto& c : ctx.db().list_compensation_orders(std::string(st))) {
            if (c.source != storage::CompSource::CustomEtf || c.bot_id.value_or("") != etf_id) continue;
            if (!sym.empty() && upper_strip(c.symbol) != sym) continue;
            out.push_back(std::move(c));
        }
    }
    return out;
}

std::int64_t cancellable_remainders(EngineContext& ctx, const std::string& etf_id) {
    std::int64_t count = 0;
    for (const auto& c : ctx.db().list_compensation_orders_safe(std::string("failed")).valid) {
        if (c.bot_id == etf_id && storage::cancellable_etf_remainder(ctx.db(), c)) ++count;
    }
    return count;
}

Shares free_sell_shares(EngineContext& ctx, const storage::CustomEtf& etf, const std::string& symbol,
                        const std::string& exclude_comp_id) {
    const std::string sym = upper_strip(symbol);
    const auto* c = find_constituent(etf, sym);
    if (c == nullptr || !c->shares.is_positive()) return Shares{};
    const bool tw = ctx.market() == core::Market::TW;
    const std::string today_str = tw ? tw_today(ctx) : std::string();
    Shares today_res, future_res;
    for (const auto& o : reserved_orders(ctx, etf.id, sym)) {
        if (o.action == core::Action::Sell) today_res = today_res + reserved_quantity(ctx, o);
    }
    for (const auto& comp : active_comps(ctx, etf.id, sym)) {
        if (!exclude_comp_id.empty() && comp.id == exclude_comp_id) continue;
        if (comp.action == core::Action::Sell) {
            const Shares q = max_shares(comp.quantity, Shares{});
            const bool is_future_tw = tw && comp.status == core::CompStatus::Queued && comp.target_et_date &&
                                      comp.target_et_date->size() >= 10 && comp.target_et_date->substr(0, 10) > today_str;
            if (is_future_tw) future_res = future_res + q;
            else today_res = today_res + q;
        }
    }
    if (tw) {
        // Wave 2 (A3) + CRO-P1-02: future TW sell comps consume T+0-locked shares first (max(future, t0_locked)).
        T0Owner owner;
        owner.custom_etf_id = etf.id;
        owner.symbol = sym;
        const Shares free_t1 = max_shares(c->shares - today_res - max_shares(future_res, t0_locked(ctx, owner)), Shares{});
        return t1_cap(ctx, free_t1, sym);
    }
    return max_shares(c->shares - today_res - future_res, Shares{});
}

QuoteMap fetch_quotes(EngineContext& ctx, const std::vector<std::string>& symbols) {
    QuoteMap out;
    if (symbols.empty()) return out;
    try {
        ctx.broker().prefetch_quotes(symbols);
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "etf_quote_prefetch_failed", {{"error", std::string(e.what())}});
    }
    for (const auto& s : symbols) {
        if (out.count(s) != 0) continue;
        if (auto q = safe_quote(ctx, s)) {
            out.emplace(s, std::move(*q));
        } else {
            feeds::Quote blank;
            blank.symbol = s;
            blank.is_stale = true;
            blank.source = feeds::QuoteSource::Snapshot;
            out.emplace(s, std::move(blank));
        }
    }
    return out;
}

std::optional<Px> usable_price(EngineContext& ctx, const QuoteMap& quotes, const std::string& symbol) {
    const auto it = quotes.find(symbol);
    if (it == quotes.end() || !quote_usable_for_valuation(ctx, it->second)) return std::nullopt;
    return it->second.price;
}

std::vector<Shares> optimize_tw_legs(EngineContext& ctx, core::Action action, Shares qty, Px limit, const std::string& symbol,
                                     storage::TifType tif) {
    if (ctx.market() != core::Market::TW || !qty.is_positive()) return {qty};
    const storage::AppSettings s = ctx.settings();
    market::TwFeeParams p;
    p.fee_discount = s.tw_fee_discount;
    p.odd_lot_min_fee = s.tw_odd_lot_min_fee_twd;
    p.common_lot_min_fee = s.tw_common_lot_min_fee_twd;
    p.stock_tax_rate_pct = s.tw_stock_tax_rate_pct;
    p.etf_tax_rate_pct = s.tw_etf_tax_rate_pct;
    const auto plan = market::optimize_tw_order_legs(action, qty, limit, symbol, p, core::OrderType::Lmt, to_core_tif(tif));
    if (!plan || plan->legs.empty()) return {qty};
    std::vector<Shares> out;
    for (const auto& leg : plan->legs) out.push_back(leg.quantity);
    return out;
}

std::string px2(Px p) { return core::format_scaled_fixed(p.raw(), Px::kDecimals, 2, core::Round::HalfEven); }
std::string money2(Money m) { return core::format_scaled_fixed(m.raw(), Money::kDecimals, 2, core::Round::HalfEven); }

Ratio pct_of(Money part, Money whole) {
    if (!whole.is_positive()) return Ratio{};
    // part / whole x 100 at 2 dp = part x 10'000 / whole cents-of-percent
    const std::int64_t cents = core::mul_div_or_throw(part.raw(), 10'000, whole.raw(), core::Round::HalfEven);
    return Ratio::from_raw(core::checked_mul(cents, 1'000'000));
}

Json ratio_json(Ratio r) {
    return px_json(Px::from_raw(core::div_round_or_throw(r.raw(), Ratio::kScale / Px::kScale, core::Round::HalfEven)));
}

Money money_pct(Money m, Ratio pct) { return pct_of_2dp(m, pct); }

Px px_scale_pct(Px p, Ratio pct, bool up) { return scale_pct(p, pct, up, core::Round::HalfEven); }

namespace {
// database.py DEFAULT_ACCOUNT_LABELS
std::string_view default_label(core::BrokerType a) noexcept {
    switch (a) {
        case core::BrokerType::Paper: return "美股紙上模擬";
        case core::BrokerType::ShioajiSim: return "永豐美股模擬";
        case core::BrokerType::ShioajiLive: return "永豐美股實盤";
        case core::BrokerType::Ibkr: return "IBKR";
        case core::BrokerType::PaperTw: return "台股紙上模擬";
        case core::BrokerType::ShioajiTwSim: return "永豐台股模擬";
        case core::BrokerType::ShioajiTwLive: return "永豐台股實盤";
    }
    return "";
}
}  // namespace

Json tag_pushed_event(EngineContext& ctx, Json payload) {
    if (!payload.is_object()) return payload;
    if (payload.contains("_notified") && payload["_notified"].is_boolean() && payload["_notified"].get<bool>()) return payload;
    const std::string id(core::to_string(ctx.account()));
    if (!payload.contains("account_id") || !payload["account_id"].is_string() || payload["account_id"].get<std::string>().empty()) {
        payload["account_id"] = id;
    }
    if (!payload.contains("account_label") || !payload["account_label"].is_string() || payload["account_label"].get<std::string>().empty()) {
        std::string lbl;
        try {
            lbl = std::string(core::text::py_strip(ctx.settings().account_label));
        } catch (const std::exception&) {
            lbl.clear();
        }
        payload["account_label"] = lbl.empty() ? std::string(default_label(ctx.account())) : lbl;
    }
    payload["_notified"] = true;
    return payload;
}

}  // namespace gt::engine::etf
