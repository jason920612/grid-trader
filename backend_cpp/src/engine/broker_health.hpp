// GridTrader route C - M4 audit fix 1 (P1-1 / P1-6): the monitor's broker-connection and critical-alert stages.
//
//   health      main.py monitor step 0: a non-paper account whose broker has credentials (or is connected) is probed
//               every cycle - is_healthy() then check_session_health(); an unhealthy broker gets ensure_connected()
//               (the broker's own back-off), a successful reconnect forces an immediate reconcile.
//   transition  strategy_engine._report_broker_health_transition: broker_unhealthy_alert ONCE on the transition
//               (repeated at most every 10 min while down), broker_recovered_alert ONCE on recovery; the SinoPac
//               06:00-08:00 maintenance window stays silent (Shioaji only).  p0_guards._maybe_emit_ca_expiry_warning:
//               ca_expired_alert (every 6 h per Taipei day) / ca_expiry_warning (once per day).
//   reconcile   main.py step 4 Telegram texts on a reconcile report of a non-paper account: the mismatch alert
//               de-duplicated on (mismatches | cash diff) - an `unverified` cash leg reuses the previous cash part -,
//               the "對帳已恢復一致" text once when a reported mismatch clears, "[券商資金自動對齊]" on cash.auto_synced.
//   corrupt     strategy_engine._report_corrupt_*: one push per corrupt bot / manual position / custom ETF row.
//   routing     is_telegram_critical_kind: the alert kinds Python pushes at their emitter (_push_notifications) -
//               EngineContext::emit forwards them to Telegram too, whoever emits them.
#pragma once

#include "engine/engine_context.hpp"

#include <optional>
#include <string_view>
#include <vector>

namespace gt::engine {

// account_manager._has_broker_credentials: paper = true, Shioaji = API key + secret saved, anything else false.
[[nodiscard]] bool has_broker_credentials(EngineContext& ctx);

struct BrokerHealthReport {
    bool probed{false};            // non-paper with credentials or a live connection
    bool reconnect_attempted{false};
    bool reconnected{false};
    std::vector<EngineEvent> events;  // transition / CA alerts (already emitted + notified)
};
BrokerHealthReport monitor_broker_health(EngineContext& ctx);
std::optional<EngineEvent> report_broker_health_transition(EngineContext& ctx);
std::optional<EngineEvent> maybe_emit_ca_expiry_warning(EngineContext& ctx);

// Telegram texts of main.py for one reconcile report (events are notify-only, like enqueue_telegram_html).
std::vector<EngineEvent> route_reconcile_alerts(EngineContext& ctx, const Json& recon);
std::vector<EngineEvent> report_corrupt_rows(EngineContext& ctx);

[[nodiscard]] bool is_telegram_critical_kind(std::string_view kind) noexcept;

}  // namespace gt::engine
