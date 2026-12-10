// GridTrader Stage 2 - Chart drawings, terminal layouts, and Pionex Classic Spot Grid HTTP routes:
//   GET  /api/chart-drawings?key=<scope>
//   PUT  /api/chart-drawings?key=<scope>
//   GET  /api/terminal-layouts
//   PUT  /api/terminal-layouts
//   POST /api/bots/classic-grid/preview
//   POST /api/bots/classic-grid
//   POST /api/bots/{bot_id}/classic-grid/preview-edit
//   PUT  /api/bots/{bot_id}/classic-grid
//   POST /api/bots/{bot_id}/extract-profit
#pragma once

#include "api/app_context.hpp"

namespace gt::api {

void register_workspace_routes(RouteTable& table);

}  // namespace gt::api
