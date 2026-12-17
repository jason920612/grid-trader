// Execution summaries survive loss of chronological order. They can veto an average, never manufacture one.
#pragma once

#include "broker/shioaji_common.hpp"
#include "core/civil_time.hpp"
#include "core/text.hpp"

namespace gt::broker {

inline std::optional<std::int64_t> iso_deal_utc_ms(std::string_view text, bool is_tw) {
    return core::parse_iso8601_utc_ms(text, is_tw ? core::NaiveTz::Taipei : core::NaiveTz::RejectNaive);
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
