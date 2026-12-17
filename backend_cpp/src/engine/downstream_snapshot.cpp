#include "engine/downstream_snapshot.hpp"

#include "engine/reverse_snapshot.hpp"
#include "engine/tentative_price.hpp"
#include "storage/owner_ledger.hpp"

namespace gt::engine {
namespace {
namespace codec = storage::codec;
using Order = storage::OrderRecord;
using Settings = storage::AppSettings;
using Scope = storage::LedgerDb::OwnerFillScope;

[[noreturn]] void changed() {
    throw EngineError("人工核對後的關聯委託、成交或持倉已變動，無法安全沖銷，未更動帳款。");
}

Json fee_settings(const Settings& s) {
    // Use the codec's fixed-point representation, including all sell-side rates.
    return Json{{"monthly_fee_cap_usd", money_json(s.monthly_fee_cap_usd)},
                {"fee_rate_pct", codec::raw_to_json(s.fee_rate_pct.raw(), Ratio::kDecimals)},
                {"overflow_fee_rate_pct", codec::raw_to_json(s.overflow_fee_rate_pct.raw(), Ratio::kDecimals)},
                {"overflow_min_fee_usd", money_json(s.overflow_min_fee_usd)},
                {"taf_fee_per_share_usd", codec::raw_to_json(s.taf_fee_per_share_usd.raw(), Ratio::kDecimals)},
                {"taf_max_fee_usd", money_json(s.taf_max_fee_usd)},
                {"sec_fee_rate_per_million", codec::raw_to_json(s.sec_fee_rate_per_million.raw(), Ratio::kDecimals)}};
}

Settings load_settings(const Json& j) {
    Settings s;
    const auto read = [&](const char* key, auto& value) {
        using Fixed = std::remove_reference_t<decltype(value)>;
        value = Fixed::from_raw(codec::number_to_raw(j.at(key), Fixed::kDecimals, {}, key));
        if (value.is_negative()) changed();
    };
    read("monthly_fee_cap_usd", s.monthly_fee_cap_usd);
    read("fee_rate_pct", s.fee_rate_pct);
    read("overflow_fee_rate_pct", s.overflow_fee_rate_pct);
    read("overflow_min_fee_usd", s.overflow_min_fee_usd);
    read("taf_fee_per_share_usd", s.taf_fee_per_share_usd);
    read("taf_max_fee_usd", s.taf_max_fee_usd);
    read("sec_fee_rate_per_million", s.sec_fee_rate_per_million);
    return s;
}

Json order_state(EngineContext& ctx, const Order& o) {
    Json rows = Json::array();
    for (const auto& f : ctx.db().list_order_fills(o.id)) {
        rows.push_back(Json{{"id", f.id}, {"order_id", f.order_id}, {"broker_order_id", f.broker_order_id},
            {"symbol", f.symbol}, {"action", f.action}, {"created_at", f.created_at},
            {"deal_seq", f.deal_seq ? Json(*f.deal_seq) : Json(nullptr)},
            {"delta_qty", f.delta_qty.count()}, {"cum_filled_qty", f.cum_filled_qty.count()},
            {"owned_qty", f.owned_qty ? Json(f.owned_qty->count()) : Json(nullptr)}, {"excess_qty", f.excess_qty.count()},
            {"price_raw", f.fill_price.raw()}, {"gross_raw", f.notional_usd.raw()},
            {"fee_raw", f.fee_usd.raw()}, {"excess_cash_raw", f.excess_cash_delta.raw()}});
    }
    return Json{{"order", codec::order_to_text(o)}, {"fills", std::move(rows)}};
}

std::string owner_key(const Order& o) {
    if (!o.bot_id || o.leg_type == storage::LegType::Spot) return "spot:" + o.symbol;
    return (o.leg_type == storage::LegType::CustomEtf ? "etf:" : "bot:") + *o.bot_id;
}

Json owner_state(EngineContext& ctx, const std::string& key) {
    Json state = Json::object();
    const auto save = [&](const auto& owner) {
        state["data"] = owner ? Json(codec::dump_json(codec::owner_ledger_json(*owner))) : Json(nullptr);
    };
    if (key.starts_with("spot:")) {
        const auto symbol = key.substr(5);
        save(ctx.db().get_manual_position(symbol));
        auto st = ctx.db().db().prepare("SELECT id,data FROM manual_realized_pnl WHERE symbol=? ORDER BY rowid");
        st.bind_text(1, symbol);
        state["sales"] = Json::object();
        while (st.step()) state["sales"][st.col_text(0)] = st.col_text(1);
    } else if (key.starts_with("bot:")) {
        save(ctx.db().get_bot(key.substr(4)));
        const auto basis = ctx.db().get_kv("cg_lv_basis:" + key.substr(4));
        state["grid"] = basis ? Json(*basis) : Json(nullptr);
        if (const auto edit = ctx.db().get_kv("cg_edit_ckpt:" + key.substr(4))) state["grid_edit"] = *edit;
    } else if (key.starts_with("etf:")) save(ctx.db().get_custom_etf(key.substr(4)));
    else changed();
    return state;
}

void restore_owner(EngineContext& ctx, const std::string& key, const Json& prior, const Json& post) {
    const auto& data = prior.at("data");
    if (data.is_null() != post.at("data").is_null()) changed();
    if (key.starts_with("spot:")) {
        if (!data.is_null()) {
            const auto p = codec::decode_manual_position(codec::parse_json(data.get<std::string>()));
            if (p.symbol != key.substr(5)) changed();
            ctx.db().save_manual_position(p, p.updated_at);
        }
        std::vector<storage::ManualRealizedPnl> sales;
        for (const auto& [id, text] : prior.at("sales").items()) {
            if (post.at("sales").at(id) == text) continue;
            auto row = codec::decode_manual_pnl(codec::parse_json(text.get<std::string>()));
            if (row.id != id || row.symbol != key.substr(5)) changed();
            sales.push_back(std::move(row));
        }
        ctx.db().restate_manual_sales(sales);
        for (const auto& [id, text] : post.at("sales").items()) {
            if (prior.at("sales").contains(id)) continue;
            const auto row = codec::decode_manual_pnl(codec::parse_json(text.get<std::string>()));
            if (row.id != id || row.symbol != key.substr(5)) changed();
            auto undo = row;
            undo.id = new_id("mpnl-", 8);
            undo.shares_sold = Shares::of(-row.shares_sold.count());
            undo.gross_proceeds_usd = -row.gross_proceeds_usd;
            undo.fee_usd = -row.fee_usd;
            undo.realized_pnl_usd = -row.realized_pnl_usd;
            undo.created_at = ctx.now_iso();
            ctx.db().save_manual_realized_pnl(undo);
        }
    } else if (!data.is_null() && key.starts_with("bot:")) {
        const auto bot = codec::decode_bot(codec::parse_json(data.get<std::string>()));
        if (bot.id != key.substr(4)) changed();
        ctx.db().save_bot(bot, ctx.now_iso());
        if (prior.at("grid") != post.at("grid")) {
            if (prior.at("grid").is_null()) ctx.db().delete_kv("cg_lv_basis:" + bot.id);
            else ctx.db().set_kv("cg_lv_basis:" + bot.id, prior.at("grid").get<std::string>(), ctx.now_iso());
        }
        if (prior.contains("grid_edit")) ctx.db().set_kv("cg_edit_ckpt:" + bot.id, prior.at("grid_edit").get<std::string>(), ctx.now_iso());
        else if (post.contains("grid_edit")) ctx.db().delete_kv("cg_edit_ckpt:" + bot.id);
    } else if (!data.is_null() && key.starts_with("etf:")) {
        const auto etf = codec::decode_custom_etf(codec::parse_json(data.get<std::string>()));
        if (etf.id != key.substr(4)) changed();
        ctx.db().save_custom_etf(etf, ctx.now_iso());
    }
}

Json balances(EngineContext& ctx) {
    const auto pools = ctx.pools();
    return Json{{"orders", Json::object()}, {"owners", Json::object()},
                {"cash", pools.broker_cash_usd.raw()}, {"skim", pools.skimmed_cash_pool_usd.raw()},
                {"archived", ctx.db().archived_custom_etf_realized_pnl().raw()}};
}

void undo_cashflows(EngineContext& ctx, const Json& flows) {
    for (const auto& text : flows) {
        auto cf = codec::decode_cashflow(codec::parse_json(text.get<std::string>()));
        auto check = ctx.db().db().prepare("SELECT data FROM cashflow_ledger WHERE id=?");
        check.bind_text(1, cf.id);
        if (!check.step() || check.col_text(0) != text.get<std::string>()) changed();
        cf.id = new_id("cf-", 8);
        cf.created_at = ctx.now_iso();
        cf.tier_label = "人工核對沖銷（還原關聯手續費）";
        cf.shares_sold = Shares::of(-cf.shares_sold.count());
        cf.gross_proceeds_usd = -cf.gross_proceeds_usd;
        cf.fee_usd = -cf.fee_usd;
        cf.realized_profit_usd = -cf.realized_profit_usd;
        cf.principal_returned_usd = -cf.principal_returned_usd;
        cf.profit_skimmed_usd = -cf.profit_skimmed_usd;
        cf.profit_compounded_usd = -cf.profit_compounded_usd;
        ctx.db().save_ledger_entry(cf);
    }
}

std::set<std::string> restore(EngineContext& ctx, const std::string& origin, const Json& pre, const Json& post) {
    if (pre.at("orders").size() != post.at("orders").size() || pre.at("owners").size() != post.at("owners").size()) changed();
    std::set<std::string> restored, owners;
    Money fee_delta;
    for (const auto& [id, state] : post.at("orders").items()) {
        const auto current = ctx.db().get_order_by_id(id);
        if (!current || id == origin || order_state(ctx, *current) != state) changed();
        restored.insert(id);
        owners.insert(owner_key(*current));
    }
    for (const auto& [key, state] : post.at("owners").items())
        if (!owners.contains(key) || owner_state(ctx, key) != state) changed();

    for (const auto& [id, state] : pre.at("orders").items()) {
        const auto prior = codec::order_from_text(state.at("order").get<std::string>());
        const auto& after = post.at("orders").at(id);
        const auto current = codec::order_from_text(after.at("order").get<std::string>());
        if (prior.id != id || owner_key(prior) != owner_key(current) || prior.symbol != current.symbol ||
            prior.action != current.action || prior.notional_usd != current.notional_usd ||
            prior.filled_quantity != current.filled_quantity || state.at("fills").size() != after.at("fills").size()) changed();
        fee_delta += current.booked_fee_usd - prior.booked_fee_usd;
        for (std::size_t i = 0; i < state.at("fills").size(); ++i) {
            auto row = state.at("fills").at(i);
            const auto& now = after.at("fills").at(i);
            const auto fee = Money::from_raw(row.at("fee_raw").get<std::int64_t>());
            row["fee_raw"] = now.at("fee_raw");
            row["excess_cash_raw"] = now.at("excess_cash_raw");
            if (row != now || fee.is_negative()) changed();
            if (fee.raw() != now.at("fee_raw") && !ctx.db().update_order_fill_amounts(row.at("id").get<std::string>(),
                Px::from_raw(row.at("price_raw").get<std::int64_t>()), Money::from_raw(row.at("gross_raw").get<std::int64_t>()), fee)) changed();
        }
        if (order_state(ctx, prior) != state || !booked_fills_match(prior, ctx.db().list_order_fills(id))) changed();
        ctx.db().save_order(prior);
    }
    for (const auto& [key, state] : pre.at("owners").items()) restore_owner(ctx, key, state, post.at("owners").at(key));
    undo_cashflows(ctx, post.at("cashflows"));
    const auto undo = [&](const char* k) {
        return Money::from_raw(pre.at(k).get<std::int64_t>()) - Money::from_raw(post.at(k).get<std::int64_t>());
    };
    if (undo("cash") + undo("skim") != fee_delta) changed();
    if (!undo("archived").is_zero()) ctx.db().add_archived_custom_etf_realized_pnl(undo("archived"), ctx.now_iso());
    auto pools = ctx.pools();
    pools.broker_cash_usd += undo("cash");
    pools.skimmed_cash_pool_usd += undo("skim");
    if (pools.skimmed_cash_pool_usd.is_negative()) changed();
    if (!restored.empty()) ctx.save_pools(pools);
    return restored;
}
}  // namespace

Json related_order_snapshot(EngineContext& ctx, const Order& order) {
    return order_state(ctx, order);
}

void save_us_fee_settings(EngineContext& ctx, const storage::OrderFill& fill, const Settings& settings) {
    const auto key = "order_us_fee_settings:" + fill.order_id;
    const auto data = codec::dump_json(fee_settings(settings));
    if (fill.delta_qty == fill.cum_filled_qty && !ctx.db().get_kv(key))
        ctx.db().set_kv(key, data, ctx.now_iso());
    ctx.db().set_kv("fill_us_fee_settings:" + fill.id, data, ctx.now_iso());
}

std::optional<Settings> booked_us_fee_settings(EngineContext& ctx, const std::string& id, bool per_fill) {
    auto raw = ctx.db().get_kv((per_fill ? "fill_us_fee_settings:" : "order_us_fee_settings:") + id);
    if (!raw) {
        // Python persists the same seven decimal fields per fill only. A missing
        // C++ order version still fails strict replay without that evidence.
        if (per_fill) raw = ctx.db().get_kv("us_fee_settings:" + id);
        else {
            const auto rows = ctx.db().list_order_fills(id);
            if (!rows.empty()) raw = ctx.db().get_kv("us_fee_settings:" + rows.front().id);
        }
    }
    if (!raw) return std::nullopt;
    try {
        return load_settings(codec::parse_json(*raw));
    } catch (const std::exception&) {
        throw EngineError("委託的歷史美股費率資料損毀，無法安全重算手續費。");
    }
}

bool same_us_fee_settings(const Settings& a, const Settings& b) {
    return fee_settings(a) == fee_settings(b);
}

void remember_downstream(EngineContext& ctx, const Order& order, Json& before) {
    auto& orders = before.at("orders");
    const auto key = owner_key(order);
    auto& owners = before.at("owners");
    if (!owners.contains(key)) owners[key] = owner_state(ctx, key);
    if (!orders.contains(order.id)) orders[order.id] = order_state(ctx, order);
    if (order.action != core::Action::Buy) return;
    // Repricing a purchase may also restate realized profit on any later exit.
    const auto scope = key.starts_with("spot:") ? Scope::ManualSpot :
        key.starts_with("etf:") ? Scope::CustomEtf : Scope::RegularBot;
    for (const auto& row : ctx.db().list_owner_fills_chronological(order.symbol, order.bot_id, order.cycle_count, scope)) {
        if (row.action != "SELL" || orders.contains(row.order_id)) continue;
        const auto sell = ctx.db().get_order_by_id(row.order_id);
        if (sell) orders[row.order_id] = order_state(ctx, *sell);
    }
}

void snapshot_fee_cascade(EngineContext& ctx, const std::string& origin, const UsFeeHistory& history,
                          const Settings& settings, Json& snapshot) {
    if (ctx.profile().tw()) return;
    snapshot["fee_settings_snapshot"] = fee_settings(settings);
    auto pre = balances(ctx);
    const auto start = ctx.db().max_ledger_rowid();
    cascade_us_fees(ctx, origin, history, settings, &pre);
    auto post = balances(ctx);
    post["cashflows"] = Json::array();
    for (const auto& flow : ctx.db().list_ledger_after_rowid(start))
        post["cashflows"].push_back(codec::dump_json(codec::encode_cashflow(flow)));
    std::vector<std::string> unchanged;
    for (const auto& [id, prior] : pre.at("orders").items()) {
        auto now = order_state(ctx, ctx.db().get_order_by_id(id).value());
        if (now == prior) unchanged.push_back(id);
        else post["orders"][id] = std::move(now);
    }
    for (const auto& id : unchanged) pre["orders"].erase(id);
    for (const auto& [key, state] : pre.at("owners").items()) post["owners"][key] = owner_state(ctx, key);
    snapshot["pre_downstream"] = std::move(pre);
    snapshot["post_downstream"] = std::move(post);
}

void reverse_fee_cascade(EngineContext& ctx, const Order& origin, Shares pre_filled,
                         const std::vector<storage::OrderFill>& executions, const Json& snap) {
    try {
        const bool exact = snap.contains("fee_settings_snapshot");
        if (exact != snap.contains("pre_downstream") || exact != snap.contains("post_downstream")) changed();
        const auto history = us_fee_history(ctx, executions);
        const auto gross = reversal_fill_gross(executions, pre_filled, snap);
        if (!exact) {
            // Old snapshots can still be undone if no other execution's quota could change.
            for (const auto& [month, rows] : history) {
                Money shift;
                for (const auto& row : rows) {
                    if (const auto it = gross.find(row.fill_id); it != gross.end()) shift += it->second - row.gross;
                    else if (!shift.is_zero() && row.order_id != origin.id && row.gross.is_positive())
                        throw EngineError("舊版快照缺少核對當時的費率，無法確認後續成交費用，未沖銷。");
                }
            }
            return;
        }
        const auto settings = load_settings(snap.at("fee_settings_snapshot"));
        const auto restored = restore(ctx, origin.id, snap.at("pre_downstream"), snap.at("post_downstream"));
        // The snapshot restores owner balances, but intervening fills may have changed quota.
        cascade_us_fees_for_reversal(ctx, origin.id, history, settings, gross, restored);
    } catch (const Json::exception&) {
        changed();
    }
}

}  // namespace gt::engine
