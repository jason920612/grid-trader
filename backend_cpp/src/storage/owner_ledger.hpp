#pragma once

#include "storage/codec_bot.hpp"
#include "storage/codec_etf.hpp"
#include "storage/codec_order.hpp"

namespace gt::storage::codec {

// Gross principal belongs to the durable ledger and reversal snapshots. The public API
// retains the Python models' fields and exposes only their rounded average and basis.
inline void add_principal(Json& row, const std::optional<core::Money>& gross) {
    if (gross) row["pure_cost"] = raw_to_json(gross->raw(), core::Money::kDecimals);
}

inline Json owner_ledger_json(const ManualPosition& p) {
    auto row = encode_manual_position(p);
    add_principal(row, p.pure_cost);
    return row;
}

inline Json owner_ledger_json(const BotConfig& b) {
    auto row = encode_bot(b);
    add_principal(row, b.pure_cost);
    for (std::size_t i = 0; i < b.etf_constituents.size(); ++i)
        add_principal(row.at("etf_constituents").at(i), b.etf_constituents[i].pure_cost);
    return row;
}

inline Json owner_ledger_json(const CustomEtf& e) {
    auto row = encode_custom_etf(e);
    for (std::size_t i = 0; i < e.constituents.size(); ++i)
        add_principal(row.at("constituents").at(i), e.constituents[i].pure_cost);
    return row;
}

}  // namespace gt::storage::codec
