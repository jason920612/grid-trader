#pragma once

#include "engine/tentative_price.hpp"
#include "storage/execution_order.hpp"

namespace gt::engine {

inline std::int64_t deal_qty_e8(const broker::BrokerDeal& d) {
    if (d.exact_qty.is_positive()) return d.exact_qty.raw();
    return d.qty.is_positive() ? core::checked_mul(d.qty.count(), core::Ratio::kScale) : 0;
}

// M12 + R8-02: cumulative-difference 2dp chunk slicing supporting fractional US deal exact_qty at integer boundaries!
inline std::vector<std::pair<Px, Money>> slice_deals_for_chunks(std::vector<broker::BrokerDeal> deals,
                                                         const std::vector<storage::OrderFill>& rows) {
    if (deals.empty() || rows.empty()) return {};
    storage::sort_deals(deals);
    std::int64_t need_e8 = 0;
    for (const auto& r : rows) {
        if (!r.delta_qty.is_positive()) return {};
        need_e8 = core::checked_add(need_e8, core::checked_mul(r.delta_qty.count(), core::Ratio::kScale));
    }
    std::int64_t avail_e8 = 0;
    for (const auto& d : deals) {
        const std::int64_t qe8 = deal_qty_e8(d);
        if (qe8 <= 0 || !d.exact_price.is_positive()) return {};
        avail_e8 = core::checked_add(avail_e8, qe8);
    }
    if (avail_e8 < need_e8) return {};
    std::vector<std::pair<Px, Money>> out;
    out.reserve(rows.size());
    std::size_t di = 0;
    std::int64_t drem_e8 = deal_qty_e8(deals[0]);
    core::I128 cum_e16;
    Money prev_cum_gross;
    for (const auto& r : rows) {
        std::int64_t want_e8 = core::checked_mul(r.delta_qty.count(), core::Ratio::kScale);
        core::I128 chunk_e16;
        while (want_e8 > 0 && di < deals.size()) {
            const std::int64_t take_e8 = std::min(want_e8, drem_e8);
            core::I128 prod;
            if (!core::I128::mul(core::I128::from_i64(deals[di].exact_price.raw()), core::I128::from_i64(take_e8), prod) ||
                !core::I128::add(chunk_e16, prod, chunk_e16)) {
                return {};
            }
            want_e8 -= take_e8;
            drem_e8 -= take_e8;
            if (drem_e8 == 0) {
                ++di;
                if (di < deals.size()) drem_e8 = deal_qty_e8(deals[di]);
            }
        }
        if (want_e8 != 0 || !core::I128::add(cum_e16, chunk_e16, cum_e16)) return {};
        const auto cum_cents = core::narrow(cum_e16, 100'000'000'000'000LL, core::Round::HalfEven);
        const auto val4 = core::narrow(chunk_e16, 1'000'000'000'000LL, core::Round::HalfEven);
        if (!cum_cents || !val4) return {};
        const Money cum_gross = Money::from_raw(core::checked_mul(*cum_cents, 100));
        const Money gross = r2(cum_gross - prev_cum_gross);
        prev_cum_gross = cum_gross;
        const Px px = per_share_4dp(Money::from_raw(*val4), r.delta_qty.count());
        out.emplace_back(px, gross);
    }
    return out;
}

}  // namespace gt::engine
