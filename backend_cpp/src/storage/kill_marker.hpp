// GridTrader route C - the emergency kill-latch marker file shared with the Python engine
// (strategy_engine._kill_latch_marker_path / write_kill_latch_marker / _restore_kill_latch_from_marker_if_present):
//
//   <config DB directory>/.emergency_kill_latch_{account}.flag   content "kill_switch=1\nts={utc iso}\n" (fsynced)
//
// The marker's PRESENCE is the signal (Python only checks .exists()): an engaged kill switch that could not be
// persisted to SQLite survives a supervised restart.  A process that finds a marker must treat the account as
// killed until the flag is safely in the DB, then clear the marker.
#pragma once

#include "core/enums.hpp"

#include <filesystem>
#include <optional>
#include <string>

namespace gt::storage {

std::filesystem::path kill_marker_path(const std::filesystem::path& config_dir, core::BrokerType account);
bool kill_marker_present(const std::filesystem::path& config_dir, core::BrokerType account);
// Writes (fsync) the marker; false on any I/O error (the caller must then refuse an unsafe exit).
bool write_kill_marker(const std::filesystem::path& config_dir, core::BrokerType account, const std::string& now_iso);
void clear_kill_marker(const std::filesystem::path& config_dir, core::BrokerType account);
std::optional<std::string> read_kill_marker(const std::filesystem::path& config_dir, core::BrokerType account);

}  // namespace gt::storage
