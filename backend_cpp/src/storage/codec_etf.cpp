// GridTrader route C - custom ETF codecs (see codec_etf.hpp).  Field order = backend/models.py declaration order.
#include "storage/owner_ledger.hpp"
#include "storage/codec_etf.hpp"

namespace gt::storage::codec {
namespace {

std::string symbol_of(const Reader& r, const char* key) {
    const auto s = normalize_symbol(r.str(key));
    if (!s) r.fail(key, "標的代號格式無效（僅允許 1~12 碼英數、點或連字號）");
    return *s;
}

template <class V, class F>
std::map<std::string, V> dict_of(const Reader& r, const char* key, F&& value_of) {
    std::map<std::string, V> out;
    const Json* v = r.raw(key);
    if (v == nullptr) return out;
    if (!v->is_object()) r.fail(key, "input should be a valid dictionary");
    for (const auto& [k, val] : v->items()) out.emplace(k, value_of(val, r.ctx() + "." + key + "." + k));
    return out;
}

}  // namespace

EtfConstituent decode_constituent(const Json& j, ConstituentKind kind, const std::string& ctx) {
    const Reader r(j, ctx);
    EtfConstituent c;
    c.symbol = symbol_of(r, "symbol");
    c.name_zh = r.str("name_zh", "");
    c.role = r.str("role", "");
    const Json* w = r.raw("target_weight_pct");
    if (w == nullptr) r.fail("target_weight_pct", "field required");
    Bounds wb;
    wb.ge = kind == ConstituentKind::CustomEtf ? 0.01 : 0.0;
    wb.le = 100.0;
    (void)number_to_raw(*w, Ratio::kDecimals, wb, ctx + ".target_weight_pct");  // Field(ge, le) first
    c.target_weight_pct = Ratio::from_raw(round_like_python(*w, 2, Ratio::kDecimals, ctx + ".target_weight_pct"));
    if (kind == ConstituentKind::CustomEtf &&
        (c.target_weight_pct < Ratio::from_raw(1'000'000) || c.target_weight_pct > Ratio::from_units(100))) {
        r.fail("target_weight_pct", "目標權重須介於 0.01% 至 100% 之間");
    }
    Bounds non_negative;
    non_negative.ge = 0.0;
    c.shares = r.shares("shares", 0, non_negative);
    c.avg_cost = r.dec<Px>("avg_cost", Px{}, non_negative);
    c.total_cost_basis = r.dec<Money>("total_cost_basis", Money{}, non_negative);
    c.pure_cost = r.opt_dec<Money>("pure_cost");
    c.realized_pnl_usd = r.dec<Money>("realized_pnl_usd", Money{});
    c.fees_paid_usd = r.dec<Money>("fees_paid_usd", Money{});
    return c;
}

Json encode_constituent(const EtfConstituent& c) {
    Writer w;
    w.str("symbol", c.symbol).str("name_zh", c.name_zh).str("role", c.role);
    w.dec("target_weight_pct", c.target_weight_pct).shares("shares", c.shares).dec("avg_cost", c.avg_cost);
    w.dec("total_cost_basis", c.total_cost_basis).dec("realized_pnl_usd", c.realized_pnl_usd);
    w.dec("fees_paid_usd", c.fees_paid_usd);
    return w.take();
}

CustomEtf decode_custom_etf(const Json& j) {
    const Reader r(j, "CustomETF");
    CustomEtf e;
    e.id = r.str("id");
    e.ticker = symbol_of(r, "ticker");
    e.name = r.str("name");
    e.theme_id = r.str("theme_id", e.theme_id);
    e.theme_label = r.str("theme_label", e.theme_label);
    e.bipartisan_thesis = r.str("bipartisan_thesis", "");
    e.broker_mode = r.en<core::BrokerType>("broker_mode", core::BrokerType::Paper);
    Bounds slip;
    slip.ge = 0.0;
    slip.le = 5.0;
    e.slippage_limit_pct = r.dec<Ratio>("slippage_limit_pct", e.slippage_limit_pct, slip);
    const Json* cs = r.raw("constituents");
    if (cs != nullptr) {
        if (!cs->is_array()) r.fail("constituents", "input should be a valid list");
        std::size_t i = 0;
        for (const auto& c : *cs) {
            e.constituents.push_back(
                decode_constituent(c, ConstituentKind::CustomEtf, "CustomETF.constituents[" + std::to_string(i++) + "]"));
        }
    }
    Bounds positive;
    positive.gt = 0.0;
    e.base_nav = r.dec<Px>("base_nav", e.base_nav, positive);
    if (!e.base_nav.is_positive()) r.fail("base_nav", "rounds to 0 at 1e-4 precision (must stay > 0)");
    e.base_prices = dict_of<Px>(r, "base_prices", [](const Json& v, const std::string& c) {
        return Px::from_raw(number_to_raw(v, Px::kDecimals, {}, c));
    });
    e.base_prices_date = r.str("base_prices_date", "");
    const auto as_str = [](const Json& v, const std::string& c) {
        if (!v.is_string()) throw CodecError(c + ": input should be a valid string");
        return v.get<std::string>();
    };
    e.base_prices_dates = dict_of<std::string>(r, "base_prices_dates", as_str);
    e.base_prices_sources = dict_of<std::string>(r, "base_prices_sources", as_str);
    e.base_prices_date_inferred = r.boolean("base_prices_date_inferred", false);
    e.realized_pnl_usd = r.dec<Money>("realized_pnl_usd", Money{});
    e.fees_paid_usd = r.dec<Money>("fees_paid_usd", Money{});
    e.idempotency_key = r.opt_str("idempotency_key");
    e.created_at = r.str("created_at", "");
    e.updated_at = r.str("updated_at", "");
    return e;
}

Json encode_custom_etf(const CustomEtf& e) {
    Writer w;
    w.str("id", e.id).str("ticker", e.ticker).str("name", e.name).str("theme_id", e.theme_id);
    w.str("theme_label", e.theme_label).str("bipartisan_thesis", e.bipartisan_thesis);
    w.en("broker_mode", e.broker_mode).dec("slippage_limit_pct", e.slippage_limit_pct);
    Json cs = Json::array();
    for (const auto& c : e.constituents) cs.push_back(encode_constituent(c));
    w.value("constituents", std::move(cs)).dec("base_nav", e.base_nav);
    Json bp = Json::object();
    for (const auto& [k, v] : e.base_prices) bp[k] = raw_to_json(v.raw(), Px::kDecimals);
    w.value("base_prices", std::move(bp)).str("base_prices_date", e.base_prices_date);
    Json bd = Json::object();
    for (const auto& [k, v] : e.base_prices_dates) bd[k] = v;
    Json bs = Json::object();
    for (const auto& [k, v] : e.base_prices_sources) bs[k] = v;
    w.value("base_prices_dates", std::move(bd)).value("base_prices_sources", std::move(bs));
    w.boolean("base_prices_date_inferred", e.base_prices_date_inferred).dec("realized_pnl_usd", e.realized_pnl_usd);
    w.dec("fees_paid_usd", e.fees_paid_usd).opt_str("idempotency_key", e.idempotency_key);
    w.str("created_at", e.created_at).str("updated_at", e.updated_at);
    return w.take();
}

CustomEtf custom_etf_from_text(std::string_view text) { return decode_custom_etf(parse_json(text)); }
std::string custom_etf_to_text(const CustomEtf& e) { return dump_json(owner_ledger_json(e)); }

}  // namespace gt::storage::codec
