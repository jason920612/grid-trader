// GridTrader route C - owned child process supervisor for standalone Rust `shioaji 1.8.1 server`.
//
// Security & isolation invariants (codex_v181_wire_spec.md §9):
//   - Direct execve / CreateProcessW with validated binary path; zero shell invocation; zero secrets in argv/URLs.
//   - Child-only environment allowlist: SJ_API_KEY, SJ_SEC_KEY, SJ_PRODUCTION, SJ_HOME_PATH, SJ_HTTP_ADDR,
//     SJ_UDS_PATH, SJ_UDS_DISABLE, SJ_HTTP_AUTH=true, SJ_HTTP_CORS=false, SJ_HTTP_LOG=false, SJ_TIMEOUT,
//     SJ_HTTP_TIMEOUT, plus production-only SJ_CA_PATH & SJ_CA_PASSWD.
//   - Temporary environment buffers containing credentials are wiped immediately on scope exit (WipeOnExit).
//   - Linux: owner-only 0700 runtime & home dirs, 0600 UDS socket, own process group + PR_SET_PDEATHSIG(SIGTERM).
//   - Windows: CREATE_SUSPENDED -> Job Object (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) -> ResumeThread, loopback TCP.
#pragma once

#include "broker/native/native_http_client.hpp"
#include "broker/sidecar_process.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <tl/expected.hpp>

namespace gt::broker::native {

struct NativeProcessConfig {
    SidecarTier tier{SidecarTier::Sim};
    std::filesystem::path shioaji_bin;
    std::filesystem::path runtime_dir;
    std::filesystem::path log_dir;
    std::string session_tag;  // non-secret hash prefix (<= 16 hex chars)
    std::string api_key;
    std::string secret_key;
    std::string ca_path;
    std::string ca_passwd;
    int ready_timeout_ms{45'000};
    int sdk_timeout_ms{15'000};
    int http_timeout_s{30};
};

struct NativeProcessStarted {
    NativeEndpoint endpoint;
    std::string instance_id;
    std::string server_version;
    bool simulation{true};
    bool agent_harness_enabled{false};
    std::int64_t pid{0};
    FeedJson info;
    FeedJson health;
};

// Validates that reported Shioaji server version string is >= 1.8 (empty or < 1.8 rejected).
[[nodiscard]] bool is_supported_shioaji_version(std::string_view ver) noexcept;

class NativeProcess {
public:
    explicit NativeProcess(NativeProcessConfig config);
    ~NativeProcess();
    NativeProcess(const NativeProcess&) = delete;
    NativeProcess& operator=(const NativeProcess&) = delete;

    tl::expected<NativeProcessStarted, std::string> start();
    void stop(int grace_ms = 2'000);
    void kill_now();
    [[nodiscard]] bool alive() const;
    [[nodiscard]] std::int64_t pid() const noexcept { return pid_; }
    [[nodiscard]] SidecarTier tier() const noexcept { return cfg_.tier; }

    struct Impl;

private:
    tl::expected<void, std::string> spawn_os(const std::vector<std::string>& argv,
                                             const std::vector<std::pair<std::string, std::string>>& child_env,
                                             const std::filesystem::path& log_path);
    void stop_os(int grace_ms);
    void kill_os();
    [[nodiscard]] bool alive_os() const;
    void cleanup_uds();

    NativeProcessConfig cfg_;
    std::unique_ptr<Impl> impl_;
    std::string uds_path_;
    std::int64_t pid_{0};
};

// Allocates an ephemeral free loopback TCP port on 127.0.0.1 (used for SJ_HTTP_ADDR).
[[nodiscard]] tl::expected<std::uint16_t, std::string> reserve_loopback_port();

// Builds strict child-only argv: [shioaji_bin, "server", "start", "--no-open", "--auth", ("--production" if Live)].
[[nodiscard]] std::vector<std::string> build_native_argv(const NativeProcessConfig& cfg);

}  // namespace gt::broker::native
