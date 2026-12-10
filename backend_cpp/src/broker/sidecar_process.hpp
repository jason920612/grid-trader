// GridTrader route C - one broker sidecar OS process per tier (`--tier live` and `--tier sim` are ALWAYS separate
// processes; broker_sidecar/protocol.md section 1).
//
//   spawn      python -I -B <script> --tier <live|sim> <transport> [--max-sessions N]
//              Windows: 127.0.0.1 random TCP port; the child is created SUSPENDED, assigned to a Job Object with
//                       JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE, then resumed - the whole tree (incl. the venv python.exe
//                       shim and the real interpreter it spawns) dies with the job handle, i.e. with this object or
//                       with a crashed parent.  Only the three stdio handles are inherited (PROC_THREAD_ATTRIBUTE_
//                       HANDLE_LIST).
//              Linux:   a unique Unix socket path in a 0700 runtime directory (the sidecar binds it 0600; verified),
//                       own process group, PR_SET_PDEATHSIG(SIGTERM) (+ parent-died race check), MALLOC_ARENA_MAX=1,
//                       every other descriptor closed before execve; stop() kills the whole process group.
//   token      256-bit random one-time token, written as the FIRST stdin line - never argv, never the environment.
//   ready      the single JSON ready line on stdout (endpoint + pid); stderr -> the log file; SJ_LOG_PATH points the
//              Shioaji SDK log next to it.
//   firewall   tier Live refuses any script other than ".../sidecar.py" and any extra argument (no fake / scenario
//              switch can ever reach a real-money process); the hello-level check (sdk.name "fake-shioaji" refused,
//              ready.pid == hello.pid) lives in SidecarSupervisor.
//   stop       close stdin (the sidecar logs every session out and exits), wait, then kill the tree.
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <tl/expected.hpp>

namespace gt::broker {

enum class SidecarTier : std::uint8_t { Live, Sim };
std::string_view to_string(SidecarTier t) noexcept;

struct SidecarConfig {
    SidecarTier tier{SidecarTier::Sim};
    std::filesystem::path python;            // interpreter (e.g. backend/.venv/Scripts/python.exe)
    std::filesystem::path script;            // broker_sidecar/sidecar.py (live: MUST be named sidecar.py)
    std::vector<std::string> extra_args;     // sim / tests only (e.g. --scenario fill); refused for live
    std::filesystem::path runtime_dir;       // Linux socket directory (created 0700); default: temp dir
    std::filesystem::path log_path;          // sidecar stderr; empty: discarded
    int ready_timeout_ms = 30'000;
    int max_sessions = 4;
};

struct SidecarEndpoint {
    bool unix_socket{false};
    std::string host;           // TCP
    std::uint16_t port{0};      // TCP
    std::string path;           // UDS
    std::int64_t pid{0};        // from the ready line
    std::string token;          // one-time hello token
    std::string tier;           // from the ready line
};

class SidecarProcess {
public:
    explicit SidecarProcess(SidecarConfig config);
    ~SidecarProcess();
    SidecarProcess(const SidecarProcess&) = delete;
    SidecarProcess& operator=(const SidecarProcess&) = delete;

    tl::expected<SidecarEndpoint, std::string> start();
    // Graceful (stdin EOF) then forced; idempotent.  Returns once the process tree is gone.
    void stop(int grace_ms = 4000);
    void kill_now();  // immediate tree kill (watchdog)
    [[nodiscard]] bool running();
    [[nodiscard]] std::int64_t pid() const noexcept { return pid_; }
    [[nodiscard]] const SidecarConfig& config() const noexcept { return cfg_; }

    // Live-tier firewall on the launch configuration (exposed for tests).
    static std::optional<std::string> check_live_firewall(const SidecarConfig& config);
    static bool process_alive(std::int64_t pid);
    static std::string new_token();  // 256-bit, urlsafe base64 (43 chars)

private:
    struct Impl;
    SidecarConfig cfg_;
    std::unique_ptr<Impl> impl_;
    std::int64_t pid_{0};
};

}  // namespace gt::broker
