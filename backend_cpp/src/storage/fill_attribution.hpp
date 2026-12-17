#pragma once

#include "storage/domain_models.hpp"
#include "storage/codec_common.hpp"
#include "storage/sqlite.hpp"

namespace gt::storage {

inline Money read_fill_fee(const SqliteStmt& st, int col) {
    const auto fee = Money::from_raw(codec::column_real(st, col, Money::kDecimals, "order_fills.fee_usd"));
    // A legacy REAL can be negative even when rounding to Money yields zero.
    if (fee.is_negative() || (fee.is_zero() && st.col_text(col).starts_with('-')))
        throw codec::CodecError("order_fills.fee_usd must be >= 0");
    return fee;
}

inline Money excess_part(Money value, Shares excess, Shares qty) {
    if (!excess.is_positive()) return {};
    const auto cents = core::mul_div_or_throw(value.raw(), excess.count(), core::checked_mul(qty.count(), 100),
                                               core::Round::HalfEven);
    return Money::from_raw(core::checked_mul(cents, 100));
}

inline Money excess_net(const OrderFill& f) {
    return excess_part(f.notional_usd, f.excess_qty, f.delta_qty) - excess_part(f.fee_usd, f.excess_qty, f.delta_qty);
}

inline bool valid_attribution(const OrderFill& f) {
    if (f.fee_usd.is_negative()) return false;
    if (!f.owned_qty) return f.excess_qty.count() == 0 && f.excess_cash_delta.is_zero();
    return f.owned_qty->count() >= 0 && f.excess_qty.count() >= 0 && f.delta_qty.is_positive() &&
           f.owned_qty->count() == f.delta_qty.count() - f.excess_qty.count() && f.excess_cash_delta == excess_net(f);
}

inline void bind_attribution(SqliteStmt& st, int start, const OrderFill& f) {
    if (!valid_attribution(f)) throw std::invalid_argument("Invalid execution allocation");
    if (f.owned_qty) st.bind(start, f.owned_qty->count());
    else st.bind_null(start);
    st.bind(start + 1, f.excess_qty.count()).bind(start + 2, f.excess_cash_delta.raw());
}

inline void read_attribution(const SqliteStmt& st, int start, OrderFill& f) {
    if (!st.is_null(start)) f.owned_qty = Shares::of(st.col_int(start));
    f.excess_qty = Shares::of(st.col_int(start + 1));
    f.excess_cash_delta = Money::from_raw(st.col_int(start + 2));
    f.deal_seq = st.col_opt_text(start + 3);
    if (f.deal_seq && f.deal_seq->empty()) f.deal_seq.reset();
}

// Read-only opens and typed dumps may precede the first writable migration.
inline std::string attribution_columns(SqliteDb& db) {
    const bool has_attr = db.prepare("SELECT 1 FROM pragma_table_info('order_fills') WHERE name='owned_qty'").step();
    const bool has_seq = db.prepare("SELECT 1 FROM pragma_table_info('order_fills') WHERE name='deal_seq'").step();
    std::string cols = has_attr ? ", owned_qty, excess_qty, excess_cash_delta" : ", NULL, 0, 0";
    cols += has_seq ? ", deal_seq" : ", NULL";
    return cols;
}

}  // namespace gt::storage
