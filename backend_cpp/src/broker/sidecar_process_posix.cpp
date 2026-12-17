// GridTrader route C - POSIX sidecar spawner: fork + execve, own process group, PR_SET_PDEATHSIG(SIGTERM), Unix
// socket in a 0700 directory (verified 0600 after ready), MALLOC_ARENA_MAX=1 (see sidecar_process.hpp).
//
// M3 P2-3: SIGPIPE is ignored process-wide before the first pipe / socket write (a dead child never kills us).
// M3 P2-4: the group is only ever signalled (kill(-pid)) while the leader is NOT reaped yet - exit is detected with
//          waitid(WNOWAIT), which leaves the zombie holding the pid / pgid, so a recycled pid can never be hit.  The
//          child moves every inherited pipe above fd 2 first (F_DUPFD), so dup2 always targets a DIFFERENT fd and
//          clears FD_CLOEXEC, and closes every other descriptor (close_range, else up to RLIMIT_NOFILE).
#if !defined(_WIN32)
#include "broker/sidecar_process.hpp"

#include "broker/sidecar_process_internal.hpp"
#include "broker/sidecar_environment.hpp"
#include "core/crypto.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fstream>
#include <thread>

#include <mutex>

#include <fcntl.h>
#include <poll.h>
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

namespace gt::broker {

struct SidecarProcess::Impl {
    pid_t pid{-1};
    int stdin_w{-1};
    int stdout_r{-1};
    std::string sock_path;
    bool reaped{false};
};

namespace {

void ignore_sigpipe() {
    static std::once_flag once;
    std::call_once(once, [] { (void)std::signal(SIGPIPE, SIG_IGN); });
}

bool cloexec_pipe(int fds[2]) {  // pipe + FD_CLOEXEC (pipe2 needs _GNU_SOURCE, absent with libc++)
    if (::pipe(fds) != 0) return false;
    for (int i = 0; i < 2; ++i) ::fcntl(fds[i], F_SETFD, FD_CLOEXEC);
    return true;
}

void close_fd(int& fd) {
    if (fd >= 0) ::close(fd);
    fd = -1;
}

// Exited (a zombie, NOT reaped: its pid and pgid stay reserved) or already gone.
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
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void reap_now(pid_t pid) {  // only after the group was signalled; bounded (a D-state child never hangs us)
    if (!wait_exited(pid, 5000)) return;
    int status = 0;
    while (::waitpid(pid, &status, WNOHANG) < 0 && errno == EINTR) {
    }
}

// Child only (async-signal-safe): close every descriptor >= 3.
void close_from_3(long max_fd) {
#if defined(__linux__) && defined(SYS_close_range)
    if (::syscall(SYS_close_range, 3U, ~0U, 0U) == 0) return;
#endif
    for (long fd = 3; fd < max_fd; ++fd) ::close(static_cast<int>(fd));
}

std::string runtime_dir(const SidecarConfig& cfg) {
    std::filesystem::path dir = cfg.runtime_dir;
    if (dir.empty()) dir = std::filesystem::temp_directory_path() / ("gt-sidecar-" + std::to_string(::getuid()));
    return dir.string();
}

}  // namespace

SidecarProcess::SidecarProcess(SidecarConfig config) : cfg_(std::move(config)), impl_(std::make_unique<Impl>()) {}

SidecarProcess::~SidecarProcess() { stop(1500); }

tl::expected<SidecarEndpoint, std::string> SidecarProcess::start() {
    if (impl_->pid > 0) return tl::unexpected("sidecar already started");
    if (auto refused = check_live_firewall(cfg_)) return tl::unexpected(*refused);
    ignore_sigpipe();  // before the first write into the child's stdin pipe
    const std::string dir = runtime_dir(cfg_);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    struct stat st{};
    if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid()) {
        return tl::unexpected("sidecar runtime directory " + dir + " is not a directory owned by this user");
    }
    if (::chmod(dir.c_str(), 0700) != 0) return tl::unexpected("cannot chmod 0700 " + dir);
    impl_->sock_path = dir + "/sc-" + std::string(to_string(cfg_.tier)) + "-" +
                       core::crypto::hex_encode(core::crypto::random_bytes(8)) + ".sock";
    if (impl_->sock_path.size() >= 100) return tl::unexpected("sidecar socket path too long: " + impl_->sock_path);
    const std::string token = new_token();
    // Everything the child needs is prepared BEFORE fork (the child only makes async-signal-safe calls).
    const std::vector<std::string> args = detail::sidecar_argv(cfg_, "--unix", impl_->sock_path);
    std::vector<char*> argv;
    for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    std::vector<std::string> env_s;
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
        const std::string_view kv(*e);
        const auto sep = kv.find('=');
        if (sep != kv.npos && detail::allowed_sidecar_variable(kv.substr(0, sep))) env_s.emplace_back(kv);
    }
    env_s.emplace_back("MALLOC_ARENA_MAX=1");
    env_s.emplace_back("PYTHONUNBUFFERED=1");
    if (!cfg_.log_path.empty()) env_s.push_back("SJ_LOG_PATH=" + (cfg_.log_path.parent_path() / "shioaji_sdk.log").string());
    std::vector<char*> envp;
    for (const std::string& kv : env_s) envp.push_back(const_cast<char*>(kv.c_str()));
    envp.push_back(nullptr);
    if (!cfg_.log_path.empty() && !cfg_.log_path.parent_path().empty()) {
        std::error_code log_dir_ec;
        std::filesystem::create_directories(cfg_.log_path.parent_path(), log_dir_ec);
        if (log_dir_ec) {
            return tl::unexpected("cannot create sidecar log dir " + cfg_.log_path.parent_path().string() + ": " +
                                  log_dir_ec.message());
        }
    }
    const std::string log = cfg_.log_path.empty() ? std::string("/dev/null") : cfg_.log_path.string();
    const int logfd = ::open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (logfd < 0) return tl::unexpected("cannot open the sidecar log " + log);
    int in[2] = {-1, -1}, out[2] = {-1, -1};
    if (!cloexec_pipe(in) || !cloexec_pipe(out)) {
        ::close(logfd);
        return tl::unexpected("pipe2 failed");
    }
    const pid_t parent = ::getpid();
    long max_fd = ::sysconf(_SC_OPEN_MAX);
    if (rlimit rl{}; ::getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
        max_fd = std::max<long>(max_fd, static_cast<long>(rl.rlim_cur));
    }
    max_fd = std::min<long>(max_fd > 0 ? max_fd : 1024, 1L << 20);  // bounded fallback when close_range is missing
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(logfd);
        for (int fd : {in[0], in[1], out[0], out[1]}) ::close(fd);
        return tl::unexpected("fork failed");
    }
    if (pid == 0) {  // ---- child: async-signal-safe calls only ----
        ::setpgid(0, 0);
#if defined(__linux__)
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
#endif
        if (::getppid() != parent) ::_exit(127);  // the parent died before PDEATHSIG was armed
        // P2-4: copies >= 3 first, so each dup2 targets a DIFFERENT fd (dup2(x, x) would keep FD_CLOEXEC and the
        // child would lose that stdio across execve; a pipe end sitting on fd 0..2 could also be clobbered).
        const int src[3] = {::fcntl(in[0], F_DUPFD, 3), ::fcntl(out[1], F_DUPFD, 3), ::fcntl(logfd, F_DUPFD, 3)};
        for (int k = 0; k < 3; ++k) {
            if (src[k] < 0 || ::dup2(src[k], k) != k) ::_exit(127);
        }
        close_from_3(max_fd);
        ::execve(argv[0], argv.data(), envp.data());
        ::_exit(127);
    }
    ::setpgid(pid, pid);  // also from the parent: no race with an early kill(-pgid)
    ::close(logfd);
    ::close(in[0]);
    ::close(out[1]);
    impl_->pid = pid;
    impl_->stdin_w = in[1];
    impl_->stdout_r = out[0];
    impl_->reaped = false;
    pid_ = pid;
    const std::string line = token + "\n";
    if (::write(impl_->stdin_w, line.data(), line.size()) != static_cast<ssize_t>(line.size())) {
        kill_now();
        return tl::unexpected("cannot hand the token to the sidecar");
    }
    std::string ready;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(cfg_.ready_timeout_ms);
    while (ready.find('\n') == std::string::npos && ready.size() < 8192) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) {
            kill_now();
            return tl::unexpected("sidecar ready line timed out");
        }
        pollfd p{impl_->stdout_r, POLLIN, 0};
        const int r = ::poll(&p, 1, static_cast<int>(left.count()));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) continue;
        char buf[512];
        const ssize_t n = ::read(impl_->stdout_r, buf, sizeof(buf));
        if (n <= 0) {
            kill_now();
            return tl::unexpected("sidecar exited before announcing ready (see its log)");
        }
        ready.append(buf, static_cast<std::size_t>(n));
    }
    auto ep = detail::parse_ready_line(ready.substr(0, ready.find('\n')), token, cfg_.tier);
    if (!ep) {
        kill_now();
        return ep;
    }
    struct stat ss{};
    if (::lstat(ep->path.c_str(), &ss) != 0 || !S_ISSOCK(ss.st_mode) || (ss.st_mode & 0777) != 0600 ||
        ss.st_uid != ::getuid() || ep->path != impl_->sock_path) {
        kill_now();
        return tl::unexpected("sidecar socket " + ep->path + " is not a 0600 socket owned by this user");
    }
    return ep;
}

void SidecarProcess::kill_now() {
    if (impl_->pid > 0 && !impl_->reaped) {
        // The leader is not reaped yet (at worst a zombie): pid and pgid are still ours - sweep the whole group
        // (grandchildren included), THEN reap.  Never a kill(-pid) after the reap (P2-4: pid reuse).
        ::kill(-impl_->pid, SIGKILL);
        ::kill(impl_->pid, SIGKILL);
        reap_now(impl_->pid);
        impl_->reaped = true;
    }
    close_fd(impl_->stdin_w);
    close_fd(impl_->stdout_r);
    if (!impl_->sock_path.empty()) ::unlink(impl_->sock_path.c_str());
    impl_->pid = -1;
}

void SidecarProcess::stop(int grace_ms) {
    if (impl_->pid <= 0) return;
    close_fd(impl_->stdin_w);  // stdin EOF -> logout + exit
    if (!impl_->reaped && !wait_exited(impl_->pid, grace_ms < 0 ? 0 : grace_ms)) {
        ::kill(-impl_->pid, SIGTERM);  // still unreaped: the group id is still ours
        (void)wait_exited(impl_->pid, 1500);
    }
    kill_now();  // sweeps the group while the (zombie) leader still pins the pgid, then reaps
}

bool SidecarProcess::running() {
    if (impl_->pid <= 0 || impl_->reaped) return false;
    return !exited(impl_->pid);  // WNOWAIT: an exited child stays a zombie until kill_now() swept its group
}

bool SidecarProcess::process_alive(std::int64_t pid) {
    if (pid <= 0) return false;
    if (::kill(static_cast<pid_t>(pid), 0) != 0 && errno != EPERM) return false;
    std::ifstream stat_file("/proc/" + std::to_string(pid) + "/stat");
    std::string content;
    if (!std::getline(stat_file, content)) return true;
    const std::size_t paren = content.rfind(')');
    return !(paren != std::string::npos && paren + 2 < content.size() && content[paren + 2] == 'Z');  // zombie = dead
}

}  // namespace gt::broker
#endif
