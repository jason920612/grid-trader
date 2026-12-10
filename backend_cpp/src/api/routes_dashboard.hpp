// GridTrader route C - M4-C2 REST routes: dashboard (see the matching backend/main.py handlers; app_router.hpp).
#pragma once

#include "api/app_context.hpp"

namespace gt::api {

void register_dashboard_routes(RouteTable& t);

}  // namespace gt::api
