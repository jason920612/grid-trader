// GridTrader route C - Manual position take-profit / stop-loss / trailing protection HTTP routes:
//   GET    /api/position-protections
//   PUT    /api/position-protections/{symbol}
//   DELETE /api/position-protections/{symbol}
#pragma once

#include "api/app_context.hpp"

namespace gt::api {

void register_protections_routes(RouteTable& table);

}  // namespace gt::api
