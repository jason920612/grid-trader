// Validate native replies before normalization can replace malformed objects or order ids.
#pragma once
#include "broker/native/native_protocol.hpp"
#include "core/text.hpp"

namespace gt::broker::native {

// Native cancellation may consume several reports before the broker sees a single reply.
// Compare each original observation before a poll can inherit or replace earlier execution data.
struct CancelPrices {
    std::optional<BrokerTradeStatus> previous;
    core::Ratio highest_priced_qty{};
    bool conflict{false};

    void observe(const FeedJson& raw, bool us) {
        const auto& status = field(raw, "status");
        if (!status.is_object() || (field(status, "avg_price").is_null() && field(status, "deals").empty())) return;
        BrokerTradeStatus row;
        row.order_qty = core::Shares::of(strict_integral_qty(field(field(raw, "order"), "quantity")).value_or(0));
        // Compare in broker units (both TW prices and weighted averages are per share).
        parse_trade_deals_and_status(raw, status, std::nullopt, 1, us, wire_str(field(status, "status")), row);
        conflict |= row.price_conflict;
        if (conflict || !row.avg_fill_price || row.avg_price_is_fallback) return;
        const auto qty = row.exact_filled_qty.value_or(core::Ratio::from_units(row.filled_qty.count()));
        // A stale poll must not replace the price that corresponds to the highest observed quantity.
        if (qty < highest_priced_qty) return;
        if (previous && qty == highest_priced_qty) {
            conflict = fill_prices_conflict(*previous, row);
            if (conflict || (!previous->deals.empty() && row.deals.empty())) return;
        }
        highest_priced_qty = qty;
        previous = std::move(row);
    }
};

inline bool valid_place_echo(const FeedJson& raw, const AccountSelector& acct, bool us, const std::string& code,
                             const std::string& action, std::int64_t qty, const std::string& price_type,
                             const std::string& tif, const std::string& lot) {
    const auto& order = field(raw, "order");
    const auto& contract = field(raw, "contract");
    const auto& status = field(raw, "status");
    if (!order.is_object() || !contract.is_object() || !status.is_object() ||
        !field(status, "status").is_string() || !field(contract, "code").is_string()) return false;
    const auto state = core::text::ascii_lower(core::text::py_strip(wire_str(field(status, "status"))));
    const bool rejected = state == "failed" || state == "rejected";
    if ((!rejected || !field(order, "account").is_null()) && !trade_matches_account(raw, acct)) return false;
    if (core::text::ascii_upper(core::text::py_strip(wire_str(field(contract, "code")))) != code ||
        norm_trade_action(wire_str(field(order, "action"))) != norm_trade_action(action) ||
        strict_integral_qty(field(order, "quantity")) != qty) return false;
    const auto agrees = [](const FeedJson& v, const std::string& expected) {
        return v.is_null() || (v.is_string() && (v == "" || core::text::ascii_upper(wire_str(v)) == expected));
    };
    if ((us && (!agrees(field(order, "currency"), "USD") || !agrees(field(contract, "currency"), "USD"))) ||
        !agrees(field(order, "price_type"), price_type) || !agrees(field(order, "time_in_force"), tif) ||
        (!lot.empty() && !agrees(field(order, "order_lot"), core::text::ascii_upper(lot)))) return false;
    if (rejected && (has_any_positive_or_malformed_fill(raw) || !cancel_quantities(raw, !us, core::Ratio::from_units(qty))))
        return false;
    return !uncertain_place_evidence(normalize_trade_wire(raw, {}, us));
}

// An empty cancel POST acknowledges dispatch only. Sparse execution fields belong to the
// already resolved target and can raise its observed minimum, but can never verify cancellation.
inline bool seed_cancel_evidence(FeedJson& row, const TrackedTrade& known, const AccountSelector& acct,
                                 const std::string& resolved_id, bool us, core::Ratio& high_d, core::Ratio& high_c,
                                 CancelPrices& prices) {
    if (row.empty()) return true;
    if (field(row, "status").is_string() && !row.contains("order") &&
        (row.contains("deal_quantity") || row.contains("deals") || row.contains("cancel_quantity")))
        row = FeedJson{{"status", row}};
    for (const char* key : {"status", "order", "contract"}) {
        if (row.contains(key) && !row[key].is_object()) return false;
    }
    // FeedJson is ordered_json. Finish inserting siblings before holding any child reference.
    if (!row.contains("contract")) row["contract"] = FeedJson{{"code", known.code}};
    if (!row.contains("order")) row["order"] = FeedJson::object();
    auto& status = row["status"];
    if (status.is_null()) status = FeedJson::object();
    for (const char* key : {"deals", "deal_quantity", "cancel_quantity", "avg_price"}) {
        if (row.contains(key)) {
            if (status.contains(key) && status[key] != row[key]) {
                if (std::string_view(key) != "avg_price") return false;
                const auto inner = wire_ratio(status[key]), outer = wire_ratio(row[key]);
                if (!inner || !outer) return false;
                // Keep both observations until the target and a positive fill have been validated.
                if (inner->is_positive()) continue;
            }
            status[key] = row[key];
        }
    }
    if (!status.contains("deals") && !status.contains("deal_quantity") && !status.contains("cancel_quantity")) return true;
    auto& order = row["order"];
    if (!order.contains("id")) order["id"] = resolved_id;
    if (!order.contains("account")) order["account"] = acct.to_json();
    if (!order.contains("quantity")) order["quantity"] = core::to_string(known.order_qty);
    if (!order.contains("action")) order["action"] = known.action;
    if (!us && !order.contains("order_lot") && known.lot_mult > 0)
        order["order_lot"] = known.lot_mult == 1 ? "IntradayOdd" : "Common";
    bool bad_date = false;
    const auto day = extract_trade_exchange_day(row, us, &bad_date);
    if (bad_date || (known.trading_day_proven && !day.empty() && day != known.trading_day) ||
        raw_order_id(row) != resolved_id || !trade_matches_account(row, acct) ||
        norm_trade_action(wire_str(field(order, "action"))) != known.action ||
        core::text::ascii_upper(wire_str(field(field(row, "contract"), "code"))) != known.code ||
        (!us && tw_lot_multiplier(wire_str(field(order, "order_lot"))) != known.lot_mult)) return false;
    if (day.empty() && known.trading_day_proven) order["trade_date"] = known.trading_day;
    prices.observe(row, us);
    const auto qty = cancel_quantities(row, !us, known.order_qty);
    if (!qty) {
        // A lone POST execution may precede an initial zero counter. With multiple executions,
        // stripping the cumulative field would undo the duplicate/excess check in cancel_quantities.
        const auto& reported = field(status, "deal_quantity");
        const auto& deals = field(status, "deals");
        const bool first_execution = deals.is_array() && deals.size() == 1 && strict_exact_qty_ratio(reported) == core::Ratio{};
        for (const char* omit : {"deals", "deal_quantity"}) {
            if (std::string_view(omit) == "deal_quantity" && !reported.is_null() && !first_execution) continue;
            auto fills = row;
            fills["status"].erase("cancel_quantity");
            fills["status"].erase(omit);
            const auto evidence = cancel_quantities(fills, !us, known.order_qty);
            if (evidence && evidence->dealt > high_d) high_d = evidence->dealt;
        }
        return false;
    }
    const bool regressed = ((!field(status, "deal_quantity").is_null() || !field(status, "deals").is_null()) &&
                            qty->dealt < high_d) ||
                           (!field(status, "cancel_quantity").is_null() && qty->cancelled < high_c);
    if (qty->dealt > high_d) high_d = qty->dealt;
    if (qty->cancelled > high_c) high_c = qty->cancelled;
    return !regressed && within_qty_sum_safe(high_d, high_c, known.order_qty);
}
}  // namespace gt::broker::native
