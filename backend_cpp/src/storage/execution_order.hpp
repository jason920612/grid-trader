#pragma once

#include "core/civil_time.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>

namespace gt::storage {

// Keep the wire identifier intact. Only the comparison key drops leading zeroes.
inline auto sequence_key(std::string_view raw) noexcept {
    const bool numeric = !raw.empty() && raw.find_first_not_of("0123456789") == raw.npos;
    auto digits = numeric ? raw : std::string_view{};
    while (digits.size() > 1 && digits.front() == '0') digits.remove_prefix(1);
    return std::tuple{raw.empty() ? 0 : numeric ? 1 : 2, digits.size(), digits, raw};
}

inline std::string_view raw_sequence(const std::optional<std::string>& seq) noexcept {
    return seq ? std::string_view(*seq) : std::string_view{};
}

inline auto execution_key(std::int64_t ms, std::string_view seq, std::string_view order_id,
                          std::size_t index = 0) noexcept {
    return std::tuple{ms, sequence_key(seq), seq.empty() ? std::string_view{} : order_id, index};
}

inline auto execution_key(std::string_view iso, const std::optional<std::string>& seq,
                          std::string_view order_id) noexcept {
    return execution_key(core::parse_iso8601_utc_ms(iso, core::NaiveTz::Utc).value_or(0),
                         raw_sequence(seq), order_id);
}

inline auto execution_key(const auto& row) noexcept {
    return execution_key(row.created_at, row.deal_seq, row.order_id);
}

// SQL reads start in rowid order. Stable sorting preserves that final tie break.
inline void sort_executions(auto& rows) {
    std::stable_sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return execution_key(a) < execution_key(b);
    });
}

inline auto deal_key(const auto& deal, std::string_view order_id = {}) noexcept {
    return execution_key(deal.ts_utc_ms.value_or(0), deal.seq, order_id, deal.orig_idx);
}

inline void sort_deals(auto& deals) {
    if (std::all_of(deals.begin(), deals.end(), [](const auto& d) { return d.ts_utc_ms && *d.ts_utc_ms > 0; }))
        std::stable_sort(deals.begin(), deals.end(), [](const auto& a, const auto& b) { return deal_key(a) < deal_key(b); });
}

}  // namespace gt::storage
