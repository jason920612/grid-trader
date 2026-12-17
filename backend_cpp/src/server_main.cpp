// GridTrader route C - gridtrader_cpp: the live C++20 backend (M4-C2) or the M2 read-only viewer (--readonly).
//
//   gridtrader_cpp [--host 127.0.0.1] [--port 8000] [--data-dir data] [--static-dir frontend/dist]
//                  [--sidecar-dir broker_sidecar] [--python-bin python] [--eval-mode poll10s|event]
//                  [--poll-interval-ms 10000] [--no-monitor] [--offline] [--no-sidecars] [--no-seed] [--readonly]
//
// Command line + environment fallbacks: api/server_args.hpp (M5: `--eval-mode event` = QuoteBoard push evaluation +
// the periodic safety-net cycle).  Prints ONE JSON ready line on stdout (incl. "eval_mode":"poll10s"|"event" - the
// mode is reported there, never as an extra key of /api/health or /api/dashboard, which stay byte-compatible with
// the Python backend); SIGINT / SIGTERM stop it cleanly:
// HTTP -> monitor -> accounts (actors, brokers, sidecars) -> Telegram -> engine threads.  M4 P1-5: structured
// JSON-lines logs (engine log_event + the Telegram worker) go to stderr.
// SIGPIPE is ignored on POSIX (a dead peer is an error code, never a fatal signal).
// M4-Fix-2 P1-20 / M5-Fix P1-F: the live mode locks <data-dir>/.gridtrader.lock first - a second engine on the same
// data dir, or a data dir whose DB another process (the Python backend) holds open, exits 3 with an explicit message
// before opening any ledger; the port is bound right after the lock (a port conflict exits 1 before any SQLite file
// is opened or created).  --readonly takes no lock and runs no probe (it never writes).
#include "api/app_server.hpp"
#include "api/router.hpp"
#include "api/server_args.hpp"
#include "core/clock.hpp"
#include "core/log.hpp"
#include "engine/engine_types.hpp"
#include "storage/instance_lock.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#else
#include <sys/stat.h>
#endif

namespace {

// The command line as UTF-8 (Windows hands main() the ANSI code page: a CJK path would be mangled).
std::vector<std::string> utf8_args(int argc, char** argv) {
    std::vector<std::string> out;
#if defined(_WIN32)
    int n = 0;
    LPWSTR* w = CommandLineToArgvW(GetCommandLineW(), &n);
    if (w != nullptr) {
        for (int i = 0; i < n; ++i) {
            const int len = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, nullptr, 0, nullptr, nullptr);
            std::string s(static_cast<std::size_t>(len > 0 ? len - 1 : 0), '\0');
            if (len > 1) WideCharToMultiByte(CP_UTF8, 0, w[i], -1, s.data(), len, nullptr, nullptr);
            out.push_back(std::move(s));
        }
        LocalFree(w);
        return out;
    }
#endif
    for (int i = 0; i < argc; ++i) out.emplace_back(argv[i]);
    return out;
}

std::atomic<bool> g_stop{false};

extern "C" void on_signal(int) { g_stop.store(true); }

void wait_for_stop() {
    while (!g_stop.load()) std::this_thread::sleep_for(std::chrono::milliseconds(200));
}

int run_readonly(const std::string& host, std::uint16_t port, const std::string& data_dir, const std::optional<std::string>& dist_dir) {
    using namespace gt;
    storage::DataStoreOptions opts;
    opts.data_dir = storage::path_from_utf8(data_dir);
    opts.mode = storage::OpenMode::ReadOnly;
    storage::DataStore store(opts);
    core::SystemClock clock;
    api::AuthService auth(store, clock, storage::process_env());
    std::optional<std::filesystem::path> dist;
    if (dist_dir) dist = storage::path_from_utf8(*dist_dir);
    const api::StaticFiles statics(dist);
    api::Router router(api::ApiContext{store, auth, statics, api::parse_allowed_hosts(storage::process_env()("GRIDTRADER_ALLOWED_HOSTS")), clock});
    api::ServerConfig cfg;
    cfg.host = host;
    cfg.port = port;
    api::HttpServer server(cfg, router.handlers());
    server.start();
    std::cout << "{\"event\":\"ready\",\"app\":\"gridtrader_cpp\",\"host\":\"" << host << "\",\"port\":" << server.port()
              << ",\"readonly\":true,\"static\":" << (statics.enabled() ? "true" : "false") << "}" << std::endl;
    wait_for_stop();
    server.stop();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    using namespace gt;
#if !defined(_WIN32)
    (void)::umask(0077);  // Wave 0 P0-5: every newly created DB / WAL / SHM / temp file is owner-only from byte 0
    (void)std::signal(SIGPIPE, SIG_IGN);
#endif
    const auto parsed = api::parse_server_args(utf8_args(argc, argv), storage::process_env());
    if (const auto* err = std::get_if<api::ServerArgsError>(&parsed)) {
        std::cerr << "gridtrader_cpp: " << err->message << "\n" << api::server_usage_text();
        return err->exit_code;
    }
    const api::ServerArgs& args = std::get<api::ServerArgs>(parsed);
    if (args.help) {
        std::cerr << api::server_usage_text();
        return 0;
    }
    const auto logger = core::make_stderr_json_logger(core::LogLevel::Info);
    engine::set_engine_logger(logger);
    std::optional<std::string> static_dir = args.static_dir;
    if (!static_dir && std::filesystem::is_directory("frontend/dist")) static_dir = std::string("frontend/dist");
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    try {
        if (args.readonly) return run_readonly(args.host, static_cast<std::uint16_t>(args.port), args.data_dir, static_dir);
        api::AppServerConfig cfg;
        cfg.host = args.host;
        cfg.port = static_cast<std::uint16_t>(args.port);
        cfg.data_dir = storage::path_from_utf8(args.data_dir);
        if (static_dir) cfg.static_dir = storage::path_from_utf8(*static_dir);
        cfg.sidecar_dir = storage::path_from_utf8(args.sidecar_dir);
        cfg.python_bin = storage::path_from_utf8(args.python_bin);
        cfg.shioaji_transport = args.shioaji_transport;
        if (!args.shioaji_bin.empty()) cfg.shioaji_bin = storage::path_from_utf8(args.shioaji_bin);
        cfg.eval_mode = args.eval_mode;
        cfg.poll_interval_ms = args.poll_ms;
        cfg.monitor = args.monitor;
        cfg.offline = args.offline;
        cfg.sidecars = args.sidecars;
        cfg.seed_demo = args.seed;
        cfg.logger = logger;
        {
            api::AppServer server(cfg);
            server.start();
            std::cout << "{\"event\":\"ready\",\"app\":\"gridtrader_cpp\",\"host\":\"" << args.host << "\",\"port\":" << server.port()
                      << ",\"readonly\":false,\"static\":" << (server.static_enabled() ? "true" : "false")
                      << ",\"routes\":" << server.routes().size() << ",\"monitor\":" << (args.monitor ? "true" : "false")
                      << ",\"offline\":" << (args.offline ? "true" : "false") << ",\"eval_mode\":\""
                      << (args.eval_mode == core::EvalMode::Event ? "event" : "poll10s") << "\"}" << std::endl;
            auto last_checkpoint = std::chrono::steady_clock::now();
            while (!g_stop.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                if (std::chrono::steady_clock::now() - last_checkpoint > std::chrono::seconds(60)) {
                    server.context().store.checkpoint_all();
                    last_checkpoint = std::chrono::steady_clock::now();
                }
            }
            server.stop();  // checkpoints + closes every SQLite/sidecar handle, then releases .gridtrader.lock (V-13)
        }
        std::cout << "{\"event\":\"stopped\",\"app\":\"gridtrader_cpp\"}" << std::endl;
        return 0;
    } catch (const storage::InstanceLockBusy& e) {
        // M4-Fix-2 P1-20: a second engine on the same data dir (M5-Fix P1-F: or another process holding one of its
        // DBs open) - refused before any ledger was opened
        engine::log_event(core::LogLevel::Error, "data_dir_locked", {{"error", std::string(e.what())}});
        std::cerr << "gridtrader_cpp: " << e.what() << "\n";
        return 3;
    } catch (const std::exception& e) {
        engine::log_event(core::LogLevel::Error, "fatal", {{"error", std::string(e.what())}});
        std::cerr << "gridtrader_cpp: fatal: " << e.what() << "\n";
        return 1;
    }
}
