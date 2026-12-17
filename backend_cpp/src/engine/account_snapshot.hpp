// GridTrader route C - M4-A per-account immutable read snapshot.
//
// The trading strand builds a fresh AccountSnapshot after every state mutation and publishes it as a
// std::shared_ptr<const AccountSnapshot>.  HTTP / WebSocket readers call load() and get a consistent, immutable view
// WITHOUT touching the strand, the SQLite connection or any engine lock: the only shared operation is the atomic
// pointer swap.  SnapshotCell uses std::atomic<std::shared_ptr> where the standard library provides it and a
// pointer-copy-only spin guard otherwise (never held across I/O or allocation of a snapshot).
#pragma once

#include "engine/dashboard.hpp"
#include "engine/engine_context.hpp"
#include "engine/position_protections.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace gt::engine {

struct AccountSnapshot {
    std::uint64_t version{0};
    storage::LedgerStamp ledger_stamp;
    std::int64_t published_utc_ms{0};
    core::BrokerType account{core::BrokerType::Paper};
    core::Market market{core::Market::US};
    storage::AccountPools pools;
    std::vector<storage::OrderRecord> open_orders;
    std::vector<storage::OrderRecord> needs_review;
    std::vector<storage::BotConfig> bots;
    std::vector<storage::ManualPosition> manual_positions;
    std::vector<storage::CustomEtf> custom_etfs;
    std::vector<PositionProtectionPlan> position_protections;
    std::vector<storage::CorruptRow> corrupt_protection_plans;
    bool snapshot_degraded{false};
    std::string snapshot_degraded_reason;
    bool kill_switch_active{false};
    bool kill_latched{false};
    bool recovery_complete{false};
    // M4-Fix-2 P1-18: the inputs of main.py is_account_monitored, so GET /api/health never posts to a strand.
    // Read failures fail CLOSED (monitored): kill_flag_persisted=false, queued_compensations=1, broker_connected=true.
    bool kill_flag_persisted{false};          // the SQLite kill_switch flag (a latch without it keeps monitoring)
    bool kill_flag_unknown{false};            // R8-28: true when SQLite kill_switch_flag() read failed (fail closed!)
    std::size_t queued_compensations{0};      // compensation orders in status "queued"
    bool background_monitored{false};         // V-P1-19: full account_monitored_on_strand(ctx, false) parity
    bool broker_connected{false};             // IBroker::get_status().connected at publish time (fail-closed true on err)
    bool broker_live_connected{false};        // strictly truthful IBroker::get_status().connected (false on err)
    bool broker_healthy{false};               // strictly truthful IBroker::is_healthy() (false on err)
    Money reserved_buy;
    Money unconfirmed_buy;
    Money free_local_cash;
    Json last_cash_report = Json::object();
    DashboardView dashboard;  // M4-B: the full fixed-point dashboard rendered by src/api/dto_dashboard.cpp
};

class SnapshotCell {
public:
    SnapshotCell();
    void publish(std::shared_ptr<const AccountSnapshot> s) noexcept;
    [[nodiscard]] std::shared_ptr<const AccountSnapshot> load() const noexcept;

private:
#if defined(__cpp_lib_atomic_shared_ptr) && __cpp_lib_atomic_shared_ptr >= 201711L
    std::atomic<std::shared_ptr<const AccountSnapshot>> ptr_;
#else
    mutable std::atomic_flag guard_ = ATOMIC_FLAG_INIT;
    std::shared_ptr<const AccountSnapshot> ptr_;
#endif
};

// Reads the account state (on the strand) into a new snapshot.
std::shared_ptr<const AccountSnapshot> build_snapshot(EngineContext& ctx, std::uint64_t version);

}  // namespace gt::engine
