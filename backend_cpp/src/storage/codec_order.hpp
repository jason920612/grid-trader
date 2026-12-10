// GridTrader route C - OrderRecord, CashflowEntry, ManualPosition, ManualRealizedPnLEntry, PendingSignal
// <-> Pydantic JSON (backend/models.py), field order = declaration order.
#pragma once

#include "storage/codec_common.hpp"
#include "storage/domain_models.hpp"

#include <string>
#include <string_view>

namespace gt::storage::codec {

OrderRecord decode_order(const Json& j);
Json encode_order(const OrderRecord& o);
OrderRecord order_from_text(std::string_view text);
std::string order_to_text(const OrderRecord& o);

CashflowEntry decode_cashflow(const Json& j);
Json encode_cashflow(const CashflowEntry& e);

ManualPosition decode_manual_position(const Json& j);
Json encode_manual_position(const ManualPosition& p);

ManualRealizedPnl decode_manual_pnl(const Json& j);
Json encode_manual_pnl(const ManualRealizedPnl& e);

PendingSignal decode_signal(const Json& j);
Json encode_signal(const PendingSignal& s);

}  // namespace gt::storage::codec
