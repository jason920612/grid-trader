// M3 integration-test environment: the Python interpreter and broker_sidecar/ (compile definitions from CMake),
// UTF-8 safe paths (the repository lives under a CJK directory), a polling helper.
#pragma once

#include "broker/sidecar_supervisor.hpp"
#include "storage/sqlite.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <thread>

namespace m3test {

inline std::filesystem::path python() { return gt::storage::path_from_utf8(GT_PYTHON); }
inline std::filesystem::path sidecar_dir() { return gt::storage::path_from_utf8(GT_SIDECAR_DIR); }
inline std::filesystem::path fake_script() { return sidecar_dir() / "fake_sidecar.py"; }
inline std::filesystem::path real_script() { return sidecar_dir() / "sidecar.py"; }

inline gt::broker::SidecarConfig sim_config() {
    gt::broker::SidecarConfig c;
    c.tier = gt::broker::SidecarTier::Sim;
    c.python = python();
    c.script = fake_script();
    c.ready_timeout_ms = 60'000;
    c.log_path = std::filesystem::temp_directory_path() / "gt_m3_sidecar_test.log";  // sidecar stderr (diagnostics)
    return c;
}

inline gt::broker::SupervisorOptions sim_supervisor(int ping_ms = 5'000) {
    gt::broker::SupervisorOptions o;
    o.process = sim_config();
    o.ping_interval_ms = ping_ms;
    o.ping_timeout_ms = 3'000;
    o.backoff_ms = {200, 500};
    // Keep fake-sidecar watchdog tests fast even when run during the 06:00-08:00 CST SinoPac maintenance window;
    // production default (300 s) is verified directly on SupervisorOptions{} in test_m3_fixes.cpp.
    o.maintenance_backoff_ms = 200;
    return o;
}

// Asks the fake sidecar to spawn a grandchild and returns its pid (0 on failure).
template <class Caller>
std::int64_t spawn_grandchild(Caller&& call) {
    static int n = 0;
    const auto file = std::filesystem::temp_directory_path() / ("gt_m3_child_" + std::to_string(++n) + "_" +
                                                                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".pid");
    gt::broker::FeedJson p = gt::broker::FeedJson::object();
    p["fault"] = "spawn_child";
    p["pid_file"] = gt::storage::utf8_path(file);
    if (!call(p)) return -1;  // the RPC itself failed
    std::int64_t pid = 0;
    for (int i = 0; i < 1500 && pid == 0; ++i) {  // up to 30 s (a cold interpreter start can be slow)
        std::ifstream in(file);
        if (!(in >> pid)) pid = 0;
        if (pid == 0) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::error_code ec;
    std::filesystem::remove(file, ec);
    return pid;
}

inline bool wait_for(const std::function<bool()>& pred, int timeout_ms = 15'000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return pred();
}

}  // namespace m3test
