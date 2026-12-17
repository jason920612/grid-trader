// Identity checks shared by the Python wire adapter and the native Shioaji transport.
#pragma once

#include "broker/shioaji_common.hpp"
#include "core/text.hpp"

namespace gt::broker {

inline std::string canonical_account_type(std::string_view raw) {
    std::string s = core::text::ascii_upper(core::text::py_strip(raw));
    constexpr std::string_view prefix = "ACCOUNTTYPE.";
    if (s.starts_with(prefix)) s.erase(0, prefix.size());
    if (s == "H" || s == "INTL" || s == "SUBBROKERAGE" || s == "US") return "H";
    if (s == "S" || s == "STOCK" || s == "TW") return "S";
    return s;
}

inline bool owns_order(const FeedJson& acct, bool tw, const std::string& account_id, const std::string& broker_id) {
    return acct.is_object() && (!account_id.empty() || !broker_id.empty()) &&
           canonical_account_type(wire_str(field(acct, "account_type"))) == (tw ? "S" : "H") &&
           (account_id.empty() || field(acct, "account_id") == account_id) &&
           (broker_id.empty() || field(acct, "broker_id") == broker_id);
}

// Zero means no proven unit. Never infer a unit from a substring of an unknown enum.
inline std::int64_t tw_lot_multiplier(std::string_view raw) {
    std::string lot = core::text::ascii_upper(core::text::py_strip(raw));
    if (lot.starts_with("ORDERLOT.") || lot.starts_with("STOCKORDERLOT.")) lot.erase(0, lot.find('.') + 1);
    if (lot == "INTRADAYODD" || lot == "ODD") return 1;
    if (lot == "COMMON" || lot == "FIXING" || lot == "BLOCKTRADE") return 1000;
    return 0;
}

inline bool reserve_exchanges_agree(const FeedJson& response, std::string_view resolved) {
    std::string exchange = core::text::ascii_upper(core::text::py_strip(resolved));
    std::vector<const FeedJson*> pending{&response};
    while (!pending.empty()) {
        const FeedJson& obj = *pending.back();
        pending.pop_back();
        const FeedJson& value = field(obj, "exchange");
        if (!value.is_null()) {
            if (!value.is_string()) return false;
            const std::string got = core::text::ascii_upper(core::text::py_strip(value.get_ref<const std::string&>()));
            if (!got.empty()) {
                if (!exchange.empty() && exchange != got) return false;
                exchange = got;
            }
        }
        for (const char* key : {"contract", "data", "info", "response"}) {
            const FeedJson& child = field(obj, key);
            if (child.is_object()) pending.push_back(&child);
        }
    }
    return exchange.empty() || exchange == "TSE" || exchange == "OTC" || exchange == "OES";
}

struct TradeDates {
    std::string day;
    std::optional<std::int64_t> utc_ms;
    bool conflict{false};
};

TradeDates parse_trade_dates(const FeedJson& order, const FeedJson& status, bool is_tw);

inline TifType market_tif(TifType tif, bool tw) {
    if (tif == TifType::Day || tif == TifType::Rod) return tw ? TifType::Rod : TifType::Day;
    return tif;
}

// Missing optional terms are allowed. Every nonempty spelling must be valid and agree with its aliases.
bool read_order_terms(const FeedJson& order, bool tw, BrokerTradeStatus& row);

inline std::string order_action_token(const FeedJson& order) {
    auto value = core::text::ascii_upper(core::text::py_strip(wire_str(field(order, "action"))));
    if (value.starts_with("ACTION.")) value.erase(0, 7);
    return value;
}

}  // namespace gt::broker
