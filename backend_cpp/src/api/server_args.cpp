// GridTrader route C - gridtrader_cpp command line (see server_args.hpp).
#include "api/server_args.hpp"

#include "core/text.hpp"

namespace gt::api {
namespace {

std::optional<long long> parse_uint(const std::string& v, long long max) {
    if (v.empty() || v.size() > 12 || !core::text::all_ascii_digits(v)) return std::nullopt;
    const long long n = std::stoll(v);
    if (n > max) return std::nullopt;
    return n;
}

std::string env_or(const storage::EnvLookup& env, const char* name, std::string def) {
    if (!env) return def;
    const auto v = env(name);
    return v && !core::text::py_strip(*v).empty() ? std::string(core::text::py_strip(*v)) : def;
}

ServerArgsError fail(std::string msg) { return ServerArgsError{std::move(msg), 2}; }

}  // namespace

const char* server_usage_text() noexcept {
    return "usage: gridtrader_cpp [--host H] [--port N] [--data-dir DIR] [--static-dir DIR] [--sidecar-dir DIR]\n"
           "                      [--python-bin PATH] [--shioaji-transport python|http] [--shioaji-bin PATH]\n"
           "                      [--eval-mode poll10s|event] [--poll-interval-ms MS]\n"
           "                      [--no-monitor] [--offline] [--no-sidecars] [--no-seed] [--readonly]\n";
}

std::variant<ServerArgs, ServerArgsError> parse_server_args(const std::vector<std::string>& args, const storage::EnvLookup& env) {
    ServerArgs a;
    a.host = env_or(env, "GRIDTRADER_HOST", a.host);
    if (const auto p = parse_uint(env_or(env, "GRIDTRADER_PORT", ""), 65535)) a.port = *p;
    a.data_dir = env_or(env, "GRIDTRADER_DATA_DIR", a.data_dir);
    if (const auto s = env_or(env, "GRIDTRADER_STATIC_DIR", ""); !s.empty()) a.static_dir = s;
    a.sidecar_dir = env_or(env, "GRIDTRADER_SIDECAR_DIR", a.sidecar_dir);
    a.python_bin = env_or(env, "GRIDTRADER_PYTHON", a.python_bin);
    if (const auto t = env_or(env, "GRIDTRADER_SHIOAJI_TRANSPORT", ""); !t.empty()) {
        const auto parsed_t = broker::parse_shioaji_transport(t);
        if (!parsed_t) return fail("GRIDTRADER_SHIOAJI_TRANSPORT must be python or http");
        a.shioaji_transport = *parsed_t;
    }
    a.shioaji_bin = env_or(env, "GRIDTRADER_SHIOAJI_BIN", a.shioaji_bin);
    const std::size_t n = args.size();
    for (std::size_t i = 1; i < n; ++i) {
        const std::string& arg = args[i];
        if (arg == "--help" || arg == "-h") {
            a.help = true;
            return a;
        }
        if (arg == "--no-monitor") {
            a.monitor = false;
        } else if (arg == "--offline") {
            a.offline = true;
        } else if (arg == "--no-sidecars") {
            a.sidecars = false;
        } else if (arg == "--no-seed") {
            a.seed = false;
        } else if (arg == "--readonly") {
            a.readonly = true;
        } else if (arg.rfind("--shioaji-transport=", 0) == 0) {
            const auto parsed_t = broker::parse_shioaji_transport(std::string_view(arg).substr(20));
            if (!parsed_t) return fail("--shioaji-transport must be python or http");
            a.shioaji_transport = *parsed_t;
        } else if (arg.rfind("--shioaji-bin=", 0) == 0) {
            a.shioaji_bin = arg.substr(14);
        } else if (arg == "--host" || arg == "--port" || arg == "--data-dir" || arg == "--static-dir" || arg == "--dist-dir" ||
                   arg == "--sidecar-dir" || arg == "--python-bin" || arg == "--shioaji-transport" || arg == "--shioaji-bin" ||
                   arg == "--eval-mode" || arg == "--poll-interval-ms") {
            if (i + 1 >= n) return fail(arg + " requires a value");
            const std::string& v = args[++i];
            if (arg == "--host") {
                a.host = v;
            } else if (arg == "--data-dir") {
                a.data_dir = v;
            } else if (arg == "--static-dir" || arg == "--dist-dir") {
                a.static_dir = v;
            } else if (arg == "--sidecar-dir") {
                a.sidecar_dir = v;
            } else if (arg == "--python-bin") {
                a.python_bin = v;
            } else if (arg == "--shioaji-transport") {
                const auto parsed_t = broker::parse_shioaji_transport(v);
                if (!parsed_t) return fail("--shioaji-transport must be python or http");
                a.shioaji_transport = *parsed_t;
            } else if (arg == "--shioaji-bin") {
                a.shioaji_bin = v;
            } else if (arg == "--eval-mode") {
                // M5: event = QuoteBoard push -> coalesced per-account strand evaluation (+ the periodic safety-net cycle)
                if (v == "poll10s") {
                    a.eval_mode = core::EvalMode::Poll10s;
                } else if (v == "event") {
                    a.eval_mode = core::EvalMode::Event;
                } else {
                    return fail("--eval-mode must be poll10s or event");
                }
            } else if (arg == "--port") {
                const auto p = parse_uint(v, 65535);
                if (!p) return fail("--port must be 0..65535");
                a.port = *p;
            } else {
                const auto p = parse_uint(v, 86'400'000);
                if (!p || *p < 100) return fail("--poll-interval-ms must be 100..86400000");
                a.poll_ms = *p;
            }
        } else {
            return fail("unknown argument " + arg);
        }
    }
    // M5-Fix P2-6: in event mode the periodic cycle is the safety net (broker health, reconcile, order sync, close-out,
    // protections, a full bot pass) - never more than a minute apart (checked after the loop: flags in any order)
    if (a.eval_mode == core::EvalMode::Event && a.poll_ms > kEventMaxPollMs) {
        return fail("--poll-interval-ms must be 100..60000 with --eval-mode event (the periodic safety-net cycle)");
    }
    return a;
}

}  // namespace gt::api
