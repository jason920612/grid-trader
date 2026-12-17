// Stage a sync response before publishing the order cache or any TW lot hints.
#pragma once

#include "broker/shioaji_identity.hpp"

#include <algorithm>

namespace gt::broker {

inline bool needs_price_poll(const BrokerTradeStatus& row) {
    return row.status == TradeStatus::PartiallyFilled && !row.trade_date_ymd.empty() &&
           row.raw_avg_fill_price && !row.price_corroborated;
}

inline bool same_dated_order(const BrokerTradeStatus& a, const BrokerTradeStatus& b) {
    return !a.identity_conflict && !b.identity_conflict && !a.trade_date_ymd.empty() &&
           a.broker_order_id == b.broker_order_id && a.trade_date_ymd == b.trade_date_ymd &&
           a.symbol == b.symbol && a.action == b.action && a.order_qty == b.order_qty;
}

struct ShioajiTradeBatch {
    std::vector<FeedJson> rows;
    std::map<std::string, std::vector<BrokerTradeStatus>> by_id;
    std::set<std::string> ambiguous;
    std::set<std::string> other_account_ids;
    bool incomplete{false};

    static std::string id_of(const FeedJson& value) {
        if (!value.is_string() && (!value.is_number_integer() || !wire_int(value))) return {};
        return std::string(core::text::py_strip(wire_str(value)));
    }

    void quarantine(const std::string& id) {
        if (id.empty()) {
            incomplete = true;
            return;
        }
        ambiguous.insert(id);
        by_id.try_emplace(id);
    }

    // A later sync can replace the previous price without increasing the cumulative quantity.
    // Match only a unique order on a proven exchange day. Broker ids can be reused across days.
    void check_prices(const decltype(by_id)& previous, const decltype(ambiguous)& prior_ambiguous) {
        for (auto& [id, current] : by_id) {
            const auto it = previous.find(id);
            if (it == previous.end() || ambiguous.contains(id) || prior_ambiguous.contains(id)) continue;
            for (auto& row : current) {
                if (row.price_conflict || row.price_corroborated) continue;
                for (const auto& prior : it->second) {
                    if (!same_dated_order(prior, row)) continue;
                    if (prior.filled_qty != row.filled_qty || prior.exact_filled_qty != row.exact_filled_qty) break;
                    // A transition verdict is local to its poll. Keep the internally consistent candidate even
                    // when that transition was blocked. An unpriced or contradictory poll cannot confirm it.
                    const bool comparable = prior.raw_avg_fill_price && row.raw_avg_fill_price;
                    if (fill_prices_conflict(prior, row) || (prior.price_conflict && !comparable)) {
                        quarantine_price_conflict(row);
                    } else if (comparable) {
                        row.price_corroborated = true;
                    }
                    break;
                }
            }
        }
    }

    // R19-01: retain at most one preceding batch of missing, dated observations. Retain
    // execution detail too, since equal averages can hide a change in individual prices.
    decltype(by_id) omitted_prices(decltype(by_id)& previous, const decltype(ambiguous)& prior_ambiguous) const {
        decltype(by_id) omitted;
        for (auto& [id, rows_before] : previous) {
            if (ambiguous.contains(id) || prior_ambiguous.contains(id)) continue;
            const auto it = by_id.find(id);
            for (auto& prior : rows_before) {
                if (prior.trade_date_ymd.empty() || !prior.raw_avg_fill_price || prior.identity_conflict) continue;
                if (it != by_id.end() && std::any_of(it->second.begin(), it->second.end(), [&](const auto& row) {
                        return row.trade_date_ymd.empty() || row.trade_date_ymd == prior.trade_date_ymd;
                    })) continue;
                omitted[id].push_back(std::move(prior));
            }
        }
        return omitted;
    }

    template <class Parse>
    void append(const FeedJson& wire, bool tw, bool allow_status_id, const std::string& account_id,
                const std::string& broker_id, Parse parse) {
        const FeedJson& trade = field(wire, "trade");
        const FeedJson& order = field(trade, "order");
        const FeedJson& status = field(trade, "status");
        const FeedJson& acct = field(order, "account");
        const std::string kind = canonical_account_type(wire_str(field(acct, "account_type")));
        const std::string aid = wire_str(field(acct, "account_id"));
        const std::string bid = wire_str(field(acct, "broker_id"));
        std::string id = id_of(field(wire, "order_id"));
        const std::string nested = id_of(field(order, "id"));
        if (id.empty()) id = nested;
        if (id.empty() && allow_status_id) id = id_of(field(status, "id"));
        if (kind == (tw ? "H" : "S") ||
            (!account_id.empty() && !aid.empty() && aid != account_id && field(acct, "account_id").is_string()) ||
            (!broker_id.empty() && !bid.empty() && bid != broker_id && field(acct, "broker_id").is_string())) {
            if (!id.empty()) other_account_ids.insert(id);
            if (!nested.empty()) other_account_ids.insert(nested);
            return;
        }
        if (id.empty() || (!nested.empty() && nested != id)) {
            quarantine(id);
            if (!nested.empty()) quarantine(nested);
            return;
        }
        std::optional<BrokerTradeStatus> row;
        try {
            row = parse(wire);
        } catch (const std::exception&) {
            quarantine(id);
            return;
        }
        const auto& state = field(wire, "status").is_null() ? field(status, "status") : field(wire, "status");
        // Overflow and negative TW quantities have already been classified by parse_trade.
        // Preserve its deal_conflict evidence instead of replacing it with a generic identity error.
        if (!row || row->broker_order_id != id || !row->has_action || row->symbol.empty() ||
            (!row->order_qty.is_positive() && !row->deal_conflict && !row->identity_conflict) ||
            (!field(order, "quantity").is_null() && !wire_int(field(order, "quantity"))) ||
            !state.is_string() || core::text::py_strip(wire_str(state)).empty() ||
            (!kind.empty() && kind != (tw ? "S" : "H")) ||
            (!status.is_null() && !status.is_object()) || (!acct.is_null() && !acct.is_object())) {
            quarantine(id);
            return;
        }
        apply_wire_quarantine_flags(wire, status, *row);
        // An unattributed terminal row must never suppress cancellation of a local order.
        if ((!account_id.empty() || !broker_id.empty() || row->price_conflict) &&
            !owns_order(acct, tw, account_id, broker_id)) {
            quarantine(id);
            return;
        }
        auto& existing = by_id[id];
        const auto day = trade_exchange_date_ymd(*row, tw);
        for (const auto& prev : existing) {
            const auto other = trade_exchange_date_ymd(prev, tw);
            if (day.empty() || other.empty() || other == day) {
                ambiguous.insert(id);
                break;
            }
        }
        existing.push_back(std::move(*row));
        rows.push_back(wire);
    }
};

}  // namespace gt::broker
