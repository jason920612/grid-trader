// GridTrader route C - POSIX spawner for standalone Rust `shioaji 1.8.1 server` (see native_process.hpp).
#if !defined(_WIN32)
#include "broker/native/native_process.hpp"

#include "core/crypto.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <mutex>
#include <thread>

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

extern char** environ;  // NOLINT(readability-redundant-declaration)

namespace gt::broker::native {
namespace {

void ignore_sigpipe() {
    static std::once_flag once;
    std::call_once(once, [] { (void)std::signal(SIGPIPE, SIG_IGN); });
}

bool exited(pid_t pid) {
    siginfo_t info{};
    if (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) != 0) return errno == ECHILD;
    return info.si_pid == pid;
}

bool wait_exited(pid_t pid, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        if (exited(pid)) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
}

void reap_now(pid_t pid) {
    if (!wait_exited(pid, 4'000)) return;
    int st = 0;
    while (::waitpid(pid, &st, WNOHANG) < 0 && errno == EINTR) {
    }
}

void close_from_3(long max_fd) {
#if defined(__linux__) && defined(SYS_close_range)
    if (::syscall(SYS_close_range, 3U, ~0U, 0U) == 0) return;
#endif
    for (long fd = 3; fd < max_fd; ++fd) ::close(static_cast<int>(fd));
}

bool is_allowed_platform_env(std::string_view key) noexcept {
    static constexpr std::string_view kAllowed[] = {
        "PATH", "HOME", "USER", "LOGNAME", "TMPDIR", "TZ", "LANG", "LC_ALL",
        "SSL_CERT_FILE", "SSL_CERT_DIR", "LD_LIBRARY_PATH",
    };
    for (const std::string_view k : kAllowed) {
        if (key == k) return true;
    }
    return false;
}

}  // namespace

struct NativeProcess::Impl {
    pid_t pid{-1};
    bool reaped{false};
};

NativeProcess::NativeProcess(NativeProcessConfig config) : cfg_(std::move(config)), impl_(std::make_unique<Impl>()) {}

NativeProcess::~NativeProcess() {
    stop(1'500);
    core::crypto::secure_zero(cfg_.api_key);
    core::crypto::secure_zero(cfg_.secret_key);
    core::crypto::secure_zero(cfg_.ca_passwd);
}

tl::expected<void, std::string> NativeProcess::spawn_os(
    const std::vector<std::string>& argv, const std::vector<std::pair<std::string, std::string>>& child_env,
    const std::filesystem::path& log_path) {
    if (argv.empty()) return tl::unexpected(std::string("empty argv"));
    ignore_sigpipe();

    // P1-11: enforce & verify exact 0700 owner-only permissions on SJ_HOME_PATH and UDS runtime directory!
    const auto enforce_dir_0700 = [](const std::string& dir) -> std::optional<std::string> {
        if (dir.empty()) return std::string("empty runtime directory");
        if (::chmod(dir.c_str(), 0700) != 0) return "failed to chmod 0700 on " + dir;
        struct stat st {};
        if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid() || (st.st_mode & 0777) != 0700) {
            return "directory is not owned by current user with mode 0700: " + dir;
        }
        return std::nullopt;
    };
    for (const auto& [k, v] : child_env) {
        if (k == "SJ_HOME_PATH") {
            if (const auto err = enforce_dir_0700(v)) return tl::unexpected(*err);
        }
        if (k == "SJ_UDS_PATH" && !v.empty()) {
            const std::string parent = std::filesystem::path(v).parent_path().string();
            if (const auto err = enforce_dir_0700(parent)) return tl::unexpected(*err);
        }
    }

    if (!log_path.empty() && !log_path.parent_path().empty()) {
        std::error_code ec;
        std::filesystem::create_directories(log_path.parent_path(), ec);
    }
    const std::string log = log_path.empty() ? std::string("/dev/null") : log_path.string();
    const int logfd = ::open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (logfd < 0) return tl::unexpected("cannot open native shioaji log file: " + log);
    const int nul_in = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (nul_in < 0) {
        ::close(logfd);
        return tl::unexpected(std::string("cannot open /dev/null"));
    }

    std::vector<char*> argv_p;
    for (const std::string& a : argv) argv_p.push_back(const_cast<char*>(a.c_str()));
    argv_p.push_back(nullptr);

    std::vector<std::string> env_s;
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
        const std::string_view kv(*e);
        const std::size_t eq = kv.find('=');
        if (eq == std::string_view::npos || eq == 0) continue;
        if (is_allowed_platform_env(kv.substr(0, eq))) env_s.emplace_back(kv);
    }
    env_s.emplace_back("MALLOC_ARENA_MAX=1");
    for (const auto& [k, v] : child_env) env_s.push_back(k + "=" + v);
    std::vector<char*> envp;
    for (std::string& kv : env_s) envp.push_back(kv.data());
    envp.push_back(nullptr);

    const pid_t parent = ::getpid();
    long max_fd = ::sysconf(_SC_OPEN_MAX);
    if (rlimit rl{}; ::getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
        max_fd = std::max<long>(max_fd, static_cast<long>(rl.rlim_cur));
    }
    max_fd = std::min<long>(max_fd > 0 ? max_fd : 1024, 1L << 20);

    const pid_t pid = ::fork();
    if (pid < 0) {
        for (auto& s : env_s) core::crypto::secure_zero(s);
        ::close(logfd);
        ::close(nul_in);
        return tl::unexpected(std::string("fork failed for native shioaji daemon"));
    }
    if (pid == 0) {
        if (::setpgid(0, 0) != 0) ::_exit(127);
#if defined(__linux__)
        if (::prctl(PR_SET_PDEATHSIG, SIGTERM) != 0) ::_exit(127);
#endif
        if (::getppid() != parent) ::_exit(127);
        const int src[3] = {::fcntl(nul_in, F_DUPFD, 3), ::fcntl(logfd, F_DUPFD, 3), ::fcntl(logfd, F_DUPFD, 3)};
        for (int k = 0; k < 3; ++k) {
            if (src[k] < 0 || ::dup2(src[k], k) != k) ::_exit(127);
        }
        close_from_3(max_fd);
        ::execve(argv_p[0], argv_p.data(), envp.data());
        ::_exit(127);
    }
    ::setpgid(pid, pid);
    for (auto& s : env_s) core::crypto::secure_zero(s);
    ::close(logfd);
    ::close(nul_in);
    impl_->pid = pid;
    impl_->reaped = false;
    pid_ = pid;
    return {};
}

bool NativeProcess::alive_os() const {
    if (impl_->pid <= 0 || impl_->reaped) return false;
    return !exited(impl_->pid);
}

void NativeProcess::stop_os(int grace_ms) {
    if (impl_->pid <= 0) return;
    if (!impl_->reaped) {
        // P3-03 + P2-05: ALWAYS signal the process group (-pid) even if lead PID already exited (reaps orphans).
        (void)::kill(-impl_->pid, SIGTERM);
        if (!wait_exited(impl_->pid, grace_ms > 0 ? grace_ms : 2'000)) {
            (void)::kill(-impl_->pid, SIGKILL);
        }
        reap_now(impl_->pid);
        (void)::kill(-impl_->pid, SIGKILL);
        impl_->reaped = true;
    }
    impl_->pid = -1;
}

void NativeProcess::kill_os() {
    if (impl_->pid <= 0) return;
    if (!impl_->reaped) {
        (void)::kill(-impl_->pid, SIGKILL);
        reap_now(impl_->pid);
        (void)::kill(-impl_->pid, SIGKILL);
        impl_->reaped = true;
    }
    impl_->pid = -1;
}

}  // namespace gt::broker::native
#endif
