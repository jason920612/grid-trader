// GridTrader route C - M4-C2 REST routes: orders (see the matching backend/main.py handlers; app_router.hpp).
#pragma once

#include "api/app_context.hpp"

namespace gt::api {

Json order_history_json(storage::LedgerDb& ledger);
void register_orders_routes(RouteTable& t);

}  // namespace gt::api
