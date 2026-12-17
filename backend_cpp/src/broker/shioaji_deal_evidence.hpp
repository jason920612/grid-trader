// Execution summaries survive loss of chronological order. They can veto an average, never manufacture one.
#pragma once

#include "broker/shioaji_common.hpp"
#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"

#include <algorithm>
#include <map>
#include <set>

namespace gt::broker {

inline std::optional<std::int64_t> iso_deal_utc_ms(std::string_view text, bool is_tw) {
    return core::parse_iso8601_utc_ms(text, is_tw ? core::NaiveTz::Taipei : core::NaiveTz::RejectNaive);
}

// Plain decimal text of a numeric timestamp, empty when it is missing, blank or not a number.
inline std::string deal_ts_decimal(const FeedJson& v) {
    if (v.is_number()) return feeds::plain_decimal(v.dump()).value_or("");
    if (v.is_string()) return feeds::plain_decimal(core::text::py_strip(v.get_ref<const std::string&>())).value_or("");
    return {};
}

// Explicit epoch zero (0, 0.0, "0", "-0.0"). A missing or blank timestamp is unknown, not zero.
inline bool is_zero_deal_ts(const FeedJson& v) { return deal_ts_decimal(v) == "0"; }

// ISO-8601, or epoch s / ms / us / ns with an optional fraction ("1797517927.433") -> whole UTC milliseconds.
inline std::optional<std::int64_t> parse_deal_ts_ms(const FeedJson& v, bool is_tw) {
    if (v.is_string()) {
        if (const auto utc = iso_deal_utc_ms(core::text::py_strip(v.get_ref<const std::string&>()), is_tw)) return utc;
    }
    const std::string text = deal_ts_decimal(v);
    const auto whole = core::parse_scaled(text, 0, core::Round::Floor);
    if (!whole) return std::nullopt;
    if (*whole >= 1'000'000'000'000'000'000LL) return *whole / 1'000'000LL;  // ns
    if (*whole >= 1'000'000'000'000'000LL) return *whole / 1'000LL;          // us
    if (*whole >= 1'000'000'000'000LL) return *whole;                        // ms
    if (*whole < 1'000'000'000LL || *whole > 4'102'444'800LL) return std::nullopt;
    return core::parse_scaled(text, 3, core::Round::Floor).value();          // s
}

// A deal is identified by `seq`, else `seqno`. nullopt when both are present and disagree.
inline std::optional<std::string> deal_sequence(const FeedJson& d) {
    const std::string seq(core::text::py_strip(wire_str(field(d, "seq"))));
    const std::string seqno(core::text::py_strip(wire_str(field(d, "seqno"))));
    if (!seq.empty() && !seqno.empty() && seq != seqno) return std::nullopt;
    return seq.empty() ? seqno : seq;
}

// The SDK's US average: exact at 8 places, or floored there and then rounded half up to 6.
inline bool us_average_matches(core::Ratio reported, core::I128 gross_e16, core::Ratio qty) {
    const auto avg8 = core::narrow(gross_e16, qty.raw(), core::Round::HalfEven);
    const auto floor8 = core::narrow(gross_e16, qty.raw(), core::Round::Floor);
    return (avg8 && reported.raw() == *avg8) ||
           (floor8 && reported == core::round_to(core::Ratio::from_raw(*floor8), 6, core::Round::HalfUp));
}

enum class UsSynthStatus : std::uint8_t { None, Cleaned, Conflict };

struct UsSynthResult {
    UsSynthStatus status{UsSynthStatus::None};
    FeedJson deals;
};

// Shioaji 1.8.1 US polls can leak a synthetic aggregate row (seq "1", ts 0) next to the real dated fills.
//   Cleaned:  `deals` without that row. The dated fills alone match deal_quantity and the row's price.
//   Conflict: the rows contradict each other or deal_quantity. Quarantine them, never sum them.
//   None:     nothing to normalize, ordinary validation applies.
// Mirrors ShioajiBroker._strip_us_synthetic_deals in broker_sidecar/sidecar.py.
inline UsSynthResult strip_us_synthetic_deals(const FeedJson& deals, std::optional<core::Ratio> deal_qty, bool is_us) {
    if (!is_us || !deals.is_array()) return {};
    const UsSynthResult conflict{UsSynthStatus::Conflict, {}};
    struct Fill {
        core::Ratio qty, px;
        std::int64_t ts{0};
        bool operator==(const Fill&) const = default;
    };
    Fill synthetic;
    std::size_t synthetic_rows = 0;
    std::map<std::string, Fill> fills;  // complete dated rows, one per sequence
    std::set<std::string> seen;
    core::Ratio listed;                 // quantity of all real rows, counting a resent sequence once
    bool complete = true, undated = false;
    FeedJson cleaned = FeedJson::array();
    try {
        for (const FeedJson& d : deals) {
            const auto seq = deal_sequence(d);
            const auto qty = strict_exact_qty_ratio(field(d, "quantity"));
            const auto px = strict_exact_qty_ratio(field(d, "price"));
            const bool usable = seq && !seq->empty() && qty && qty->is_positive() && px && px->is_positive() &&
                                field(d, "invalid_numeric_fields") != true;
            if (!usable) complete = false;
            if (seq == "1" && is_zero_deal_ts(field(d, "ts"))) {
                ++synthetic_rows;
                if (usable) synthetic = Fill{*qty, *px};
                continue;
            }
            const std::int64_t ts = parse_deal_ts_ms(field(d, "ts"), false).value_or(0);
            const bool dated = ts >= 1'000'000'000'000LL;
            if (!dated) undated = true;
            if (qty && (!seq || seq->empty() || seen.insert(*seq).second))
                listed = core::Ratio::from_raw(core::checked_add(listed.raw(), qty->raw()));
            if (!usable || !dated) {
                complete = false;
                continue;
            }
            const Fill fill{*qty, *px, ts};
            if (fills.emplace(*seq, fill).first->second != fill) complete = false;
            cleaned.push_back(d);
        }
    } catch (const std::exception&) {
        return conflict;
    }
    if (synthetic_rows == 0) {
        // One execution may be listed twice, with and without its time: the total must not exceed deal_quantity.
        const bool oversum = !fills.empty() && undated && deal_qty && deal_qty->is_positive() && listed > *deal_qty;
        return oversum ? conflict : UsSynthResult{};
    }
    if (synthetic_rows == deals.size()) return {};
    if (synthetic_rows > 1 || !complete || !deal_qty || listed != *deal_qty || synthetic.qty > *deal_qty) return conflict;
    core::I128 gross;
    core::Ratio low = fills.begin()->second.px, high = low;
    for (const auto& [_, f] : fills) {
        core::I128 value;
        if (!core::I128::mul(core::I128::from_i64(f.px.raw()), core::I128::from_i64(f.qty.raw()), value) ||
            !core::I128::add(gross, value, gross)) return conflict;
        low = std::min(low, f.px);
        high = std::max(high, f.px);
    }
    // A full row repeats the average. A stale partial one must at least lie within the fills' range.
    const bool priced = synthetic.qty == *deal_qty ? us_average_matches(synthetic.px, gross, *deal_qty)
                                                   : low <= synthetic.px && synthetic.px <= high;
    if (!priced) return conflict;
    return {UsSynthStatus::Cleaned, std::move(cleaned)};
}

inline bool has_cancel_context(const FeedJson& w, const FeedJson& status, const std::string& raw) {
    const auto cancel_token = [](const std::string& token) {
        const auto s = core::text::ascii_lower(token);
        return s.find("cancel") != std::string::npos || s.find("expire") != std::string::npos;
    };
    if (cancel_token(raw)) return true;
    for (const auto* source : {&w, &status}) {
        if (cancel_token(wire_str(field(*source, "status"))) || cancel_token(wire_str(field(*source, "raw_status"))) ||
            field(*source, "cancel_dispatched") == true ||
            (field(*source, "cancel_verified") == false && field(w, "cancel_dispatched") != false &&
             field(status, "cancel_dispatched") != false) ||
            field(*source, "unverified_cancel") == true || field(*source, "cancel_evidence_conflict") == true) return true;
        const auto& cancelled = field(*source, "cancel_quantity");
        if (!cancelled.is_null()) {
            const auto n = strict_exact_qty_ratio(cancelled);
            if (!n || n->is_positive()) return true;
        }
    }
    return false;
}

inline bool check_deal_summary(const FeedJson& w, const FeedJson& status, std::int64_t mult,
                               core::Ratio filled, bool has_rows, BrokerTradeStatus& st) {
    // For a summary-only observation, retain validated bounds, but never infer a chronological slice or gross.
    std::optional<core::Ratio> summary_qty;
    for (const auto* source : {&w, &status}) {
        const auto& missing = field(*source, "unpriced_deals_present");
        if (!missing.is_null()) {
            if (!missing.is_boolean() || (missing == false && st.unpriced_deals_present)) return false;
            if (missing == true) st.unpriced_deals_present = true;
        }
        const auto& qty = field(*source, "priced_filled_qty");
        if (!qty.is_null()) {
            const auto n = strict_exact_qty_ratio(qty);
            if (!n) return false;
            const auto scaled = core::mul_div(n->raw(), mult, 1, core::Round::HalfEven);
            if (!scaled || *scaled > filled.raw()) return false;
            const auto shares = core::Ratio::from_raw(*scaled);
            if ((summary_qty && *summary_qty != shares) || (has_rows && st.priced_filled_qty != shares)) return false;
            summary_qty = shares;
        }
        const auto& low = field(*source, "deal_min_price");
        const auto& high = field(*source, "deal_max_price");
        if (low.is_null() && high.is_null()) continue;
        const auto lo = strict_exact_qty_ratio(low), hi = strict_exact_qty_ratio(high);
        if (!lo || !hi || !lo->is_positive() || *hi < *lo || !filled.is_positive()) return false;
        if ((has_rows || st.deal_min_price) && (st.deal_min_price != lo || st.deal_max_price != hi)) return false;
        st.deal_min_price = lo;
        st.deal_max_price = hi;
    }
    if (summary_qty) st.priced_filled_qty = *summary_qty;
    return !st.unpriced_deals_present || st.priced_filled_qty < filled;
}

}  // namespace gt::broker
