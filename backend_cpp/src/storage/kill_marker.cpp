// GridTrader route C - kill-latch marker file (see kill_marker.hpp).
#include "storage/kill_marker.hpp"

#include "storage/secrets_store.hpp"
#include "storage/sqlite.hpp"

namespace gt::storage {

std::filesystem::path kill_marker_path(const std::filesystem::path& config_dir, core::BrokerType account) {
    return config_dir / path_from_utf8(".emergency_kill_latch_" + std::string(core::to_string(account)) + ".flag");
}

bool kill_marker_present(const std::filesystem::path& config_dir, core::BrokerType account) {
    std::error_code ec;
    const bool present = std::filesystem::exists(kill_marker_path(config_dir, account), ec);
    return ec ? true : present;  // Fail-Closed on filesystem error
}

bool write_kill_marker(const std::filesystem::path& config_dir, core::BrokerType account, const std::string& now_iso) {
    try {
        write_file_atomic(kill_marker_path(config_dir, account), "kill_switch=1\nts=" + now_iso + "\n", false, true);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

void clear_kill_marker(const std::filesystem::path& config_dir, core::BrokerType account) {
    std::error_code ec;
    std::filesystem::remove(kill_marker_path(config_dir, account), ec);
}

std::optional<std::string> read_kill_marker(const std::filesystem::path& config_dir, core::BrokerType account) {
    return read_file(kill_marker_path(config_dir, account));
}

}  // namespace gt::storage
