// GridTrader route C - Windows sidecar spawner: CREATE_SUSPENDED -> Job Object (KILL_ON_JOB_CLOSE) -> resume,
// loopback TCP transport, one-time token on stdin (see sidecar_process.hpp).
#if defined(_WIN32)
#include "broker/sidecar_process.hpp"

#include "broker/sidecar_process_internal.hpp"

#include <chrono>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace gt::broker {
namespace {

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

// CommandLineToArgvW-compatible quoting.
void append_quoted(std::wstring& cmd, const std::wstring& arg) {
    if (!cmd.empty()) cmd.push_back(L' ');
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        cmd += arg;
        return;
    }
    cmd.push_back(L'"');
    std::size_t backslashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        if (c == L'"') cmd.append(backslashes * 2 + 1, L'\\');
        else cmd.append(backslashes, L'\\');
        backslashes = 0;
        cmd.push_back(c);
    }
    cmd.append(backslashes * 2, L'\\');
    cmd.push_back(L'"');
}

// Parent environment + overrides, as a sorted-agnostic UTF-16 block.
std::vector<wchar_t> environment_block(const std::vector<std::pair<std::wstring, std::wstring>>& overrides) {
    std::vector<wchar_t> block;
    wchar_t* env = GetEnvironmentStringsW();
    for (const wchar_t* p = env; p != nullptr && *p != L'\0'; p += wcslen(p) + 1) {
        const std::wstring entry(p);
        bool replaced = false;
        for (const auto& [k, v] : overrides) {
            if (_wcsnicmp(entry.c_str(), (k + L"=").c_str(), k.size() + 1) == 0) replaced = true;
        }
        if (!replaced) block.insert(block.end(), entry.c_str(), entry.c_str() + entry.size() + 1);  // incl. NUL
    }
    if (env != nullptr) FreeEnvironmentStringsW(env);
    for (const auto& [k, v] : overrides) {
        const std::wstring entry = k + L"=" + v;
        block.insert(block.end(), entry.c_str(), entry.c_str() + entry.size() + 1);
    }
    block.push_back(L'\0');
    return block;
}

void close_handle(HANDLE& h) {
    if (h != nullptr && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    h = nullptr;
}

}  // namespace

struct SidecarProcess::Impl {
    HANDLE job{nullptr};
    HANDLE process{nullptr};
    HANDLE stdin_w{nullptr};
    HANDLE stdout_r{nullptr};
};

SidecarProcess::SidecarProcess(SidecarConfig config) : cfg_(std::move(config)), impl_(std::make_unique<Impl>()) {}

SidecarProcess::~SidecarProcess() { stop(1500); }

tl::expected<SidecarEndpoint, std::string> SidecarProcess::start() {
    if (impl_->process != nullptr) return tl::unexpected("sidecar already started");
    if (auto refused = check_live_firewall(cfg_)) return tl::unexpected(*refused);
    const std::string token = new_token();
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr;
    if (!CreatePipe(&in_r, &in_w, &sa, 0)) return tl::unexpected("CreatePipe (stdin) failed");
    if (!CreatePipe(&out_r, &out_w, &sa, 0)) {  // M3 P2-5: never leak the first pipe's handles
        close_handle(in_r);
        close_handle(in_w);
        return tl::unexpected("CreatePipe (stdout) failed");
    }
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    if (!cfg_.log_path.empty() && !cfg_.log_path.parent_path().empty()) {
        std::error_code ec;
        std::filesystem::create_directories(cfg_.log_path.parent_path(), ec);
        if (ec) {
            close_handle(in_r);
            close_handle(in_w);
            close_handle(out_r);
            close_handle(out_w);
            return tl::unexpected("cannot create sidecar log dir: " + ec.message());
        }
    }
    HANDLE err = cfg_.log_path.empty()
                     ? CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr)
                     : CreateFileW(cfg_.log_path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                   OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    const auto cleanup_pipes = [&]() {  // every exit path below closes all five handles exactly once
        close_handle(in_r);
        close_handle(in_w);
        close_handle(out_r);
        close_handle(out_w);
        close_handle(err);
    };
    if (err == INVALID_HANDLE_VALUE) {
        err = nullptr;
        cleanup_pipes();
        return tl::unexpected("cannot open the sidecar log file");
    }
    std::wstring cmd;
    for (const std::string& a : detail::sidecar_argv(cfg_, "--tcp", "")) append_quoted(cmd, widen(a));
    std::vector<std::pair<std::wstring, std::wstring>> overrides{{L"PYTHONUNBUFFERED", L"1"}};
    if (!cfg_.log_path.empty()) {
        overrides.emplace_back(L"SJ_LOG_PATH", (cfg_.log_path.parent_path() / L"shioaji_sdk.log").wstring());
    }
    std::vector<wchar_t> env = environment_block(overrides);
    HANDLE inherit[3] = {in_r, out_w, err};
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<unsigned char> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) ||
        !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr)) {
        cleanup_pipes();
        return tl::unexpected("cannot build the inherited handle list");
    }
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in_r;
    si.StartupInfo.hStdOutput = out_w;
    si.StartupInfo.hStdError = err;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    const std::wstring exe = cfg_.python.wstring();
    const BOOL created = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                        CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT |
                                            EXTENDED_STARTUPINFO_PRESENT,
                                        env.data(), nullptr, &si.StartupInfo, &pi);
    const DWORD create_err = GetLastError();
    DeleteProcThreadAttributeList(attrs);
    close_handle(in_r);
    close_handle(out_w);
    close_handle(err);
    if (!created) {
        cleanup_pipes();
        return tl::unexpected("CreateProcessW failed (error " + std::to_string(create_err) + ")");
    }
    impl_->job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (impl_->job == nullptr ||
        !SetInformationJobObject(impl_->job, JobObjectExtendedLimitInformation, &li, sizeof(li)) ||
        !AssignProcessToJobObject(impl_->job, pi.hProcess)) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        close_handle(impl_->job);
        cleanup_pipes();
        return tl::unexpected("cannot place the sidecar into a kill-on-close Job Object");
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    impl_->process = pi.hProcess;
    impl_->stdin_w = in_w;
    impl_->stdout_r = out_r;
    pid_ = static_cast<std::int64_t>(pi.dwProcessId);
    const std::string line = token + "\n";
    DWORD written = 0;
    if (!WriteFile(impl_->stdin_w, line.data(), static_cast<DWORD>(line.size()), &written, nullptr) || written != line.size()) {
        kill_now();
        return tl::unexpected("cannot hand the token to the sidecar");
    }
    std::string ready;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(cfg_.ready_timeout_ms);
    while (ready.find('\n') == std::string::npos) {
        DWORD avail = 0;
        if (!PeekNamedPipe(impl_->stdout_r, nullptr, 0, nullptr, &avail, nullptr)) {
            kill_now();
            return tl::unexpected("sidecar exited before announcing ready (see its log)");
        }
        if (avail > 0) {
            char buf[512];
            DWORD n = 0;
            if (ReadFile(impl_->stdout_r, buf, avail < sizeof(buf) ? avail : static_cast<DWORD>(sizeof(buf)), &n, nullptr)) {
                ready.append(buf, n);
            }
            if (ready.size() > 8192) break;
            continue;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            kill_now();
            return tl::unexpected("sidecar ready line timed out");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    auto ep = detail::parse_ready_line(ready.substr(0, ready.find('\n')), token, cfg_.tier);
    if (!ep) {
        kill_now();
        return ep;
    }
    if (ep->pid != pid_) {  // a shim (venv launcher) reports the real interpreter's pid: both live in our job
        ep->pid = ep->pid > 0 ? ep->pid : pid_;
    }
    return ep;
}

void SidecarProcess::kill_now() {
    if (impl_->job != nullptr) TerminateJobObject(impl_->job, 1);
    if (impl_->process != nullptr) WaitForSingleObject(impl_->process, 5000);
    close_handle(impl_->stdin_w);
    close_handle(impl_->stdout_r);
    close_handle(impl_->process);
    close_handle(impl_->job);  // KILL_ON_JOB_CLOSE: anything left in the tree dies here
}

void SidecarProcess::stop(int grace_ms) {
    if (impl_->process == nullptr && impl_->job == nullptr) return;
    close_handle(impl_->stdin_w);  // stdin EOF -> the sidecar logs out every session and exits
    if (impl_->process != nullptr) WaitForSingleObject(impl_->process, static_cast<DWORD>(grace_ms < 0 ? 0 : grace_ms));
    kill_now();
}

bool SidecarProcess::running() {
    return impl_->process != nullptr && WaitForSingleObject(impl_->process, 0) == WAIT_TIMEOUT;
}

bool SidecarProcess::process_alive(std::int64_t pid) {
    if (pid <= 0) return false;
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (h == nullptr) return false;
    const bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return alive;
}

}  // namespace gt::broker
#endif
