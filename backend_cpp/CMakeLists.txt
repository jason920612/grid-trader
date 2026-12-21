# GridTrader route C - standalone C++20 backend.
#   M0: build foundation + runtime probes (gt_m0, gridtrader_m0_probe)
#   M1: strongly typed pure functions - gt_core (fixed point, enums, civil time, crypto, log) and gt_market
#       (ticks, lots, fees, calendars, sessions, settlement, odd-lot pricing, rejects, corporate actions, status
#       mapping, quote board), verified against the Python backend by golden vectors (tools/parity/gen_golden.py).
#
# Presets (see CMakePresets.json):
#   win-msvc       Windows, MSVC 14.44 + Ninja (Debug)
#   wsl-clang-san  WSL clang++ with ASan + UBSan (Debug), build dir /tmp/gt_cpp_build/wsl-clang-san
#   wsl-clang-tsan WSL clang++ with ThreadSanitizer (RelWithDebInfo, GT_TSAN), build dir /tmp/gt_cpp_build/wsl-clang-tsan
#   linux-release  zig c++ -target x86_64-linux-gnu.2.36, -O2, static libc++ (deployable to glibc >= 2.36)
#
# All third-party code is vendored and pinned in third_party/ (third_party/VERSIONS.json); nothing is
# downloaded or taken from the host system.
cmake_minimum_required(VERSION 3.25)

project(GridTraderCpp
  VERSION 0.1.0
  DESCRIPTION "GridTrader route C - C++20 backend (M1 core + market ... M4-A trading spine)"
  LANGUAGES C CXX)

if(PROJECT_SOURCE_DIR STREQUAL PROJECT_BINARY_DIR)
  message(FATAL_ERROR "In-source builds are not allowed. Use: cmake --preset <win-msvc|wsl-clang-san|linux-release>")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(GT_SANITIZE "Instrument every target (including vendored code) with ASan + UBSan" OFF)
option(GT_TSAN "Instrument targets with ThreadSanitizer (-fsanitize=thread)" OFF)
option(GT_BUILD_TESTS "Build the doctest unit tests and register ctest cases" ON)
set(GT_GLIBC_MAX "" CACHE STRING
  "When set (e.g. 2.36): register the check_glibc ctest and the gt_dist target that enforce the max GLIBC symbol version")
set(GT_DIST_DIR "${PROJECT_SOURCE_DIR}/dist/linux-x86_64" CACHE PATH
  "Destination of the gt_dist target (deployable Linux binaries)")

find_package(Threads REQUIRED)

# The policy gates are part of every build: no Python, no build.
find_package(Python3 COMPONENTS Interpreter)
if(NOT Python3_Interpreter_FOUND)
  message(FATAL_ERROR "Python 3 is required: the gt_policy_checks gate (no float in src/, <= 800 lines, no "
                      "default labels) runs on every build and is never skipped.")
endif()

include(CheckPIESupported)
check_pie_supported(OUTPUT_VARIABLE _gt_pie_msg LANGUAGES C CXX)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(MSVC)
  # Every source in this tree is UTF-8; without /utf-8 a CP950 host emits C4819 for non-ASCII bytes.
  add_compile_options(/utf-8)
endif()

if(GT_SANITIZE)
  if(MSVC)
    message(FATAL_ERROR "GT_SANITIZE is only supported with clang/gcc (use the wsl-clang-san preset).")
  endif()
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
endif()

# M5: ThreadSanitizer (wsl-clang-tsan preset) - the event dispatcher / QuoteBoard listener lock ordering and the
# strand hand-offs.  ASan and TSan cannot share one binary.
if(GT_SANITIZE AND GT_TSAN)
  message(FATAL_ERROR "GT_SANITIZE (ASan + UBSan) and GT_TSAN (ThreadSanitizer) are mutually exclusive: pick one preset "
                      "(wsl-clang-san or wsl-clang-tsan).")
endif()
if(GT_TSAN)
  if(MSVC)
    message(FATAL_ERROR "GT_TSAN is only supported with clang/gcc (use the wsl-clang-tsan preset).")
  endif()
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
endif()

# ---------------------------------------------------------------------------------------------------------
# Vendored dependencies -> gt_sqlite3 gt_llhttp gt_zlib gt_mbedtls gt_curl gt_asio gt_json gt_expected gt_doctest
# ---------------------------------------------------------------------------------------------------------
add_subdirectory(cmake/deps)

# Strict warnings, first-party targets only.  MSVC and GCC/Clang/Zig enforce the same classes of defects:
# conversions / sign conversions (C4244 C4267 C4245 at /W4), shadowing (C4456-C4459), every enumerator handled
# (C4061/C4062 as errors <-> -Wswitch-enum -Werror).
function(gt_strict_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /WX /we4061 /we4062 /permissive- /Zc:__cplusplus
      /external:anglebrackets /external:W0)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror -Werror=switch
      -Wconversion -Wsign-conversion -Wshadow -Wswitch-enum)
  endif()
endfunction()

# ---------------------------------------------------------------------------------------------------------
# Policy gates (run on every build, before any first-party object is compiled)
# ---------------------------------------------------------------------------------------------------------
set(_gt_float_script "${PROJECT_SOURCE_DIR}/cmake/check_no_double_in_engine.py")
set(_gt_source_script "${PROJECT_SOURCE_DIR}/cmake/check_source_policy.py")
set(_gt_float_args --root "${PROJECT_SOURCE_DIR}/src" --base "${PROJECT_SOURCE_DIR}" --max-allow-markers 0)
set(_gt_source_args --root "${PROJECT_SOURCE_DIR}/src" --root "${PROJECT_SOURCE_DIR}/tests"
  --no-default-root "${PROJECT_SOURCE_DIR}/src" --max-lines 800)
file(GLOB_RECURSE _gt_policy_inputs CONFIGURE_DEPENDS
  "${PROJECT_SOURCE_DIR}/src/*" "${PROJECT_SOURCE_DIR}/tests/*.cpp" "${PROJECT_SOURCE_DIR}/tests/*.hpp")
add_custom_command(
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/gt_policy.stamp"
  COMMAND "${Python3_EXECUTABLE}" -I -B "${_gt_float_script}" --self-test
  COMMAND "${Python3_EXECUTABLE}" -I -B "${_gt_float_script}" ${_gt_float_args}
  COMMAND "${Python3_EXECUTABLE}" -I -B "${_gt_source_script}" --self-test
  COMMAND "${Python3_EXECUTABLE}" -I -B "${_gt_source_script}" ${_gt_source_args}
  COMMAND "${CMAKE_COMMAND}" -E touch "${CMAKE_CURRENT_BINARY_DIR}/gt_policy.stamp"
  DEPENDS "${_gt_float_script}" "${_gt_source_script}" ${_gt_policy_inputs}
  COMMENT "Policy: no binary float in src/ (whitelist only), <= 800 lines per C++ file, no default labels in src/"
  VERBATIM)
add_custom_target(gt_policy_checks ALL DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/gt_policy.stamp")

# ---------------------------------------------------------------------------------------------------------
# First-party libraries
# ---------------------------------------------------------------------------------------------------------
add_library(gt_core STATIC
  src/core/version.hpp
  src/core/int128.hpp
  src/core/fixed.hpp src/core/fixed.cpp
  src/core/strong_id.hpp
  src/core/text.hpp src/core/text.cpp
  src/core/enums.hpp src/core/enums.cpp
  src/core/clock.hpp
  src/core/civil_time.hpp src/core/civil_time.cpp
  src/core/crypto.hpp src/core/crypto.cpp src/core/crypto_auth.cpp
  src/core/log.hpp src/core/log.cpp)
target_include_directories(gt_core PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_compile_definitions(gt_core PUBLIC
  GT_CMAKE_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
  GT_CMAKE_VERSION_MINOR=${PROJECT_VERSION_MINOR}
  GT_CMAKE_VERSION_PATCH=${PROJECT_VERSION_PATCH})
target_link_libraries(gt_core PUBLIC gt_expected PRIVATE gt_mbedtls Threads::Threads)
gt_strict_warnings(gt_core)
add_dependencies(gt_core gt_policy_checks)

add_library(gt_market STATIC
  src/market/py_json.hpp src/market/py_json.cpp
  src/market/tick_size.hpp src/market/tick_size.cpp
  src/market/lot.hpp src/market/lot.cpp
  src/market/fees_tw.hpp src/market/fees_tw.cpp
  src/market/fees_us.hpp src/market/fees_us.cpp
  src/market/calendar_nyse.hpp src/market/calendar_nyse.cpp
  src/market/calendar_twse.hpp src/market/calendar_twse.cpp
  src/market/session_info.hpp
  src/market/session_us.hpp src/market/session_us.cpp
  src/market/session_tw.hpp src/market/session_tw.cpp
  src/market/settlement.hpp src/market/settlement.cpp
  src/market/odd_lot_pricing.hpp src/market/odd_lot_pricing.cpp
  src/market/reject_classifier.hpp src/market/reject_classifier.cpp
  src/market/corporate_actions.hpp src/market/corporate_actions.cpp
  src/market/status_map.hpp src/market/status_map.cpp
  src/market/quote_board.hpp src/market/quote_board.cpp)
target_link_libraries(gt_market PUBLIC gt_core gt_json Threads::Threads)
gt_strict_warnings(gt_market)
add_dependencies(gt_market gt_policy_checks)

# M2 storage: SQLite ledgers byte-compatible with backend/database.py + Pydantic JSON codecs + secrets file.
add_library(gt_storage STATIC
  src/storage/sqlite.hpp src/storage/sqlite.cpp
  src/storage/schema.hpp src/storage/schema.cpp
  src/storage/domain_models.hpp
  src/storage/codec_common.hpp src/storage/codec_common.cpp
  src/storage/codec_bot.hpp src/storage/codec_bot.cpp
  src/storage/codec_etf.hpp src/storage/codec_etf.cpp
  src/storage/codec_order.hpp src/storage/codec_order.cpp
  src/storage/codec_comp.hpp src/storage/codec_comp.cpp
  src/storage/codec_settings.hpp src/storage/codec_settings.cpp
  src/storage/secrets_store.hpp src/storage/secrets_store.cpp
  src/storage/ledger_db.hpp src/storage/ledger_db.cpp src/storage/ledger_db_more.cpp src/storage/ledger_db_engine.cpp
  src/storage/ledger_rows.hpp src/storage/ledger_rows.cpp
  src/storage/config_db.hpp src/storage/config_db.cpp
  src/storage/kbar_store.hpp src/storage/kbar_store.cpp
  src/storage/screener_store.hpp src/storage/screener_store.cpp
  src/storage/idempotency.hpp src/storage/idempotency.cpp
  src/storage/kill_marker.hpp src/storage/kill_marker.cpp
  src/storage/data_store.hpp src/storage/data_store.cpp)
target_link_libraries(gt_storage PUBLIC gt_core gt_market gt_json gt_sqlite3 Threads::Threads)
gt_strict_warnings(gt_storage)
add_dependencies(gt_storage gt_policy_checks)

# M2 API: Asio + llhttp HTTP/1.1 + RFC 6455 WebSocket, backend/main.py security middleware, read-only routes.
add_library(gt_api STATIC
  src/api/http_server.hpp src/api/http_server.cpp src/api/http_types.cpp
  src/api/ws.hpp src/api/ws.cpp
  src/api/security.hpp src/api/security.cpp
  src/api/auth.hpp src/api/auth.cpp
  src/api/static_files.hpp src/api/static_files.cpp
  src/api/dto.hpp src/api/dto.cpp src/api/dto_misc.cpp src/api/dto_dashboard.cpp
  src/api/routes_readonly.hpp src/api/routes_readonly.cpp
  src/api/router.hpp src/api/router.cpp
  # M4-C2 live server: write guard, request plumbing, route context / table, the 54 REST routes, app server
  src/api/req_util.hpp src/api/req_util.cpp
  src/api/write_guard.hpp src/api/write_guard.cpp
  src/api/app_context.hpp src/api/app_context.cpp
  src/api/dashboard_live.hpp src/api/dashboard_live.cpp
  src/api/quote_push_hub.hpp src/api/quote_push_hub.cpp
  src/api/market_book_hub.hpp src/api/market_book_hub.cpp
  src/api/routes_auth.hpp src/api/routes_auth.cpp
  src/api/routes_accounts.hpp src/api/routes_accounts.cpp
  src/api/routes_dashboard.hpp src/api/routes_dashboard.cpp
  src/api/routes_bots.hpp src/api/routes_bots.cpp
  src/api/routes_orders.hpp src/api/routes_orders.cpp
  src/api/routes_etf.hpp src/api/routes_etf.cpp
  src/api/routes_pools_settings.hpp src/api/routes_pools_settings.cpp
  src/api/routes_protections.hpp src/api/routes_protections.cpp
  src/api/screener_service.hpp src/api/screener_service.cpp
  src/api/routes_screener.hpp src/api/routes_screener.cpp
  src/api/routes_workspace.hpp src/api/routes_workspace.cpp
  src/api/app_router.hpp src/api/app_router.cpp
  src/api/app_server.hpp src/api/app_server.cpp)
target_link_libraries(gt_api PUBLIC gt_engine gt_notify gt_broker gt_feeds gt_storage gt_core gt_market gt_json gt_asio
  PRIVATE gt_llhttp Threads::Threads)
gt_strict_warnings(gt_api)
add_dependencies(gt_api gt_policy_checks)

# M3 free market data: libcurl HTTPS client, Yahoo / TWSE MIS / TWSE + TPEx open data / FinMind / Stooq, and the
# unified MarketDataProvider (KbarStore-backed long history).  feed_json_parse.cpp is the ONE whitelisted float file.
add_library(gt_feeds STATIC
  src/market/feeds/feed_types.hpp src/market/feeds/feed_types.cpp
  src/market/feeds/feed_json_parse.hpp src/market/feeds/feed_json_parse.cpp
  src/market/feeds/http_client.hpp src/market/feeds/http_client.cpp
  src/market/feeds/yahoo_client.hpp src/market/feeds/yahoo_client.cpp
  src/market/feeds/twse_mis.hpp src/market/feeds/twse_mis.cpp
  src/market/feeds/twse_openapi.hpp src/market/feeds/twse_openapi.cpp
  src/market/feeds/tpex_openapi.hpp src/market/feeds/tpex_openapi.cpp
  src/market/feeds/free_history.hpp src/market/feeds/free_history.cpp
  src/market/feeds/market_data_provider.hpp src/market/feeds/market_data_provider.cpp
  src/market/feeds/market_data_history.cpp
  src/market/feeds/screener_catalog.hpp src/market/feeds/screener_catalog_us.cpp src/market/feeds/screener_catalog_tw.cpp
  src/market/feeds/screener_fetcher.hpp src/market/feeds/screener_fetcher.cpp)
target_link_libraries(gt_feeds PUBLIC gt_storage gt_market gt_core gt_json PRIVATE gt_curl Threads::Threads)
gt_strict_warnings(gt_feeds)
add_dependencies(gt_feeds gt_policy_checks)

# M3 broker layer: IBroker + Paper / Shioaji TW / Shioaji US (via the sidecar) / IBKR stub, sidecar process
# supervisor (Job Object / PDEATHSIG) and the NDJSON JSON-RPC 2.0 client.
add_library(gt_broker STATIC
  src/broker/broker_types.hpp src/broker/broker_types.cpp src/broker/ibroker.hpp
  src/broker/paper_broker.hpp src/broker/paper_broker.cpp
  src/broker/ibkr_stub.hpp src/broker/ibkr_stub.cpp
  src/broker/shioaji_quota.hpp src/broker/shioaji_quota.cpp
  src/broker/shioaji_transport.hpp
  src/broker/us_halt_book.hpp
  src/broker/native/native_http_client.hpp src/broker/native/native_http_client.cpp
  src/broker/native/native_report_identity.hpp src/broker/native/native_report_identity.cpp
  src/broker/native/native_scheduler.hpp src/broker/native/native_scheduler.cpp
  src/broker/native/native_process.hpp src/broker/native/native_process.cpp
  src/broker/native/native_process_win.cpp src/broker/native/native_process_posix.cpp
  src/broker/native/native_sse.hpp src/broker/native/native_sse.cpp
  src/broker/native/native_protocol.hpp src/broker/native/native_protocol_data.cpp
  src/broker/native/native_order_verify.cpp src/broker/native/native_protocol_orders.cpp
  src/broker/native/native_transport.hpp src/broker/native/native_transport.cpp
  src/broker/native/native_session.cpp src/broker/native/native_session_streams.cpp
  src/broker/sidecar_process.hpp src/broker/sidecar_process_internal.hpp src/broker/sidecar_process.cpp
  src/broker/sidecar_process_win.cpp src/broker/sidecar_process_posix.cpp
  src/broker/sidecar_rpc.hpp src/broker/sidecar_rpc.cpp
  src/broker/sidecar_supervisor.hpp src/broker/sidecar_supervisor.cpp
  src/broker/shioaji_common.hpp src/broker/shioaji_common.cpp src/broker/shioaji_wire.cpp
  src/broker/shioaji_tw.hpp src/broker/shioaji_tw.cpp src/broker/shioaji_tw_contracts.cpp src/broker/shioaji_tw_orders.cpp
  src/broker/shioaji_us.hpp src/broker/shioaji_us.cpp src/broker/shioaji_book.cpp
  src/broker/shioaji_quote_guards.cpp src/broker/shioaji_deals.cpp
  src/broker/shioaji_place.cpp src/broker/shioaji_cancel.cpp
  src/broker/broker_factory.hpp src/broker/broker_factory.cpp
  src/broker/unconfigured_broker.hpp src/broker/unconfigured_broker.cpp)
target_link_libraries(gt_broker PUBLIC gt_feeds gt_storage gt_market gt_core gt_json PRIVATE gt_asio gt_curl Threads::Threads)
gt_strict_warnings(gt_broker)
add_dependencies(gt_broker gt_policy_checks)

# M4-A core trading spine: per-account actor (strand + atomic snapshot), the single OrderGateway chokepoint, kill
# switch, anti-default cash gate, reservations, guards, reject back-off, fills, order updates, cancels, close-out,
# reconcile / cash sync, startup recovery, pools, manual / spot orders, review resolution and the calculator port.
add_library(gt_engine STATIC
  src/engine/account_actor.cpp
  src/engine/account_actor.hpp
  src/engine/account_manager.cpp
  src/engine/account_manager.hpp
  src/engine/account_snapshot.cpp
  src/engine/account_snapshot.hpp
  src/engine/bot_eval_buy.cpp
  src/engine/bot_eval_buy.hpp
  src/engine/bot_eval_sell.cpp
  src/engine/bot_eval_sell.hpp
  src/engine/bot_evaluate.cpp
  src/engine/bot_evaluate.hpp
  src/engine/bot_legs.cpp
  src/engine/bot_legs.hpp
  src/engine/bot_lifecycle.cpp
  src/engine/bot_lifecycle.hpp
  src/engine/bot_rules.cpp
  src/engine/bot_rules.hpp
  src/engine/calculator.cpp
  src/engine/calculator.hpp
  src/engine/cash_gate.cpp
  src/engine/cash_gate.hpp
  src/engine/cash_gate_live.cpp
  src/engine/cash_sync.cpp
  src/engine/cash_sync.hpp
  src/engine/cash_withdrawable.cpp
  src/engine/settlement_fallback.cpp
  src/engine/settlement_fallback.hpp
  src/engine/tw_settlement.cpp
  src/engine/tw_fee_rebates.cpp
  src/engine/tw_schedule.hpp
  src/engine/comp_budget.cpp
  src/engine/comp_budget.hpp
  src/engine/us_settlement.cpp
  src/engine/us_settlement.hpp
  src/engine/classic_grid.cpp
  src/engine/classic_grid.hpp
  src/engine/classic_grid_ai.cpp
  src/engine/classic_grid_ai.hpp
  src/engine/classic_grid_edit.cpp
  src/engine/classic_grid_edit.hpp
  src/engine/classic_grid_exec.cpp
  src/engine/classic_grid_exec.hpp
  src/engine/classic_grid_trailing.cpp
  src/engine/close_out.cpp
  src/engine/close_out.hpp
  src/engine/comp_exec.cpp
  src/engine/comp_exec.hpp
  src/engine/comp_finalize.cpp
  src/engine/comp_finalize.hpp
  src/engine/comp_rejection.cpp
  src/engine/comp_rejection.hpp
  src/engine/comp_queue.cpp
  src/engine/comp_queue.hpp
  src/engine/corp_action_check.cpp
  src/engine/corp_action_check.hpp
  src/engine/dashboard.cpp
  src/engine/dashboard.hpp
  src/engine/disposition.cpp
  src/engine/disposition.hpp
  src/engine/engine_context.cpp
  src/engine/engine_context.hpp
  src/engine/engine_state.hpp
  src/engine/engine_types.cpp
  src/engine/engine_types.hpp
  src/engine/fills_buy.cpp
  src/engine/fills_sell.cpp
  src/engine/fills_spot.cpp
  src/engine/fills.hpp
  src/engine/intents.cpp
  src/engine/intents.hpp
  src/engine/kbars.cpp
  src/engine/kbars.hpp
  src/engine/kill_switch.cpp
  src/engine/kill_switch.hpp
  src/engine/manual_orders.cpp
  src/engine/manual_orders.hpp
  src/engine/mkt_open_reprice.cpp
  src/engine/monitor.cpp
  src/engine/monitor.hpp
  src/engine/order_cancel.cpp
  src/engine/order_cancel_api.cpp
  src/engine/order_cancel.hpp
  src/engine/order_gateway_result.cpp
  src/engine/order_gateway.cpp
  src/engine/order_gateway.hpp
  src/engine/order_guards.cpp
  src/engine/order_guards.hpp
  src/engine/order_sync.cpp
  src/engine/order_sync.hpp
  src/engine/sync_slices.cpp
  src/engine/sync_slices.hpp
  src/engine/order_updates.cpp
  src/engine/working_evidence.hpp
  src/engine/order_evidence.cpp
  src/engine/rolled_comp_fills.cpp
  src/engine/order_updates.hpp
  src/engine/pools.cpp
  src/engine/pools.hpp
  src/engine/position_protections.cpp
  src/engine/position_protections.hpp
  src/engine/position_protections_codec.cpp
  src/engine/position_protections_internal.hpp
  src/engine/position_protections_reconcile.cpp
  src/engine/reconcile.cpp
  src/engine/reconcile.hpp
  src/engine/recovery.cpp
  src/engine/recovery.hpp
  src/engine/reject_backoff.cpp
  src/engine/reject_backoff.hpp
  src/engine/reservations.cpp
  src/engine/reservations.hpp
  src/engine/review_resolution.cpp
  src/engine/review_verification.cpp
  src/engine/review_resolution.hpp
  src/engine/spot_orders.cpp
  src/engine/spot_receipt.cpp
  src/engine/spot_receipt.hpp
  src/engine/spot_orders.hpp
  src/engine/subscriptions.cpp
  src/engine/subscriptions.hpp
  src/engine/t1_lock.cpp
  src/engine/t1_lock.hpp
  src/engine/buy_cost_replay.cpp
  src/engine/tentative_price.cpp
  src/engine/tentative_price.hpp
  src/engine/us_fee_timeline.cpp
  src/engine/downstream_snapshot.cpp
  src/engine/owner_replay.cpp
  src/engine/us_fee_timeline.hpp
  src/engine/trailing_exit.cpp
  src/engine/trailing_exit.hpp
  src/engine/tw_resting.cpp
  src/engine/tw_resting.hpp
  src/engine/typhoon.cpp
  src/engine/typhoon.hpp
  src/engine/unknown_orders.cpp
  src/engine/unknown_orders.hpp
  src/engine/us_proximity.cpp
  src/engine/us_proximity.hpp
  src/engine/watchlist.cpp
  src/engine/watchlist.hpp
  # M4-C1 custom ETF engine (src/engine/etf/)
  src/engine/etf/etf_bot_basket.cpp
  src/engine/etf/etf_bot_basket.hpp
  src/engine/etf/etf_bot_math.cpp
  src/engine/etf/etf_bot_math.hpp
  src/engine/etf/etf_bot_plan.cpp
  src/engine/etf/etf_bot_plan.hpp
  src/engine/etf/etf_bot_queue.cpp
  src/engine/etf/etf_bot_queue.hpp
  src/engine/etf/etf_bot_triggers.cpp
  src/engine/etf/etf_bot_triggers.hpp
  src/engine/etf/etf_comp.cpp
  src/engine/etf/etf_comp.hpp
  src/engine/etf/etf_crud.cpp
  src/engine/etf/etf_crud.hpp
  src/engine/etf/etf_plan.cpp
  src/engine/etf/etf_plan.hpp
  src/engine/etf/etf_replay.cpp
  src/engine/etf/etf_replay.hpp
  src/engine/etf/etf_trade.cpp
  src/engine/etf/etf_trade.hpp
  src/engine/etf/etf_common.cpp
  src/engine/etf/etf_common.hpp
  src/engine/etf/etf_kbars.cpp
  src/engine/etf/etf_kbars.hpp
  src/engine/etf/fills_etf.cpp
  src/engine/etf/fills_etf.hpp
  src/engine/etf/etf_nav.cpp
  src/engine/etf/etf_nav.hpp
  src/engine/etf/etf_rebase.cpp
  src/engine/etf/etf_rebase.hpp
  src/engine/etf/etf_themes.cpp
  src/engine/etf/etf_themes.hpp)
target_link_libraries(gt_engine PUBLIC gt_broker gt_feeds gt_storage gt_market gt_core gt_json gt_asio Threads::Threads)
gt_strict_warnings(gt_engine)
add_dependencies(gt_engine gt_policy_checks)

# >>> M4-C2 ops-settings sources (owned by the ops-settings agent: edit only between these two marker lines)
# M4-C2 settings writer, paper reset, apply_settings, demo seed: target_sources(gt_engine / gt_storage PRIVATE ...).
target_sources(gt_storage PRIVATE src/storage/settings_writer.hpp src/storage/settings_writer.cpp)
target_sources(gt_engine PRIVATE src/engine/account_ops.hpp src/engine/account_ops.cpp)
# <<< M4-C2 ops-settings sources

# >>> M4-C2 ops-orders sources (owned by the ops-orders agent: edit only between these two marker lines)
# M4-C2 bot / spot previews and the manual-fill reversal: target_sources(gt_engine PRIVATE ...).
target_sources(gt_engine PRIVATE src/engine/previews.cpp src/engine/previews.hpp src/engine/reverse_fill.cpp
  src/engine/reverse_fill.hpp src/engine/reverse_snapshot.cpp src/engine/reverse_snapshot.hpp)
# <<< M4-C2 ops-orders sources

# >>> M4-C2 synth (owned by the synth agent: edit only between these two marker lines)
# Bit-exact Python-float offline market data (fallback catalogs + _synthetic_kbars) and the ETF fallback-table hook.
target_sources(gt_feeds PRIVATE src/market/feeds/market_data_provider_synth.hpp
  src/market/feeds/market_data_provider_synth.cpp)
target_sources(gt_engine PRIVATE src/engine/etf/etf_fallback_hook.hpp src/engine/etf/etf_fallback_hook.cpp)
# <<< M4-C2 synth

# >>> M4-Fix-1 broker/ops sources (owned by the fix1 broker/ops group: edit only between these two marker lines)
# Monitor broker health / reconnect + critical Telegram alert routing (P1-1 / P1-6); testable CLI parsing (P1-4).
target_sources(gt_engine PRIVATE src/engine/broker_health.hpp src/engine/broker_health.cpp)
target_sources(gt_api PRIVATE src/api/server_args.hpp src/api/server_args.cpp)
# <<< M4-Fix-1 broker/ops sources

# >>> M4-Fix-2 new sources (each fix group appends ONLY its own target_sources line between these markers)
target_sources(gt_engine PRIVATE src/engine/etf/etf_bot_exit.hpp src/engine/etf/etf_bot_exit.cpp)  # ETF P1-23
target_sources(gt_storage PRIVATE src/storage/instance_lock.hpp src/storage/instance_lock.cpp)  # API P1-20
# <<< M4-Fix-2 new sources

# >>> M5 event-driven evaluation (eval_mode = event): per-account watcher index + coalescing quote-push dispatcher
target_sources(gt_engine PRIVATE src/engine/watcher_index.hpp src/engine/watcher_index.cpp
  src/engine/event_dispatcher.hpp src/engine/event_dispatcher.cpp)
# <<< M5 event-driven evaluation

# >>> M5-Fix new sources (each fix group appends ONLY its own target_sources line between these markers)
# <<< M5-Fix new sources

# >>> M4-C1 gt_notify library (owned by the notify agent: edit only between these two marker lines)
# M4-C1 Telegram notifier: exact port of backend/notifier.py formatting (+ the main.py texts), the Bot API client
# (token redaction, retry / 429 / timeout semantics) and the bounded non-blocking worker.  Never links gt_engine.
add_library(gt_notify STATIC
  src/notify/py_format.hpp src/notify/py_format.cpp
  src/notify/format.hpp src/notify/format_internal.hpp
  src/notify/format_event.cpp src/notify/format_orders.cpp src/notify/format_alerts.cpp src/notify/format_etf.cpp
  src/notify/format_main.cpp
  src/notify/telegram.hpp src/notify/telegram.cpp
  src/notify/telegram_notifier.hpp src/notify/telegram_notifier.cpp)
target_link_libraries(gt_notify PUBLIC gt_feeds gt_storage gt_market gt_core gt_json Threads::Threads)
gt_strict_warnings(gt_notify)
add_dependencies(gt_notify gt_policy_checks)
# <<< M4-C1 gt_notify library

add_executable(gridtrader_cpp src/server_main.cpp)
target_link_libraries(gridtrader_cpp PRIVATE gt_api gt_engine gt_notify gt_broker gt_feeds gt_storage gt_market gt_core)
if(WIN32)
  target_link_libraries(gridtrader_cpp PRIVATE shell32)  # CommandLineToArgvW: UTF-8 command line (CJK paths)
endif()
gt_strict_warnings(gridtrader_cpp)

add_executable(gt_db_roundtrip tools/gt_db_roundtrip.cpp)
target_link_libraries(gt_db_roundtrip PRIVATE gt_storage)
gt_strict_warnings(gt_db_roundtrip)

# M0 runtime probes (SQLite / Mbed TLS / Asio / llhttp / json / zlib / curl self-checks + live HTTPS)
add_library(gt_m0 STATIC
  src/core/m0_selfcheck.hpp src/core/m0_internal.hpp
  src/core/m0_selfcheck.cpp src/core/m0_selfcheck_sqlite.cpp src/core/m0_probe_live.cpp)
target_link_libraries(gt_m0
  PUBLIC  gt_core gt_expected gt_json
  PRIVATE gt_sqlite3 gt_mbedtls gt_curl gt_zlib gt_llhttp gt_asio)
gt_strict_warnings(gt_m0)
add_dependencies(gt_m0 gt_policy_checks)

add_executable(gridtrader_m0_probe src/m0_probe_main.cpp)
target_link_libraries(gridtrader_m0_probe PRIVATE gt_m0)
gt_strict_warnings(gridtrader_m0_probe)

# ---------------------------------------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------------------------------------
set(_gt_gate_tests "")
if(GT_BUILD_TESTS)
  enable_testing()

  add_executable(test_m0_smoke tests/unit/test_m0_smoke.cpp)
  target_link_libraries(test_m0_smoke PRIVATE
    gt_m0 gt_doctest gt_sqlite3 gt_mbedtls gt_curl gt_zlib gt_llhttp gt_asio gt_json gt_expected)
  target_compile_definitions(test_m0_smoke PRIVATE GT_EXPECTED_MBEDTLS_VERSION="${GT_MBEDTLS_EXPECTED_VERSION}")
  gt_strict_warnings(test_m0_smoke)

  add_executable(test_m1_core
    tests/unit/test_m1_core.cpp tests/unit/test_m1_core_crypto.cpp)
  target_link_libraries(test_m1_core PRIVATE gt_core gt_doctest)
  gt_strict_warnings(test_m1_core)

  add_executable(test_m1_market
    tests/unit/test_m1_market.cpp tests/unit/test_m1_market_feeds.cpp)
  target_link_libraries(test_m1_market PRIVATE gt_market gt_doctest)
  gt_strict_warnings(test_m1_market)

  add_executable(test_m1_golden
    tests/unit/golden_support.hpp tests/unit/golden_support.cpp
    tests/unit/test_m1_golden.cpp tests/unit/test_m1_golden_time.cpp tests/unit/test_m1_golden_misc.cpp)
  target_link_libraries(test_m1_golden PRIVATE gt_market gt_doctest)
  target_compile_definitions(test_m1_golden PRIVATE GT_GOLDEN_DIR="${PROJECT_SOURCE_DIR}/tests/golden")
  gt_strict_warnings(test_m1_golden)

  add_executable(test_m2_storage tests/unit/test_m2_storage.cpp tests/unit/test_m2_storage_codec.cpp
    tests/unit/test_m2_redteam.cpp)
  target_link_libraries(test_m2_storage PRIVATE gt_storage gt_doctest gt_sqlite3)
  gt_strict_warnings(test_m2_storage)

  add_executable(test_m2_http_ws tests/unit/test_m2_http_ws.cpp tests/unit/test_m2_http_hardening.cpp
    tests/unit/m2_http_client.hpp tests/unit/m2_http_client.cpp)
  target_link_libraries(test_m2_http_ws PRIVATE gt_api gt_doctest gt_asio)
  gt_strict_warnings(test_m2_http_ws)

  # M3: offline feeds (MockHttp), brokers (paper / pure parsers / factory / Shioaji TW + US against the REAL
  # fake_sidecar.py child process) and the sidecar process + RPC + watchdog integration.
  add_executable(test_m3_feeds tests/unit/test_m3_feeds.cpp tests/unit/m3_mock_http.hpp)
  target_link_libraries(test_m3_feeds PRIVATE gt_feeds gt_doctest)
  gt_strict_warnings(test_m3_feeds)
  add_executable(test_m3_brokers tests/unit/test_m3_brokers.cpp tests/unit/test_m3_shioaji.cpp
    tests/unit/m3_mock_http.hpp tests/unit/m3_env.hpp)
  add_executable(test_m3_sidecar tests/unit/test_m3_sidecar.cpp tests/unit/m3_env.hpp)
  # M3 red-team fix regressions (P1-1..P1-10, P2-1..P2-15): in-process + against the REAL fake_sidecar.py.
  add_executable(test_m3_fixes tests/unit/test_m3_fixes.cpp tests/unit/test_m3_fixes_live.cpp
    tests/unit/m3_mock_http.hpp tests/unit/m3_env.hpp)
  foreach(_gt_m3 test_m3_brokers test_m3_sidecar test_m3_fixes)
    target_link_libraries(${_gt_m3} PRIVATE gt_broker gt_doctest)
    target_compile_definitions(${_gt_m3} PRIVATE GT_PYTHON="${Python3_EXECUTABLE}"
      GT_SIDECAR_DIR="${PROJECT_SOURCE_DIR}/../broker_sidecar")
    gt_strict_warnings(${_gt_m3})
  endforeach()

  # M4-A: trading spine scenarios (real temp SQLite ledgers + PaperBroker + fault-injecting IBroker + the REAL
  # ShioajiTWBroker against fake_sidecar.py) and the calculator golden parity (tools/parity/gen_golden_m4a.py).
  add_executable(test_m4a_calculator tests/unit/test_m4a_calculator.cpp
    tests/unit/golden_support.hpp tests/unit/golden_support.cpp)
  target_link_libraries(test_m4a_calculator PRIVATE gt_engine gt_doctest)
  target_compile_definitions(test_m4a_calculator PRIVATE GT_GOLDEN_DIR="${PROJECT_SOURCE_DIR}/tests/golden")
  gt_strict_warnings(test_m4a_calculator)
  # M4-B: grid bots, intents + compensation queue, TW / US protections, the multi-account manager + monitor.
  # M4-C1: custom ETF engine (CRUD / NAV / plan / basket trades / queue / K-bars) and custom-ETF grid bots.
  foreach(_gt_m4 test_m4a_spine test_m4a_fills test_m4a_recovery test_m4b_bots test_m4b_intents_comp test_m4b_protections
          test_m4b_manager test_m4c_etf test_m4c_etf_bot)
    add_executable(${_gt_m4} tests/unit/${_gt_m4}.cpp tests/unit/m4a_support.hpp tests/unit/m4b_support.hpp tests/unit/m3_mock_http.hpp
      tests/unit/m3_env.hpp)
    target_link_libraries(${_gt_m4} PRIVATE gt_engine gt_doctest)
    target_compile_definitions(${_gt_m4} PRIVATE GT_PYTHON="${Python3_EXECUTABLE}"
      GT_SIDECAR_DIR="${PROJECT_SOURCE_DIR}/../broker_sidecar")
    gt_strict_warnings(${_gt_m4})
  endforeach()

  # >>> M4-C1 test_m4c_notify (owned by the notify agent: edit only between these two marker lines)
  # M4-C1: Telegram formatting (byte-exact texts + the Phase 20 wording sweep over all 7 accounts) and the client /
  # notifier against a scripted IHttpClient (zero network).
  add_executable(test_m4c_notify tests/unit/test_m4c_notify.cpp tests/unit/test_m4c_notify_telegram.cpp
    tests/unit/phase20_wording.hpp)
  target_link_libraries(test_m4c_notify PRIVATE gt_notify gt_doctest)
  gt_strict_warnings(test_m4c_notify)
  add_test(NAME m4c_notify COMMAND test_m4c_notify)
  set_tests_properties(m4c_notify PROPERTIES TIMEOUT 900)
  # <<< M4-C1 test_m4c_notify

  add_test(NAME m0_smoke COMMAND test_m0_smoke)
  add_test(NAME m0_probe_self_test COMMAND gridtrader_m0_probe --self-test)
  add_test(NAME m1_core COMMAND test_m1_core)
  add_test(NAME m1_market COMMAND test_m1_market)
  add_test(NAME m1_golden COMMAND test_m1_golden)
  add_test(NAME m2_storage COMMAND test_m2_storage)
  add_test(NAME m2_http_ws COMMAND test_m2_http_ws)
  set_tests_properties(m2_http_ws PROPERTIES TIMEOUT 900)  # ASan: each 120k-iteration PBKDF2 takes seconds
  add_test(NAME m3_feeds COMMAND test_m3_feeds)
  add_test(NAME m3_brokers COMMAND test_m3_brokers)
  add_test(NAME m3_sidecar COMMAND test_m3_sidecar)
  add_test(NAME m3_fixes COMMAND test_m3_fixes)
  set_tests_properties(m3_brokers m3_sidecar m3_fixes PROPERTIES TIMEOUT 900)
  add_test(NAME m4a_calculator COMMAND test_m4a_calculator)
  add_test(NAME m4a_spine COMMAND test_m4a_spine)
  add_test(NAME m4a_fills COMMAND test_m4a_fills)
  add_test(NAME m4a_recovery COMMAND test_m4a_recovery)
  add_test(NAME m4b_bots COMMAND test_m4b_bots)
  add_test(NAME m4b_intents_comp COMMAND test_m4b_intents_comp)
  add_test(NAME m4b_protections COMMAND test_m4b_protections)
  add_test(NAME m4b_manager COMMAND test_m4b_manager)
  add_test(NAME m4c_etf COMMAND test_m4c_etf)
  add_test(NAME m4c_etf_bot COMMAND test_m4c_etf_bot)
  set_tests_properties(m4a_calculator m4a_spine m4a_fills m4a_recovery m4b_bots m4b_intents_comp m4b_protections m4b_manager
    m4c_etf m4c_etf_bot PROPERTIES TIMEOUT 900)
  set(_gt_cpp_tests m0_smoke m0_probe_self_test m1_core m1_market m1_golden m2_storage m2_http_ws m3_feeds m3_brokers
    m3_sidecar m3_fixes m4a_calculator m4a_spine m4a_fills m4a_recovery m4b_bots m4b_intents_comp m4b_protections m4b_manager
    m4c_etf m4c_etf_bot m4c_notify)

  # M4-C2: the live server end to end (real AppServer on loopback :0, all 54 routes, write guard, /ws, SPA, security).
  add_executable(test_m4c_api tests/unit/test_m4c_api.cpp tests/unit/test_m4c_api_more.cpp tests/unit/m4c_api_support.hpp
    tests/unit/m2_http_client.hpp tests/unit/m2_http_client.cpp tests/unit/m3_mock_http.hpp)
  target_link_libraries(test_m4c_api PRIVATE gt_api gt_doctest gt_asio)
  gt_strict_warnings(test_m4c_api)
  add_test(NAME m4c_api COMMAND test_m4c_api)
  set_tests_properties(m4c_api PROPERTIES TIMEOUT 900)
  list(APPEND _gt_cpp_tests m4c_api)

  # >>> M4-C2 ops-settings tests (owned by the ops-settings agent: edit only between these two marker lines)
  # M4-C2: settings writer (field routing / byte layout), ledger reset, paper sandbox reset, apply_settings, demo seed.
  add_executable(test_m4c_ops_settings tests/unit/test_m4c_ops_settings.cpp tests/unit/m4a_support.hpp
    tests/unit/m4b_support.hpp tests/unit/m3_mock_http.hpp tests/unit/m3_env.hpp tests/unit/phase20_wording.hpp)
  target_link_libraries(test_m4c_ops_settings PRIVATE gt_engine gt_doctest)
  target_compile_definitions(test_m4c_ops_settings PRIVATE GT_PYTHON="${Python3_EXECUTABLE}"
    GT_SIDECAR_DIR="${PROJECT_SOURCE_DIR}/../broker_sidecar")
  gt_strict_warnings(test_m4c_ops_settings)
  add_test(NAME m4c_ops_settings COMMAND test_m4c_ops_settings)
  set_tests_properties(m4c_ops_settings PROPERTIES TIMEOUT 900)
  list(APPEND _gt_cpp_tests m4c_ops_settings)
  # <<< M4-C2 ops-settings tests

  # >>> M4-C2 ops-orders tests (owned by the ops-orders agent: edit only between these two marker lines)
  # M4-C2: bot / spot previews (US + TW, custom-ETF bot) and the manual-fill reversal (bot / spot / refusals).
  add_executable(test_m4c_ops_orders tests/unit/test_m4c_ops_orders.cpp tests/unit/m4a_support.hpp tests/unit/m4b_support.hpp
    tests/unit/m3_mock_http.hpp tests/unit/m3_env.hpp tests/unit/phase20_wording.hpp)
  target_link_libraries(test_m4c_ops_orders PRIVATE gt_engine gt_doctest)
  target_compile_definitions(test_m4c_ops_orders PRIVATE GT_PYTHON="${Python3_EXECUTABLE}"
    GT_SIDECAR_DIR="${PROJECT_SOURCE_DIR}/../broker_sidecar")
  gt_strict_warnings(test_m4c_ops_orders)
  add_test(NAME m4c_ops_orders COMMAND test_m4c_ops_orders)
  set_tests_properties(m4c_ops_orders PROPERTIES TIMEOUT 900)
  list(APPEND _gt_cpp_tests m4c_ops_orders)
  # <<< M4-C2 ops-orders tests

  # >>> M4-C2 synth tests (owned by the synth agent: edit only between these two marker lines)
  # M4-C2: fallback quotes + synthetic K-bars bit-exact against tests/golden/synth_kbars.json (gen_golden_synth.py).
  add_executable(test_m4c_synth tests/unit/test_m4c_synth.cpp tests/unit/golden_support.hpp
    tests/unit/golden_support.cpp tests/unit/m3_mock_http.hpp)
  target_link_libraries(test_m4c_synth PRIVATE gt_engine gt_doctest)
  target_compile_definitions(test_m4c_synth PRIVATE GT_GOLDEN_DIR="${PROJECT_SOURCE_DIR}/tests/golden")
  gt_strict_warnings(test_m4c_synth)
  add_test(NAME m4c_synth COMMAND test_m4c_synth)
  set_tests_properties(m4c_synth PROPERTIES TIMEOUT 900)
  list(APPEND _gt_cpp_tests m4c_synth)
  # <<< M4-C2 synth tests

  # M4-Fix-1: red-team audit wave 1 regressions (P0-1..3, P1-1..12, P2-1/4/12). Three executables so each fix group
  # (orders/money, broker/ops, ETF/corp-actions) builds and runs independently.
  foreach(_gt_fix test_m4_audit_fix1 test_m4_audit_fix1_broker test_m4_audit_fix1_etf)
    add_executable(${_gt_fix} tests/unit/${_gt_fix}.cpp tests/unit/m4a_support.hpp tests/unit/m4b_support.hpp
      tests/unit/m4c_api_support.hpp tests/unit/m2_http_client.hpp tests/unit/m2_http_client.cpp
      tests/unit/m3_mock_http.hpp tests/unit/m3_env.hpp)
    target_link_libraries(${_gt_fix} PRIVATE gt_api gt_doctest gt_asio)
    target_compile_definitions(${_gt_fix} PRIVATE GT_PYTHON="${Python3_EXECUTABLE}"
      GT_SIDECAR_DIR="${PROJECT_SOURCE_DIR}/../broker_sidecar")
    gt_strict_warnings(${_gt_fix})
  endforeach()
  add_test(NAME m4_audit_fix1 COMMAND test_m4_audit_fix1)
  add_test(NAME m4_audit_fix1_broker COMMAND test_m4_audit_fix1_broker)
  add_test(NAME m4_audit_fix1_etf COMMAND test_m4_audit_fix1_etf)
  set_tests_properties(m4_audit_fix1 m4_audit_fix1_broker m4_audit_fix1_etf PROPERTIES TIMEOUT 900)
  list(APPEND _gt_cpp_tests m4_audit_fix1 m4_audit_fix1_broker m4_audit_fix1_etf)

  # M4-Fix-2: red-team audit wave 2 regressions (P1-13..P1-23, P2-27/28/30/34/35). One executable per fix group:
  #   test_m4_audit_fix2      orders / money      P1-15 P1-16 P1-21 P1-22
  #   test_m4_audit_fix2_us   US trigger grade    P1-13 P1-14
  #   test_m4_audit_fix2_ops  concurrency / ops   P1-17 P1-19 P2-34 P2-35
  #   test_m4_audit_fix2_api  HTTP / process      P1-18 P1-20 P2-27 P2-28 P2-30
  #   test_m4_audit_fix2_etf  ETF bot exit        P1-23
  foreach(_gt_fix test_m4_audit_fix2 test_m4_audit_fix2_us test_m4_audit_fix2_ops test_m4_audit_fix2_api
          test_m4_audit_fix2_etf)
    add_executable(${_gt_fix} tests/unit/${_gt_fix}.cpp tests/unit/m4a_support.hpp tests/unit/m4b_support.hpp
      tests/unit/m4c_api_support.hpp tests/unit/m2_http_client.hpp tests/unit/m2_http_client.cpp
      tests/unit/m3_mock_http.hpp tests/unit/m3_env.hpp)
    target_link_libraries(${_gt_fix} PRIVATE gt_api gt_doctest gt_asio)
    target_compile_definitions(${_gt_fix} PRIVATE GT_PYTHON="${Python3_EXECUTABLE}"
      GT_SIDECAR_DIR="${PROJECT_SOURCE_DIR}/../broker_sidecar")
    gt_strict_warnings(${_gt_fix})
  endforeach()
  add_test(NAME m4_audit_fix2 COMMAND test_m4_audit_fix2)
  add_test(NAME m4_audit_fix2_us COMMAND test_m4_audit_fix2_us)
  add_test(NAME m4_audit_fix2_ops COMMAND test_m4_audit_fix2_ops)
  add_test(NAME m4_audit_fix2_api COMMAND test_m4_audit_fix2_api)
  add_test(NAME m4_audit_fix2_etf COMMAND test_m4_audit_fix2_etf)
  set_tests_properties(m4_audit_fix2 m4_audit_fix2_us m4_audit_fix2_ops m4_audit_fix2_api m4_audit_fix2_etf
    PROPERTIES TIMEOUT 900)
  list(APPEND _gt_cpp_tests m4_audit_fix2 m4_audit_fix2_us m4_audit_fix2_ops m4_audit_fix2_api m4_audit_fix2_etf)

  # M5: eval_mode = event - QuoteBoard listeners, the watcher index, the coalescing EventDispatcher (instant touch /
  # trailing exit, 10k-tick bursts, ETF constituent fan-in, rejected-update filters, kill preemption, sidecar
  # kill-and-recover drill, --eval-mode event + AppServer lifecycle) and the tick -> place_order latency benchmark
  # (p50 / p95 / p99 / max; Release + Linux asserts p99 < 1 ms).
  add_executable(test_m5_event tests/unit/test_m5_event.cpp tests/unit/test_m5_event_live.cpp tests/unit/m5_support.hpp
    tests/unit/m4a_support.hpp tests/unit/m4b_support.hpp tests/unit/m4c_api_support.hpp tests/unit/m2_http_client.hpp
    tests/unit/m2_http_client.cpp tests/unit/m3_mock_http.hpp tests/unit/m3_env.hpp)
  add_executable(bench_m5_event_latency tests/unit/bench_m5_event_latency.cpp tests/unit/m5_support.hpp
    tests/unit/m4a_support.hpp tests/unit/m4b_support.hpp tests/unit/m3_mock_http.hpp tests/unit/m3_env.hpp)
  foreach(_gt_m5 test_m5_event bench_m5_event_latency)
    target_link_libraries(${_gt_m5} PRIVATE gt_api gt_doctest gt_asio)
    target_compile_definitions(${_gt_m5} PRIVATE GT_PYTHON="${Python3_EXECUTABLE}"
      GT_SIDECAR_DIR="${PROJECT_SOURCE_DIR}/../broker_sidecar")
    gt_strict_warnings(${_gt_m5})
  endforeach()
  add_test(NAME m5_event COMMAND test_m5_event)
  add_test(NAME m5_event_latency COMMAND bench_m5_event_latency)
  set_tests_properties(m5_event m5_event_latency PROPERTIES TIMEOUT 900)
  list(APPEND _gt_cpp_tests m5_event m5_event_latency)

  # M5-Fix: M5 red-team audit regressions.  test_m5_audit_fix = the six P1 regressions (P1-A..P1-F); one executable per
  # fix group for its P2 / supporting regressions (each group's fixtures live in tests/unit/m5fix_<group>_support.hpp):
  #   test_m5fix_cash    P1-A P2-1 P2-2                cash-block back-off, forced balance refresh throttle, sync throttle
  #   test_m5fix_exits   P1-B P1-D P2-15               prior-day Tier-3 carry-over, ex-dividend exit freeze, atomic dedup
  #   test_m5fix_orders  P1-C P2-11 (ETF queue guard)  broker-app cancel roll guard, kill-sweep isolation
  #   test_m5fix_broker  P1-E P2-7 P2-10 P2-12         US trigger grade source, adapter caches, UTF-8, subscriptions
  #   test_m5fix_ops     P1-F P2-3 P2-6 P2-9 P2-17     cross-engine lock, dispatcher, CLI, startup / shutdown order
  foreach(_gt_fix test_m5_audit_fix test_m5fix_cash test_m5fix_exits test_m5fix_orders test_m5fix_broker test_m5fix_ops test_live_quote_push test_position_protections test_screener_watchlist test_wave0_p0_fixes test_wave0_p1_fixes test_wave0_p2_fixes test_wave0_p3_fixes test_wave0_p4_fixes test_wave0_p5_fixes test_wave0_p5_ops_api test_wave0_p6_fixes test_wave0_p7_fixes test_wave0_p8_fixes test_wave0_p9_fixes test_wave0_p10_fixes test_wave0_p11_fixes test_stage2_classic_grid test_classic_grid_ai test_orderbook_audit_fixes test_self_healing_reconcile test_settlement_recovery test_settlement_fallback test_settlement_p1_fixes test_bot_reserve_guard test_d12_audit_fixes test_audit_20261215_fixes test_audit_20261215_p1_fixes test_audit_20261218_p1_fixes test_audit_20261221_p1_fixes test_native_shioaji_transport test_native_shioaji_v181_guards test_native_shioaji_r3_redteam test_native_shioaji_r4_redteam test_native_shioaji_r5_redteam test_native_shioaji_r5_accounting test_native_shioaji_r6_wave8_broker test_native_shioaji_r6_wave8_engine test_native_shioaji_r7_wave9_broker test_native_shioaji_r7_wave9_engine test_native_shioaji_r8_wave10_broker test_native_shioaji_r8_wave10_engine test_native_shioaji_r9_wave11_broker test_native_shioaji_r9_wave11_engine test_native_shioaji_r10_wave12_broker test_native_shioaji_r10_wave12_engine test_native_shioaji_r11_wave13_broker test_native_shioaji_r11_wave13_engine test_native_shioaji_r12_wave14_broker test_native_shioaji_r12_wave14_engine test_native_shioaji_r13_wave15_broker test_native_shioaji_r13_wave15_engine test_native_shioaji_r14_wave16_broker test_native_shioaji_r14_wave16_engine test_native_shioaji_r15_wave17_engine
          test_native_shioaji_r16_wave18_broker test_native_shioaji_r16_wave18_engine test_native_shioaji_r17_wave19_broker test_native_shioaji_r17_wave19_engine
          test_native_shioaji_r18_wave20_broker test_native_shioaji_r18_wave20_engine
          test_native_shioaji_r19_wave21_engine test_native_shioaji_r20_wave22_engine test_native_shioaji_r21_wave23_engine
          test_wave24_broker_safety test_wave24_engine_accounting
          test_wave25_broker_quote_safety test_wave25_engine_accounting_etf
          test_wave26_broker_quote_safety test_wave26_engine_etf_accounting
          test_wave27_broker_cancel_quote test_wave27_engine_etf_routes
          test_wave28_broker_cancel_quote test_wave28_engine_etf_routes
          test_wave29_broker_cancel_quote test_wave29_engine_etf_routes
          test_wave30_broker_quote_cancel test_wave30_engine_etf_routes
          test_wave31_broker_quote_cancel test_wave31_engine_etf_routes)
    add_executable(${_gt_fix} tests/unit/${_gt_fix}.cpp tests/unit/m5_support.hpp tests/unit/m4a_support.hpp
      tests/unit/m4b_support.hpp tests/unit/m4c_api_support.hpp tests/unit/m2_http_client.hpp tests/unit/m2_http_client.cpp
      tests/unit/m3_mock_http.hpp tests/unit/m3_env.hpp)
    target_link_libraries(${_gt_fix} PRIVATE gt_api gt_doctest gt_asio)
    target_compile_definitions(${_gt_fix} PRIVATE GT_PYTHON="${Python3_EXECUTABLE}"
      GT_SIDECAR_DIR="${PROJECT_SOURCE_DIR}/../broker_sidecar")
    gt_strict_warnings(${_gt_fix})
  endforeach()
  add_test(NAME m5_audit_fix COMMAND test_m5_audit_fix)
  add_test(NAME m5fix_cash COMMAND test_m5fix_cash)
  add_test(NAME m5fix_exits COMMAND test_m5fix_exits)
  add_test(NAME m5fix_orders COMMAND test_m5fix_orders)
  add_test(NAME m5fix_broker COMMAND test_m5fix_broker)
  add_test(NAME m5fix_ops COMMAND test_m5fix_ops)
  add_test(NAME live_quote_push COMMAND test_live_quote_push)
  add_test(NAME position_protections COMMAND test_position_protections)
  add_test(NAME screener_watchlist COMMAND test_screener_watchlist)
  add_test(NAME wave0_p0_fixes COMMAND test_wave0_p0_fixes)
  add_test(NAME wave0_p1_fixes COMMAND test_wave0_p1_fixes)
  add_test(NAME wave0_p2_fixes COMMAND test_wave0_p2_fixes)
  add_test(NAME wave0_p3_fixes COMMAND test_wave0_p3_fixes)
  add_test(NAME wave0_p4_fixes COMMAND test_wave0_p4_fixes)
  add_test(NAME wave0_p5_fixes COMMAND test_wave0_p5_fixes)
  add_test(NAME wave0_p5_ops_api COMMAND test_wave0_p5_ops_api)
  add_test(NAME wave0_p6_fixes COMMAND test_wave0_p6_fixes)
  add_test(NAME wave0_p7_fixes COMMAND test_wave0_p7_fixes)
  add_test(NAME wave0_p8_fixes COMMAND test_wave0_p8_fixes)
  add_test(NAME wave0_p9_fixes COMMAND test_wave0_p9_fixes)
  add_test(NAME wave0_p10_fixes COMMAND test_wave0_p10_fixes)
  add_test(NAME wave0_p11_fixes COMMAND test_wave0_p11_fixes)
  add_test(NAME stage2_classic_grid COMMAND test_stage2_classic_grid)
  add_test(NAME classic_grid_ai COMMAND test_classic_grid_ai)
  add_test(NAME orderbook_audit_fixes COMMAND test_orderbook_audit_fixes)
  add_test(NAME self_healing_reconcile COMMAND test_self_healing_reconcile)
  add_test(NAME settlement_recovery COMMAND test_settlement_recovery)
  add_test(NAME settlement_fallback COMMAND test_settlement_fallback)
  add_test(NAME settlement_p1_fixes COMMAND test_settlement_p1_fixes)
  add_test(NAME bot_reserve_guard COMMAND test_bot_reserve_guard)
  add_test(NAME d12_audit_fixes COMMAND test_d12_audit_fixes)
  add_test(NAME audit_20261215_fixes COMMAND test_audit_20261215_fixes)
  add_test(NAME audit_20261215_p1_fixes COMMAND test_audit_20261215_p1_fixes)
  add_test(NAME audit_20261218_p1_fixes COMMAND test_audit_20261218_p1_fixes)
  add_test(NAME audit_20261221_p1_fixes COMMAND test_audit_20261221_p1_fixes)
  add_test(NAME native_shioaji_transport COMMAND test_native_shioaji_transport)
  add_test(NAME native_shioaji_v181_guards COMMAND test_native_shioaji_v181_guards)
  add_test(NAME native_shioaji_r3_redteam COMMAND test_native_shioaji_r3_redteam)
  add_test(NAME native_shioaji_r4_redteam COMMAND test_native_shioaji_r4_redteam)
  add_test(NAME native_shioaji_r5_redteam COMMAND test_native_shioaji_r5_redteam)
  add_test(NAME native_shioaji_r5_accounting COMMAND test_native_shioaji_r5_accounting)
  add_test(NAME native_shioaji_r6_wave8_broker COMMAND test_native_shioaji_r6_wave8_broker)
  add_test(NAME native_shioaji_r6_wave8_engine COMMAND test_native_shioaji_r6_wave8_engine)
  add_test(NAME native_shioaji_r7_wave9_broker COMMAND test_native_shioaji_r7_wave9_broker)
  add_test(NAME native_shioaji_r7_wave9_engine COMMAND test_native_shioaji_r7_wave9_engine)
  add_test(NAME native_shioaji_r8_wave10_broker COMMAND test_native_shioaji_r8_wave10_broker)
  add_test(NAME native_shioaji_r8_wave10_engine COMMAND test_native_shioaji_r8_wave10_engine)
  add_test(NAME native_shioaji_r9_wave11_broker COMMAND test_native_shioaji_r9_wave11_broker)
  add_test(NAME native_shioaji_r9_wave11_engine COMMAND test_native_shioaji_r9_wave11_engine)
  add_test(NAME native_shioaji_r10_wave12_broker COMMAND test_native_shioaji_r10_wave12_broker)
  add_test(NAME native_shioaji_r10_wave12_engine COMMAND test_native_shioaji_r10_wave12_engine)
  add_test(NAME native_shioaji_r11_wave13_broker COMMAND test_native_shioaji_r11_wave13_broker)
  add_test(NAME native_shioaji_r11_wave13_engine COMMAND test_native_shioaji_r11_wave13_engine)
  add_test(NAME native_shioaji_r12_wave14_broker COMMAND test_native_shioaji_r12_wave14_broker)
  add_test(NAME native_shioaji_r12_wave14_engine COMMAND test_native_shioaji_r12_wave14_engine)
  add_test(NAME native_shioaji_r13_wave15_broker COMMAND test_native_shioaji_r13_wave15_broker)
  add_test(NAME native_shioaji_r13_wave15_engine COMMAND test_native_shioaji_r13_wave15_engine)
  add_test(NAME native_shioaji_r14_wave16_broker COMMAND test_native_shioaji_r14_wave16_broker)
  add_test(NAME native_shioaji_r14_wave16_engine COMMAND test_native_shioaji_r14_wave16_engine)
  add_test(NAME native_shioaji_r15_wave17_engine COMMAND test_native_shioaji_r15_wave17_engine)
  add_test(NAME native_shioaji_r16_wave18_engine COMMAND test_native_shioaji_r16_wave18_engine)
  set_tests_properties(native_shioaji_r16_wave18_engine PROPERTIES TIMEOUT 900)
  list(APPEND _gt_cpp_tests native_shioaji_r16_wave18_engine)
  add_test(NAME native_shioaji_r16_wave18_broker COMMAND test_native_shioaji_r16_wave18_broker)
  set_tests_properties(native_shioaji_r16_wave18_broker PROPERTIES TIMEOUT 900)
  list(APPEND _gt_cpp_tests native_shioaji_r16_wave18_broker)
  add_test(NAME native_shioaji_r17_wave19_broker COMMAND test_native_shioaji_r17_wave19_broker)
  set_tests_properties(native_shioaji_r17_wave19_broker PROPERTIES TIMEOUT 900)
  list(APPEND _gt_cpp_tests native_shioaji_r17_wave19_broker)
  add_test(NAME native_shioaji_r17_wave19_engine COMMAND test_native_shioaji_r17_wave19_engine)
  set_tests_properties(native_shioaji_r17_wave19_engine PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests native_shioaji_r17_wave19_engine)
  add_test(NAME native_shioaji_r18_wave20_broker COMMAND test_native_shioaji_r18_wave20_broker)
  set_tests_properties(native_shioaji_r18_wave20_broker PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests native_shioaji_r18_wave20_broker)
  add_test(NAME native_shioaji_r18_wave20_engine COMMAND test_native_shioaji_r18_wave20_engine)
  set_tests_properties(native_shioaji_r18_wave20_engine PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests native_shioaji_r18_wave20_engine)
  add_test(NAME native_shioaji_r19_wave21_engine COMMAND test_native_shioaji_r19_wave21_engine)
  set_tests_properties(native_shioaji_r19_wave21_engine PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests native_shioaji_r19_wave21_engine)
  add_test(NAME native_shioaji_r20_wave22_engine COMMAND test_native_shioaji_r20_wave22_engine)
  set_tests_properties(native_shioaji_r20_wave22_engine PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests native_shioaji_r20_wave22_engine)
  add_test(NAME native_shioaji_r21_wave23_engine COMMAND test_native_shioaji_r21_wave23_engine)
  set_tests_properties(native_shioaji_r21_wave23_engine PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests native_shioaji_r21_wave23_engine)
  add_test(NAME wave24_broker_safety COMMAND test_wave24_broker_safety)
  set_tests_properties(wave24_broker_safety PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests wave24_broker_safety)
  add_test(NAME wave24_engine_accounting COMMAND test_wave24_engine_accounting)
  set_tests_properties(wave24_engine_accounting PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests wave24_engine_accounting)
  add_test(NAME wave25_broker_quote_safety COMMAND test_wave25_broker_quote_safety)
  set_tests_properties(wave25_broker_quote_safety PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests wave25_broker_quote_safety)
  add_test(NAME wave25_engine_accounting_etf COMMAND test_wave25_engine_accounting_etf)
  set_tests_properties(wave25_engine_accounting_etf PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests wave25_engine_accounting_etf)
  add_test(NAME wave26_broker_quote_safety COMMAND test_wave26_broker_quote_safety)
  set_tests_properties(wave26_broker_quote_safety PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests wave26_broker_quote_safety)
  add_test(NAME wave26_engine_etf_accounting COMMAND test_wave26_engine_etf_accounting)
  set_tests_properties(wave26_engine_etf_accounting PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests wave26_engine_etf_accounting)
  add_test(NAME wave27_broker_cancel_quote COMMAND test_wave27_broker_cancel_quote)
  set_tests_properties(wave27_broker_cancel_quote PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests wave27_broker_cancel_quote)
  add_test(NAME wave27_engine_etf_routes COMMAND test_wave27_engine_etf_routes)
  set_tests_properties(wave27_engine_etf_routes PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests wave27_engine_etf_routes)
  add_test(NAME wave28_broker_cancel_quote COMMAND test_wave28_broker_cancel_quote)
  set_tests_properties(wave28_broker_cancel_quote PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests wave28_broker_cancel_quote)
  add_test(NAME wave28_engine_etf_routes COMMAND test_wave28_engine_etf_routes)
  set_tests_properties(wave28_engine_etf_routes PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests wave28_engine_etf_routes)
  add_test(NAME wave29_broker_cancel_quote COMMAND test_wave29_broker_cancel_quote)
  set_tests_properties(wave29_broker_cancel_quote PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests wave29_broker_cancel_quote)
  add_test(NAME wave29_engine_etf_routes COMMAND test_wave29_engine_etf_routes)
  set_tests_properties(wave29_engine_etf_routes PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests wave29_engine_etf_routes)
  add_test(NAME wave30_broker_quote_cancel COMMAND test_wave30_broker_quote_cancel)
  set_tests_properties(wave30_broker_quote_cancel PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests wave30_broker_quote_cancel)
  add_test(NAME wave30_engine_etf_routes COMMAND test_wave30_engine_etf_routes)
  set_tests_properties(wave30_engine_etf_routes PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests wave30_engine_etf_routes)
  add_test(NAME wave31_broker_quote_cancel COMMAND test_wave31_broker_quote_cancel)
  set_tests_properties(wave31_broker_quote_cancel PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests wave31_broker_quote_cancel)
  add_test(NAME wave31_engine_etf_routes COMMAND test_wave31_engine_etf_routes)
  set_tests_properties(wave31_engine_etf_routes PROPERTIES TIMEOUT 900 LABELS gate)
  list(APPEND _gt_cpp_tests wave31_engine_etf_routes)
  set_tests_properties(native_shioaji_r15_wave17_engine PROPERTIES TIMEOUT 900)
  list(APPEND _gt_cpp_tests native_shioaji_r15_wave17_engine)
  set_tests_properties(native_shioaji_r14_wave16_engine PROPERTIES TIMEOUT 900)
  list(APPEND _gt_cpp_tests native_shioaji_r14_wave16_engine)
  set_tests_properties(native_shioaji_r14_wave16_broker PROPERTIES TIMEOUT 900)
  list(APPEND _gt_cpp_tests native_shioaji_r14_wave16_broker)
  set_tests_properties(m5_audit_fix m5fix_cash m5fix_exits m5fix_orders m5fix_broker m5fix_ops live_quote_push position_protections screener_watchlist wave0_p0_fixes wave0_p1_fixes wave0_p2_fixes wave0_p3_fixes wave0_p4_fixes wave0_p5_fixes wave0_p5_ops_api wave0_p6_fixes wave0_p7_fixes wave0_p8_fixes wave0_p9_fixes wave0_p10_fixes wave0_p11_fixes stage2_classic_grid classic_grid_ai orderbook_audit_fixes self_healing_reconcile settlement_recovery settlement_fallback settlement_p1_fixes bot_reserve_guard d12_audit_fixes audit_20261215_fixes audit_20261215_p1_fixes audit_20261218_p1_fixes audit_20261221_p1_fixes native_shioaji_transport native_shioaji_v181_guards native_shioaji_r3_redteam native_shioaji_r4_redteam native_shioaji_r5_redteam native_shioaji_r5_accounting native_shioaji_r6_wave8_broker native_shioaji_r6_wave8_engine native_shioaji_r7_wave9_broker native_shioaji_r7_wave9_engine native_shioaji_r8_wave10_broker native_shioaji_r8_wave10_engine native_shioaji_r9_wave11_broker native_shioaji_r9_wave11_engine native_shioaji_r10_wave12_broker native_shioaji_r10_wave12_engine native_shioaji_r11_wave13_broker native_shioaji_r11_wave13_engine native_shioaji_r12_wave14_broker native_shioaji_r12_wave14_engine native_shioaji_r13_wave15_broker native_shioaji_r13_wave15_engine PROPERTIES TIMEOUT 900)
  list(APPEND _gt_cpp_tests m5_audit_fix m5fix_cash m5fix_exits m5fix_orders m5fix_broker m5fix_ops live_quote_push position_protections screener_watchlist wave0_p0_fixes wave0_p1_fixes wave0_p2_fixes wave0_p3_fixes wave0_p4_fixes wave0_p5_fixes wave0_p5_ops_api wave0_p6_fixes wave0_p7_fixes wave0_p8_fixes wave0_p9_fixes wave0_p10_fixes wave0_p11_fixes stage2_classic_grid classic_grid_ai orderbook_audit_fixes self_healing_reconcile settlement_recovery settlement_fallback settlement_p1_fixes bot_reserve_guard d12_audit_fixes audit_20261215_fixes audit_20261215_p1_fixes audit_20261218_p1_fixes audit_20261221_p1_fixes native_shioaji_transport native_shioaji_v181_guards native_shioaji_r3_redteam native_shioaji_r4_redteam native_shioaji_r5_redteam native_shioaji_r5_accounting native_shioaji_r6_wave8_broker native_shioaji_r6_wave8_engine native_shioaji_r7_wave9_broker native_shioaji_r7_wave9_engine native_shioaji_r8_wave10_broker native_shioaji_r8_wave10_engine native_shioaji_r9_wave11_broker native_shioaji_r9_wave11_engine native_shioaji_r10_wave12_broker native_shioaji_r10_wave12_engine native_shioaji_r11_wave13_broker native_shioaji_r11_wave13_engine native_shioaji_r12_wave14_broker native_shioaji_r12_wave14_engine native_shioaji_r13_wave15_broker native_shioaji_r13_wave15_engine)

  add_test(NAME policy_no_float COMMAND "${Python3_EXECUTABLE}" -I -B "${_gt_float_script}" ${_gt_float_args})
  add_test(NAME policy_no_float_self_test COMMAND "${Python3_EXECUTABLE}" -I -B "${_gt_float_script}" --self-test)
  add_test(NAME policy_source COMMAND "${Python3_EXECUTABLE}" -I -B "${_gt_source_script}" ${_gt_source_args})
  add_test(NAME policy_source_self_test COMMAND "${Python3_EXECUTABLE}" -I -B "${_gt_source_script}" --self-test)
  add_test(NAME sidecar_m0
    COMMAND "${Python3_EXECUTABLE}" -I -B "${PROJECT_SOURCE_DIR}/tests/test_sidecar_m0.py")
  set_tests_properties(sidecar_m0 PROPERTIES TIMEOUT 300)
  set(_gt_gate_tests ${_gt_cpp_tests} policy_no_float policy_no_float_self_test policy_source policy_source_self_test
    sidecar_m0)

  # Cross-language SQLite + Pydantic round trip (needs the Python backend's pydantic: backend/.venv on Windows).
  set(_gt_backend_venv_py "${PROJECT_SOURCE_DIR}/../backend/.venv/Scripts/python.exe")
  if(WIN32 AND EXISTS "${_gt_backend_venv_py}")
    add_test(NAME m2_db_roundtrip
      COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tools/parity/db_roundtrip.py"
              --tool "$<TARGET_FILE:gt_db_roundtrip>")
    set_tests_properties(m2_db_roundtrip PROPERTIES TIMEOUT 600)
    list(APPEND _gt_gate_tests m2_db_roundtrip)
  endif()

  if(GT_GLIBC_MAX)
    add_test(NAME check_glibc
      COMMAND sh "${PROJECT_SOURCE_DIR}/cmake/check_glibc.sh" "$<TARGET_FILE:gridtrader_m0_probe>" "${GT_GLIBC_MAX}")
    add_test(NAME check_glibc_server
      COMMAND sh "${PROJECT_SOURCE_DIR}/cmake/check_glibc.sh" "$<TARGET_FILE:gridtrader_cpp>" "${GT_GLIBC_MAX}")
    list(APPEND _gt_gate_tests check_glibc check_glibc_server)
  endif()
  set_tests_properties(${_gt_gate_tests} PROPERTIES LABELS gate)
  set_tests_properties(m5_event_latency PROPERTIES RUN_SERIAL TRUE)
  set_tests_properties(m2_http_ws m4c_api m4a_recovery m4_audit_fix2_api m4_audit_fix2_ops
    wave0_p5_ops_api wave0_p6_fixes screener_watchlist PROPERTIES RESOURCE_LOCK http_ports)

  if(GT_SANITIZE)
    set_tests_properties(${_gt_cpp_tests} PROPERTIES ENVIRONMENT
      "ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:abort_on_error=0:detect_stack_use_after_return=1:check_initialization_order=1:strict_init_order=1;UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1")
  endif()
  if(GT_TSAN)
    set_tests_properties(${_gt_cpp_tests} PROPERTIES ENVIRONMENT
      "TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1:history_size=4")
  endif()
endif()

# ---------------------------------------------------------------------------------------------------------
# Deployable artifact (linux-release).  Order is the contract:
#   1. every gate test (C++ unit + golden, policy, sidecar, check_glibc) passes in THIS build;
#   2. check_glibc.sh validates the build-tree binary;
#   3. only then it is copied to a temp name in dist/, re-validated, compared and atomically renamed.
# A failure at any step leaves nothing unqualified in dist/.
# ---------------------------------------------------------------------------------------------------------
if(GT_GLIBC_MAX AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  if(NOT GT_BUILD_TESTS)
    message(FATAL_ERROR "gt_dist is test-gated: configure with GT_BUILD_TESTS=ON")
  endif()
  add_custom_target(gt_dist
    COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${CMAKE_BINARY_DIR}" -L gate --parallel 4 --output-on-failure --no-tests=error
    COMMAND sh "${PROJECT_SOURCE_DIR}/cmake/dist_install.sh" "$<TARGET_FILE:gridtrader_m0_probe>" "${GT_DIST_DIR}"
            "${GT_GLIBC_MAX}"
    COMMAND sh "${PROJECT_SOURCE_DIR}/cmake/dist_install.sh" "$<TARGET_FILE:gridtrader_cpp>" "${GT_DIST_DIR}"
            "${GT_GLIBC_MAX}"
    DEPENDS gridtrader_m0_probe gridtrader_cpp test_m0_smoke test_m1_core test_m1_market test_m1_golden
            test_m2_storage test_m2_http_ws test_m3_feeds test_m3_brokers test_m3_sidecar test_m3_fixes
            test_m4a_calculator test_m4a_spine test_m4a_fills test_m4a_recovery test_m4b_bots test_m4b_intents_comp
            test_m4b_protections test_m4b_manager test_m4c_etf test_m4c_etf_bot test_m4c_notify test_m4c_api
            test_m4c_ops_settings test_m4c_ops_orders test_m4c_synth
            test_m4_audit_fix1 test_m4_audit_fix1_broker test_m4_audit_fix1_etf
            test_m4_audit_fix2 test_m4_audit_fix2_us test_m4_audit_fix2_ops test_m4_audit_fix2_api test_m4_audit_fix2_etf
            test_m5_event bench_m5_event_latency
            test_m5_audit_fix test_m5fix_cash test_m5fix_exits test_m5fix_orders test_m5fix_broker test_m5fix_ops
            test_live_quote_push test_position_protections test_screener_watchlist test_wave0_p0_fixes test_wave0_p1_fixes test_wave0_p2_fixes test_wave0_p3_fixes test_wave0_p4_fixes test_wave0_p5_fixes test_wave0_p5_ops_api test_wave0_p6_fixes test_wave0_p7_fixes test_wave0_p8_fixes test_wave0_p9_fixes test_wave0_p10_fixes test_wave0_p11_fixes test_stage2_classic_grid test_classic_grid_ai test_orderbook_audit_fixes test_self_healing_reconcile test_settlement_recovery test_settlement_fallback test_settlement_p1_fixes test_bot_reserve_guard test_d12_audit_fixes test_audit_20261215_fixes test_audit_20261215_p1_fixes test_audit_20261218_p1_fixes test_audit_20261221_p1_fixes test_native_shioaji_transport test_native_shioaji_v181_guards test_native_shioaji_r3_redteam test_native_shioaji_r4_redteam test_native_shioaji_r5_redteam test_native_shioaji_r5_accounting test_native_shioaji_r6_wave8_broker test_native_shioaji_r6_wave8_engine test_native_shioaji_r7_wave9_broker test_native_shioaji_r7_wave9_engine test_native_shioaji_r8_wave10_broker test_native_shioaji_r8_wave10_engine test_native_shioaji_r9_wave11_broker test_native_shioaji_r9_wave11_engine test_native_shioaji_r10_wave12_broker test_native_shioaji_r10_wave12_engine test_native_shioaji_r11_wave13_broker test_native_shioaji_r11_wave13_engine test_native_shioaji_r12_wave14_broker test_native_shioaji_r12_wave14_engine test_native_shioaji_r13_wave15_broker test_native_shioaji_r13_wave15_engine
            test_native_shioaji_r14_wave16_broker test_native_shioaji_r14_wave16_engine test_native_shioaji_r15_wave17_engine
            test_native_shioaji_r16_wave18_broker test_native_shioaji_r16_wave18_engine
            test_native_shioaji_r17_wave19_broker test_native_shioaji_r17_wave19_engine
            test_native_shioaji_r18_wave20_broker test_native_shioaji_r18_wave20_engine
            test_native_shioaji_r19_wave21_engine
            test_native_shioaji_r20_wave22_engine
            test_native_shioaji_r21_wave23_engine
            test_wave24_broker_safety
            test_wave24_engine_accounting
            test_wave25_broker_quote_safety
            test_wave25_engine_accounting_etf
            test_wave26_broker_quote_safety
            test_wave26_engine_etf_accounting
            test_wave27_broker_cancel_quote
            test_wave27_engine_etf_routes
            test_wave28_broker_cancel_quote
            test_wave28_engine_etf_routes
            test_wave29_broker_cancel_quote
            test_wave29_engine_etf_routes
            test_wave30_broker_quote_cancel
            test_wave30_engine_etf_routes
            test_wave31_broker_quote_cancel
            test_wave31_engine_etf_routes
    COMMENT "gt_dist: gate tests -> check_glibc (build tree) -> publish to ${GT_DIST_DIR}"
    USES_TERMINAL
    VERBATIM)
  add_dependencies(gt_dist gt_policy_checks)
endif()
