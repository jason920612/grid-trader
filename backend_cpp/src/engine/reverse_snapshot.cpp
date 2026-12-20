#include "storage/owner_ledger.hpp"
#include "storage/fill_attribution.hpp"
#include "engine/reverse_snapshot.hpp"

#include "storage/codec_bot.hpp"
#include "storage/codec_etf.hpp"
#include "storage/codec_order.hpp"

#include <algorithm>
#include <map>
#include <set>

namespace gt::engine {
namespace {
namespace codec = storage::codec;

[[noreturn]] void incomplete() {
    throw EngineError("補登快照缺少必要欄位或格式異常，未沖銷。請核對成交明細與帳本。");
}
[[noreturn]] void imbalance() {
    throw EngineError("補登快照的本金、費用、持倉成本或損益與帳本不符，未沖銷。請核對成交明細與帳本。");
}

Money amount(const Json& row, const char* name, bool required = true) {
    if (!row.contains(name) || row.at(name).is_null()) {
        if (required) incomplete();
        return {};
    }
    const auto& value = row.at(name);
    if (!value.is_number()) incomplete();
    return Money::from_raw(codec::number_to_raw(value, Money::kDecimals, {}, name));
}

Money cents(const Json& row, const char* name) {
    const Money value = amount(row, name);
    if (value != r2(value)) imbalance();
    return value;
}

// A decoder can fill absent numeric fields with defaults. Require the original nested
// values, including zero amounts on constituent, grid, basket and cashflow rows.
void require_numbers(const Json& raw, const Json& model) {
    if (model.is_object()) {
        if (!raw.is_object()) incomplete();
        for (const auto& [key, value] : model.items()) {
            if (!value.is_number() && !value.is_object() && !value.is_array()) continue;
            if (!raw.contains(key)) incomplete();
            require_numbers(raw.at(key), value);
        }
    } else if (model.is_array()) {
        if (!raw.is_array() || raw.size() != model.size()) incomplete();
        for (std::size_t i = 0; i < model.size(); ++i) require_numbers(raw[i], model[i]);
    } else if (model.is_number() && !raw.is_number()) incomplete();
}

struct OwnerAmounts {
    Money basis, realized, skimmed, fees;
    Shares shares;
    Money principal;
    bool explicit_principal{false};
};

template<class T>
Money principal(const T& owner) {
    const auto value = held_gross(owner);
    if (owner.pure_cost && (*owner.pure_cost != value || value.is_negative() || value != r2(value) ||
                            value > owner.total_cost_basis)) imbalance();
    return value;
}

OwnerAmounts constituent_amounts(const storage::OrderRecord& order,
                                  const std::vector<storage::EtfConstituent>& rows, Money skim) {
    for (const auto& c : rows) {
        if (c.symbol == order.symbol)
            return {c.total_cost_basis, c.realized_pnl_usd, skim, c.fees_paid_usd, c.shares, principal(c), c.pure_cost.has_value()};
    }
    incomplete();
}

OwnerAmounts owner_amounts(const storage::OrderRecord& order, const Json& snap, bool before) {
    if (!order.bot_id || order.leg_type == storage::LegType::Spot) {
        const auto& row = snap.at(before ? "pre_manual_pos_json" : "post_manual_pos_json");
        if (row.is_null()) {
            if (before && !amount(snap, "pre_manual_avg_cost").is_zero()) imbalance();
            return {};
        }
        const auto pos = codec::decode_manual_position(row);
        require_numbers(row, codec::owner_ledger_json(pos));
        if (pos.symbol != order.symbol) incomplete();
        if (before && amount(snap, "pre_manual_avg_cost") != amount(row, "avg_cost")) imbalance();
        return {pos.total_cost_basis, pos.realized_pnl_usd, {}, {}, pos.shares, principal(pos), pos.pure_cost.has_value()};
    }
    if (order.leg_type == storage::LegType::CustomEtf) {
        const auto& row = snap.at(before ? "pre_etf_json" : "post_etf_json");
        const auto etf = codec::decode_custom_etf(row);
        require_numbers(row, codec::owner_ledger_json(etf));
        if (etf.id != *order.bot_id) incomplete();
        return constituent_amounts(order, etf.constituents, {});
    }
    const auto& row = snap.at(before ? "pre_bot_json" : "post_bot_json");
    const auto bot = codec::decode_bot(row);
    require_numbers(row, codec::owner_ledger_json(bot));
    if (bot.id != *order.bot_id) incomplete();
    if (bot.custom_etf_id) return constituent_amounts(order, bot.etf_constituents, bot.skimmed_profit_usd);
    return {bot.total_cost_basis, bot.realized_profit_usd, bot.skimmed_profit_usd, bot.fees_paid_usd,
            bot.total_shares, principal(bot), bot.pure_cost.has_value()};
}

Money classic_remaining(const storage::OrderRecord& order, const Json& snap, const OwnerAmounts& pre, Shares sold) {
    const auto a = codec::decode_bot(snap.at("pre_bot_json"));
    const auto b = codec::decode_bot(snap.at("post_bot_json"));
    if (!a.classic_grid || !b.classic_grid || sold >= pre.shares) return gross_after_sale(pre.principal, pre.shares, sold);
    const auto& levels = a.classic_grid->levels;
    if (levels.size() != b.classic_grid->levels.size()) incomplete();
    const auto& raw = snap.at("pre_kv").at("cg_lv_basis:" + *order.bot_id);
    const auto basis = raw.is_null() ? Json::object() : codec::parse_json(raw.get<std::string>());
    Money released;
    for (std::size_t i = 0; i < levels.size(); ++i) {
        const auto& lv = levels[i];
        const auto take = lv.holding_shares - b.classic_grid->levels[i].holding_shares;
        if (take.count() < 0 || take > sold) imbalance();
        if (!take.is_positive()) continue;
        const auto key = std::to_string(i);
        auto gross = notional_2dp(lv.entry_price, lv.holding_shares);
        if (basis.contains(key)) {
            const auto value = core::parse_money(basis.at(key).get_ref<const std::string&>());
            if (!value || value->is_negative() || *value != r2(*value)) incomplete();
            gross = *value;
        }
        released += mul_frac_2dp(gross, take.count(), lv.holding_shares.count());
        sold = sold - take;
    }
    return max_money(gross_after_sale(pre.principal, pre.shares, sold) - released, Money{});
}

void check_principal(const storage::OrderRecord& order, const Json& snap, const ReversalDeltas& d,
                     const OwnerAmounts& pre, const OwnerAmounts& post, Shares owned) {
    const bool current = snap.contains("revision_id");
    if (current && (cents(snap, "opening_principal") != pre.principal ||
                    cents(snap, "closing_principal") != post.principal ||
                    snap.at("opening_principal_explicit") != pre.explicit_principal ||
                    snap.at("closing_principal_explicit") != post.explicit_principal)) imbalance();
    if (!current && !pre.explicit_principal && !post.explicit_principal) return;
    Money expected;
    if (order.action == core::Action::Buy) {
        const auto gross = owned.is_positive() ? (snap.contains("execution_gross") ? cents(snap, "execution_gross") : d.gross) : Money{};
        const auto correction = current ? cents(snap, "correction_held_gross_delta") : d.gross - gross;
        if (snap.value("fee_only_manual", false) && !correction.is_zero()) imbalance();
        expected = pre.principal + gross + correction;
    } else {
        expected = snap.contains("post_cg_lv_basis") && order.bot_id
            ? classic_remaining(order, snap, pre, owned) : gross_after_sale(pre.principal, pre.shares, owned);
    }
    if (post.principal != expected) imbalance();
}

void check_etf_bot_history(const storage::OrderRecord& order, const Json& snap,
                           const OwnerAmounts& pre, const OwnerAmounts& post) {
    const auto before = codec::decode_bot(snap.at("pre_bot_json"));
    if (!before.custom_etf_id) return;
    const auto after = codec::decode_bot(snap.at("post_bot_json"));
    if (before.custom_etf_id != after.custom_etf_id || before.etf_constituents.size() != after.etf_constituents.size() ||
        before.pure_cost != after.pure_cost ||
        after.total_shares.count() - before.total_shares.count() != post.shares.count() - pre.shares.count() ||
        after.total_cost_basis - before.total_cost_basis != post.basis - pre.basis ||
        after.fees_paid_usd - before.fees_paid_usd != post.fees - pre.fees ||
        after.realized_profit_usd - before.realized_profit_usd != post.realized - pre.realized) imbalance();
    std::set<std::string> seen;
    for (std::size_t i = 0; i < before.etf_constituents.size(); ++i) {
        const auto& a = before.etf_constituents[i];
        const auto& b = after.etf_constituents[i];
        if (a.symbol != b.symbol || !seen.insert(a.symbol).second) imbalance();
        if (a.symbol == order.symbol) continue;
        if (a.pure_cost != b.pure_cost || a.shares != b.shares || a.total_cost_basis != b.total_cost_basis ||
            a.avg_cost != b.avg_cost || a.fees_paid_usd != b.fees_paid_usd || a.realized_pnl_usd != b.realized_pnl_usd)
            imbalance();
    }
}

void check_owner(const storage::OrderRecord& order, const Json& snap, ReversalDeltas& d) {
    const bool manual = !order.bot_id || order.leg_type == storage::LegType::Spot;
    const bool buy = order.action == core::Action::Buy;
    const auto pre = owner_amounts(order, snap, true);
    const auto post = owner_amounts(order, snap, false);
    if (!manual && order.leg_type != storage::LegType::CustomEtf)
        check_etf_bot_history(order, snap, pre, post);
    Money correction_fee, correction_gross;
    Money related_real, related_skim, recorded_real, recorded_skim, excess, excess_fee;
    std::set<std::string> seen;
    const auto& sells = snap.at("affected_sell_orders");
    if (!sells.is_array() || ((!buy || (manual && !snap.contains("restated_sales"))) && !sells.empty())) incomplete();
    for (const auto& item : sells) {
        const auto id = item.at("id").get<std::string>();
        if (id.empty() || id == order.id || !seen.insert(id).second) incomplete();
        related_real = related_real + (cents(item, "post_realized") - cents(item, "pre_realized"));
        related_skim = related_skim + (cents(item, "post_skimmed") - cents(item, "pre_skimmed"));
    }
    for (const auto* name : {"recorded_cashflows", "correction_cashflows"}) {
        const auto& rows = snap.at(name);
        if (!rows.is_array()) incomplete();
        for (const auto& item : rows) {
            const auto cf = codec::decode_cashflow(item);
            require_numbers(item, codec::encode_cashflow(cf));
            if (std::string_view(name) != "recorded_cashflows") continue;
            if (!buy && cf.tier_label == "超額賣出校正") {
                if (cf.symbol != order.symbol || cf.shares_sold.count() != 0 ||
                    cf.principal_returned_usd != cf.gross_proceeds_usd - cf.fee_usd ||
                    !cf.realized_profit_usd.is_zero() || !cf.profit_skimmed_usd.is_zero() ||
                    !cf.profit_compounded_usd.is_zero()) imbalance();
                correction_gross += cf.gross_proceeds_usd;
                correction_fee += cf.fee_usd;
            }
            recorded_real = recorded_real + cf.realized_profit_usd;
            recorded_skim = recorded_skim + cf.profit_skimmed_usd;
            // Excess sale proceeds without a matching position are credited as principal only.
            if (!buy && cf.shares_sold.is_positive() && cf.tier_label.find("超額賣出補帳") != std::string::npos) {
                if (cf.symbol != order.symbol || cf.principal_returned_usd != cf.gross_proceeds_usd - cf.fee_usd ||
                    !cf.realized_profit_usd.is_zero() || !cf.profit_skimmed_usd.is_zero() ||
                    !cf.profit_compounded_usd.is_zero() || cf.fee_usd.is_negative() || cf.gross_proceeds_usd.is_negative())
                    imbalance();
                d.excess_qty = core::checked_add(d.excess_qty, cf.shares_sold.count());
                d.excess_gross += cf.gross_proceeds_usd;
                excess = excess + cf.principal_returned_usd;
                excess_fee = excess_fee + cf.fee_usd;
            }
        }
    }
    const Money realized = d.broker_cash + d.skimmed_pool + (post.basis - pre.basis) - excess - (correction_gross - correction_fee);
    if (pre.shares.count() < 0 || post.shares.count() < 0 || d.qty < 0) imbalance();
    const auto owned = buy ? d.qty : std::min(pre.shares.count(), d.qty);
    const auto expected = buy ? core::checked_add(pre.shares.count(), owned) : pre.shares.count() - owned;
    if (post.shares.count() != expected) imbalance();
    check_principal(order, snap, d, pre, post, Shares::of(owned));
    if (d.excess_qty != d.qty - owned) imbalance();
    if (d.excess_qty > 0) {
        if (d.qty <= 0 || d.excess_qty != d.qty - owned) imbalance();
        const Money gross = snap.contains("execution_gross") ? cents(snap, "execution_gross") : d.gross;
        const Money fee = snap.contains("execution_fee") ? cents(snap, "execution_fee") : d.fee;
        if (d.excess_gross != mul_frac_2dp(gross, d.excess_qty, d.qty) ||
            excess_fee != mul_frac_2dp(fee, d.excess_qty, d.qty)) imbalance();
    }
    d.excess_gross += correction_gross;
    d.excess_fee = excess_fee + correction_fee;
    if (manual) {
        if (!sells.empty() && (!related_skim.is_zero() || related_real != realized)) imbalance();
        if (d.manual_pnl != realized || (!d.realized.is_zero() && (buy || d.realized != realized)) || !d.skimmed.is_zero() || !d.skimmed_pool.is_zero() ||
            (post.shares.is_positive() && post.realized - pre.realized != realized)) imbalance();
    } else {
        if (!d.manual_pnl.is_zero() || post.realized - pre.realized != realized ||
            post.skimmed - pre.skimmed != d.skimmed_pool || post.fees - pre.fees != d.fee - d.excess_fee ||
            d.realized + related_real != realized || d.skimmed + related_skim != d.skimmed_pool ||
            recorded_real != realized || recorded_skim != d.skimmed_pool) imbalance();
    }
}

void check_prior_value(const Json& pre, bool strict) {
    const auto before = pre.at("filled_quantity").get<std::int64_t>();
    if (before < 0) imbalance();
    const auto prior = before > 0 ? r2(amount(pre, "notional_usd")) : Money{};
    const Money cumulative = amount(pre, "cum_filled_value_usd", strict || before > 0);
    if (before == 0) {
        if (!cumulative.is_zero()) imbalance();
    } else {
        const auto implied = core::checked_mul(amount(pre, "fill_price").raw(), before);
        // Four-decimal average and aggregate are independently rounded. The booked
        // gross is rounded directly to cents, so at most half a cent can differ.
        if (!cumulative.is_positive() || !prior.is_positive() ||
            abs_money(cumulative - Money::from_raw(implied)).raw() > before / 2 + before % 2 ||
            abs_money(cumulative - prior).raw() > 50) imbalance();
    }
}

void check_bookings(const storage::OrderRecord& order, const Json& snap, ReversalDeltas& d) {
    const auto& pre = snap.at("pre_order");
    const auto& post = snap.at("post_order");
    const auto before = pre.at("filled_quantity").get<std::int64_t>();
    if (before < 0 || before > order.filled_quantity.count() || order.filled_quantity.count() - before != d.qty ||
        (snap.value("price_only_manual", false) != (d.qty == 0))) imbalance();
    const Money prior = cents(pre, "booked_notional_usd"), current = cents(post, "booked_notional_usd");
    if (prior != (before > 0 ? r2(amount(pre, "notional_usd")) : Money{}) ||
        current != r2(order.notional_usd) || post.at("tentative_fill_price").get<bool>() != order.tentative_fill_price ||
        pre.at("tentative_fill_price").get<bool>() != snap.value("pre_tentative_fill_price", false)) imbalance();
    (void)amount(pre, "notional_usd");
    const Money pre_fee = amount(pre, "fee_usd");
    if (before > 0 && r2(pre_fee) != cents(pre, "booked_fee_usd")) imbalance();
    (void)amount(snap, "pre_manual_avg_cost");
    if (before > 0 && !amount(pre, "fill_price").is_positive()) incomplete();
    if (!amount(snap, "manual_fill_price").is_positive()) incomplete();
    const auto& rows = snap.at("pre_order_fills");
    if (!rows.is_array()) incomplete();
    Money gross_sum, fee_sum;
    std::int64_t quantity = 0;
    for (const auto& f : rows) {
        if (!amount(f, "fill_price").is_positive() || cents(f, "notional_usd").is_negative() ||
            cents(f, "fee_usd").is_negative()) incomplete();
        if (!f.at("delta_qty").is_number_integer() || !f.at("cum_filled_qty").is_number_integer() ||
            f.at("delta_qty").get<std::int64_t>() <= 0 || f.at("order_id") != order.id ||
            f.at("symbol") != order.symbol || f.at("action") != std::string(core::to_string(order.action))) incomplete();
        quantity = core::checked_add(quantity, f.at("delta_qty").get<std::int64_t>());
        if (quantity != f.at("cum_filled_qty").get<std::int64_t>()) imbalance();
        gross_sum += cents(f, "notional_usd");
        fee_sum += cents(f, "fee_usd");
    }
    if (quantity != before || gross_sum != prior || fee_sum != cents(pre, "booked_fee_usd")) imbalance();
    // Round each side exactly as in the fill transaction. Never round the difference of cumulative values.
    const Money gross = r2(current - prior);
    const Money cash = order.action == core::Action::Buy ? -(gross + d.fee) : gross - d.fee;
    if (d.gross != gross || cents(post, "booked_fee_usd") - cents(pre, "booked_fee_usd") != d.fee ||
        cents(post, "booked_realized_profit_usd") - cents(pre, "booked_realized_profit_usd") != d.realized ||
        cents(post, "booked_skimmed_profit_usd") - cents(pre, "booked_skimmed_profit_usd") != d.skimmed ||
        d.broker_cash + d.skimmed_pool != cash) imbalance();
    check_owner(order, snap, d);
}
}  // namespace

bool allowed_v3_pre_kv_key(const std::string& k, const storage::OrderRecord& o) {
    if (k == "order_us_fee_settings:" + o.id || k == "evidence_pending:" + o.id || k == "price_conflict:" + o.id || k == "deals_gross_pending:" + o.id ||
        k == "confirmed_fill_prefix:" + o.id || k == "confirmed_fill_prefix_cum:" + o.id ||
        k == "cancel_observed_qty:" + o.id || k == "cancel_observed_qty_e8:" + o.id ||
        k == "identity_conflict:" + o.id ||
        k == "cg_init_alloc:" + o.id || k == "cg_init_fills:" + o.id ||
        k == "cg_sell_alloc:" + o.id || k == "cg_sell_fills:" + o.id) return true;
    return o.bot_id && !o.bot_id->empty() && k == "cg_lv_basis:" + *o.bot_id;
}

std::map<std::string, Money> reversal_fill_gross(const std::vector<storage::OrderFill>& rows,
                                                 Shares pre_filled, const Json& snap) {
    std::map<std::string, Money> restored;
    const auto prior = snap.find("pre_order_fills");
    const bool exact = prior != snap.end() && prior->is_array();
    const bool legacy = !exact && pre_filled.is_positive() && snap.value("pre_tentative_fill_price", false);
    const auto gross = legacy ? r2(amount(snap.at("pre_order"), "notional_usd")) : Money{};
    Money previous;
    for (const auto& row : rows) {
        if (row.cum_filled_qty > pre_filled) restored.emplace(row.id, Money{});
        else if (legacy) {
            // Mirror the proportional cumulative rounding in the pre-v3 restoration path.
            const auto cumulative = mul_frac_2dp(gross, row.cum_filled_qty.count(), pre_filled.count());
            restored.emplace(row.id, cumulative - previous);
            previous = cumulative;
        } else restored.emplace(row.id, row.notional_usd);
    }
    if (exact) {
        for (const auto& row : *prior) {
            if (!row.contains("id") || !row.at("id").is_string()) continue;
            // A snapshot must never rewrite another order's quota.
            const auto it = restored.find(row.at("id").get_ref<const std::string&>());
            if (it != restored.end()) it->second = amount(row, "notional_usd");
        }
    }
    return restored;
}

void capture_reversal_principal(const storage::OrderRecord& order, Json& snap, Money correction) {
    const auto pre = owner_amounts(order, snap, true);
    const auto post = owner_amounts(order, snap, false);
    snap["opening_principal"] = money_json(pre.principal);
    snap["closing_principal"] = money_json(post.principal);
    snap["opening_principal_explicit"] = pre.explicit_principal;
    snap["closing_principal_explicit"] = post.explicit_principal;
    snap["correction_held_gross_delta"] = money_json(correction);
}

void check_fill_attribution(const storage::OrderRecord& order, const Json& snap,
                            const std::vector<storage::OrderFill>& fills, const ReversalDeltas& d) {
    try {
        if (!snap.contains("revision_id")) return;
        const auto& prior = snap.at("pre_order_fills");
        if (fills.size() != prior.size() + (d.qty > 0 ? 1 : 0)) imbalance();
        Money gross, fee;
        for (std::size_t i = 0; i < fills.size(); ++i) {
            const auto& f = fills[i];
            if (f.symbol != order.symbol || f.action != core::to_string(order.action) || !storage::valid_attribution(f)) imbalance();
            const auto portion = [&](Money value) { return storage::excess_part(value, f.excess_qty, f.delta_qty); };
            gross += portion(f.notional_usd);
            fee += portion(f.fee_usd);
            if (i < prior.size()) {
                const auto& raw = prior.at(i);
                if (raw.at("id") != f.id || raw.at("excess_qty") != f.excess_qty.count() ||
                    raw.at("owned_qty") != (f.owned_qty ? Json(f.owned_qty->count()) : Json(nullptr))) imbalance();
                const Money g = portion(cents(raw, "notional_usd")), cost = portion(cents(raw, "fee_usd"));
                if (g - cost != cents(raw, "excess_cash_delta")) imbalance();
                gross -= g;
                fee -= cost;
            } else if (snap.at("execution_symbol") != f.symbol || snap.at("owned_qty") != d.qty - d.excess_qty ||
                       snap.at("excess_qty") != d.excess_qty || d.excess_qty != f.excess_qty.count() ||
                       (order.action == core::Action::Sell && !f.owned_qty) ||
                       cents(snap, "excess_cash_delta") != f.excess_cash_delta) imbalance();
        }
        if (gross != d.excess_gross || fee != d.excess_fee) imbalance();
    } catch (const Json::exception&) {
        incomplete();
    }
}

std::int64_t reversal_version(const Json& snap) {
    if (!snap.is_object() || !snap.contains("version") || !snap.at("version").is_number_integer()) incomplete();
    const auto version = snap.at("version").get<std::int64_t>();
    if (version < 1 || version > 3) incomplete();
    return version;
}

void check_reversal_allocations(const storage::OrderRecord& order, const Json& kv, const Json& fills, Shares before) {
    try {
        // Inspect the proposed values directly. Loading current KV after restoring some of
        // the rows would allow a bad late allocation to run earlier UPDATE triggers.
        const auto read = [&](const std::string& key) {
            if (!kv.contains(key) || kv.at(key).is_null()) return Json::object();
            Json value = codec::parse_json(kv.at(key).get<std::string>());
            if (!value.is_object()) incomplete();
            return value;
        };
        const auto index = [](const std::string& key) {
            const auto value = std::stoll(key);
            if (value < 0 || std::to_string(value) != key) incomplete();
            return value;
        };
        using Levels = std::map<std::int64_t, std::int64_t>;
        const auto accumulate = [&](const Json& obj, Levels& levels) {
            if (!obj.is_object()) incomplete();
            std::int64_t total = 0;
            for (const auto& [key, value] : obj.items()) {
                if (!value.is_number_integer() || value.get<std::int64_t>() <= 0) incomplete();
                const auto q = value.get<std::int64_t>();
                total = core::checked_add(total, q);
                auto& count = levels[index(key)];
                count = core::checked_add(count, q);
            }
            return total;
        };
        std::map<std::int64_t, std::int64_t> chunks;
        for (const auto& row : fills)
            chunks.emplace(row.at("cum_filled_qty").get<std::int64_t>(), row.at("delta_qty").get<std::int64_t>());
        const auto confirmed = kv.find("confirmed_fill_prefix:" + order.id);
        if (confirmed != kv.end() && !confirmed->is_null() &&
            !chunks.contains(index(confirmed->get<std::string>()))) imbalance();
        const auto confirmed_cum = kv.find("confirmed_fill_prefix_cum:" + order.id);
        if (confirmed_cum != kv.end() && !confirmed_cum->is_null()) {
            if (confirmed == kv.end() || confirmed->is_null()) imbalance();
            (void)index(confirmed_cum->get<std::string>());
        }
        if (order.bot_id) {
            const auto basis = read("cg_lv_basis:" + *order.bot_id);
            for (const auto& [level, raw] : basis.items()) {
                (void)index(level);
                if (!raw.is_string()) incomplete();
                const auto cost = core::parse_money(raw.get_ref<const std::string&>());
                if (!cost || cost->is_negative() || *cost != r2(*cost)) incomplete();
            }
        }
        for (const bool buy : {true, false}) {
            const std::string prefix = buy ? "cg_init_" : "cg_sell_";
            Levels planned, assigned;
            const auto allocated = accumulate(read(prefix + "alloc:" + order.id), planned);
            if (allocated > before.count() || (buy && allocated && allocated != before.count())) imbalance();
            const auto parts = read(prefix + "fills:" + order.id);
            std::int64_t total = 0;
            for (const auto& [key, item] : parts.items()) {
                const auto it = chunks.find(index(key));
                const auto q = accumulate(item, assigned);
                if (it == chunks.end() || q > it->second || (buy && q != it->second)) imbalance();
                total = core::checked_add(total, q);
            }
            if (total > before.count() || (buy && total && !allocated && total != before.count())) imbalance();
            if (!allocated) continue;
            for (const auto& [idx, q] : assigned) {
                if (planned[idx] < q) imbalance();
                planned[idx] -= q;
            }
            if (buy && !parts.empty() && chunks.size() > parts.size() + 1 &&
                std::count_if(planned.begin(), planned.end(), [](const auto& l) { return l.second > 0; }) > 1)
                imbalance();
        }
    } catch (const EngineError&) {
        throw;
    } catch (const std::exception&) {
        incomplete();
    }
}

ReversalDeltas read_reversal_deltas(const storage::OrderRecord& order, const Json& snap, bool strict) {
    try {
        const auto& post = snap.at("post_order");
        if (post.at("filled_quantity").get<std::int64_t>() != order.filled_quantity.count() ||
            amount(post, "cum_filled_value_usd", strict) != order.cum_filled_value_usd ||
            amount(post, "booked_fee_usd", strict) != order.booked_fee_usd ||
            amount(post, "booked_realized_profit_usd", strict) != order.booked_realized_profit_usd ||
            amount(post, "booked_skimmed_profit_usd", strict) != order.booked_skimmed_profit_usd)
            throw EngineError("補登後已有成交或價格校正，無法自動沖銷。請核對券商明細與庫存。");
        const auto delta = [&](const char* key) { return strict ? cents(snap, key) : r2(amount(snap, key, false)); };
        ReversalDeltas d;
        d.qty = snap.at("delta_qty").get<std::int64_t>();
        d.gross = delta("delta_gross_usd");
        d.fee = delta("delta_fee_usd");
        d.realized = delta("delta_realized_profit_usd");
        d.skimmed = delta("delta_skimmed_profit_usd");
        d.broker_cash = delta("delta_broker_cash_usd");
        d.skimmed_pool = delta("delta_skimmed_pool_usd");
        d.manual_pnl = delta("delta_manual_realized_pnl_usd");
        check_prior_value(snap.at("pre_order"), strict);
        if (strict) check_bookings(order, snap, d);
        return d;
    } catch (const EngineError&) {
        throw;
    } catch (const std::exception&) {
        incomplete();
    }
}

}  // namespace gt::engine
