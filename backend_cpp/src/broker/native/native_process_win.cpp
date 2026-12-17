// GridTrader route C - Windows spawner for standalone Rust `shioaji 1.8.1 server` (see native_process.hpp).
#if defined(_WIN32)
#include "broker/native/native_process.hpp"

#include "core/crypto.hpp"

#include <cwchar>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace gt::broker::native {
namespace {

std::optional<std::wstring> widen_checked(const std::string& s) {
    if (s.empty()) return std::wstring{};
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return std::nullopt;
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), w.data(), n) <= 0) {
        return std::nullopt;
    }
    return w;
}

void append_quoted(std::wstring& cmd, const std::wstring& arg) {
    if (!cmd.empty()) cmd.push_back(L' ');
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        cmd += arg;
        return;
    }
    cmd.push_back(L'"');
    std::size_t bs = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++bs;
            continue;
        }
        if (c == L'"') cmd.append(bs * 2 + 1, L'\\');
        else cmd.append(bs, L'\\');
        bs = 0;
        cmd.push_back(c);
    }
    cmd.append(bs * 2, L'\\');
    cmd.push_back(L'"');
}

// Strict child-only environment allowlist: keep only platform runtime essentials + explicit SJ_* overrides.
std::optional<std::vector<wchar_t>> build_child_env_block(
    const std::vector<std::pair<std::string, std::string>>& child_env) {
    static constexpr const wchar_t* kAllowedPlatform[] = {
        L"SYSTEMROOT", L"WINDIR", L"COMSPEC", L"PATH", L"TEMP", L"TMP",
        L"USERPROFILE", L"LOCALAPPDATA", L"APPDATA", L"PROGRAMDATA",
        L"SSL_CERT_FILE", L"SSL_CERT_DIR", L"TZ",
    };
    std::vector<wchar_t> block;
    wchar_t* env = GetEnvironmentStringsW();
    for (const wchar_t* p = env; p != nullptr && *p != L'\0'; p += wcslen(p) + 1) {
        const std::wstring entry(p);
        const std::size_t eq = entry.find(L'=');
        if (eq == std::wstring::npos || eq == 0) continue;
        const std::wstring key = entry.substr(0, eq);
        bool keep = false;
        for (const wchar_t* allowed : kAllowedPlatform) {
            if (_wcsicmp(key.c_str(), allowed) == 0) {
                keep = true;
                break;
            }
        }
        if (keep) block.insert(block.end(), entry.c_str(), entry.c_str() + entry.size() + 1);
    }
    if (env != nullptr) FreeEnvironmentStringsW(env);
    for (const auto& [k, v] : child_env) {
        auto wk = widen_checked(k);
        auto wv = widen_checked(v);
        if (!wk || !wv) {
            core::crypto::secure_zero(block);
            return std::nullopt;
        }
        std::wstring entry = *wk + L"=" + *wv;
        block.insert(block.end(), entry.c_str(), entry.c_str() + entry.size() + 1);
        core::crypto::secure_zero(entry);
        core::crypto::secure_zero(*wv);
    }
    block.push_back(L'\0');
    return block;
}

void close_handle(HANDLE& h) noexcept {
    if (h != nullptr && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    h = nullptr;
}

}  // namespace

struct NativeProcess::Impl {
    HANDLE job{nullptr};
    HANDLE process{nullptr};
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
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (!log_path.empty() && !log_path.parent_path().empty()) {
        std::error_code ec;
        std::filesystem::create_directories(log_path.parent_path(), ec);
    }
    HANDLE log_out = log_path.empty()
                         ? CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr)
                         : CreateFileW(log_path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                       OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (nul_in == INVALID_HANDLE_VALUE || log_out == INVALID_HANDLE_VALUE) {
        close_handle(nul_in);
        close_handle(log_out);
        return tl::unexpected(std::string("cannot open stdio handles for native shioaji daemon"));
    }

    std::wstring cmd;
    append_quoted(cmd, cfg_.shioaji_bin.wstring());
    for (std::size_t i = 1; i < argv.size(); ++i) {
        const auto wa = widen_checked(argv[i]);
        if (!wa) {
            close_handle(nul_in);
            close_handle(log_out);
            return tl::unexpected(std::string("invalid UTF-8 in native shioaji argv"));
        }
        append_quoted(cmd, *wa);
    }
    auto env_block_opt = build_child_env_block(child_env);
    if (!env_block_opt) {
        close_handle(nul_in);
        close_handle(log_out);
        return tl::unexpected(std::string("invalid UTF-8 in native shioaji child environment"));
    }
    std::vector<wchar_t> env_block = std::move(*env_block_opt);

    HANDLE inherit[2] = {nul_in, log_out};
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<unsigned char> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) ||
        !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr)) {
        core::crypto::secure_zero(env_block);
        close_handle(nul_in);
        close_handle(log_out);
        return tl::unexpected(std::string("cannot build inherited handle list for native shioaji daemon"));
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul_in;
    si.StartupInfo.hStdOutput = log_out;
    si.StartupInfo.hStdError = log_out;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi{};
    const std::wstring exe = cfg_.shioaji_bin.wstring();
    const BOOL created = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                        CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT |
                                            EXTENDED_STARTUPINFO_PRESENT,
                                        env_block.data(), nullptr, &si.StartupInfo, &pi);
    const DWORD create_err = GetLastError();
    core::crypto::secure_zero(env_block);
    DeleteProcThreadAttributeList(attrs);
    close_handle(nul_in);
    close_handle(log_out);

    if (!created) {
        return tl::unexpected("CreateProcessW failed for native shioaji daemon (error " + std::to_string(create_err) + ")");
    }
    impl_->job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (impl_->job == nullptr ||
        !SetInformationJobObject(impl_->job, JobObjectExtendedLimitInformation, &li, sizeof(li)) ||
        !AssignProcessToJobObject(impl_->job, pi.hProcess) ||
        ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        close_handle(impl_->job);
        return tl::unexpected(std::string("cannot assign or resume native shioaji daemon in kill-on-close Job Object"));
    }
    CloseHandle(pi.hThread);
    impl_->process = pi.hProcess;
    pid_ = static_cast<std::int64_t>(pi.dwProcessId);
    return {};
}

bool NativeProcess::alive_os() const {
    if (impl_->process == nullptr) return false;
    return WaitForSingleObject(impl_->process, 0) == WAIT_TIMEOUT;
}

void NativeProcess::stop_os(int grace_ms) {
    if (impl_->process == nullptr && impl_->job == nullptr) return;
    if (impl_->job != nullptr) TerminateJobObject(impl_->job, 0);
    if (impl_->process != nullptr) (void)WaitForSingleObject(impl_->process, static_cast<DWORD>(grace_ms > 0 ? grace_ms : 1500));
    close_handle(impl_->process);
    close_handle(impl_->job);
}

void NativeProcess::kill_os() { stop_os(1000); }

}  // namespace gt::broker::native
#endif
