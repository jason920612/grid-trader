// GridTrader route C - gridtrader_cpp command line (M4 audit fix 1 P1-4: testable; M5: `--eval-mode event`).
//
//   gridtrader_cpp [--host 127.0.0.1] [--port 8000] [--data-dir data] [--static-dir frontend/dist]
//                  [--sidecar-dir broker_sidecar] [--python-bin python] [--eval-mode poll10s|event]
//                  [--poll-interval-ms 10000] [--no-monitor] [--offline] [--no-sidecars] [--no-seed] [--readonly]
//
// Environment fallbacks: GRIDTRADER_HOST / GRIDTRADER_PORT / GRIDTRADER_DATA_DIR / GRIDTRADER_STATIC_DIR /
// GRIDTRADER_SIDECAR_DIR / GRIDTRADER_PYTHON (command-line flags win).
// `--eval-mode` accepts exactly poll10s (default: the periodic cycle) or event (M5: every accepted QuoteBoard tick /
// bidask of a watched symbol is evaluated on its account strand at once, the periodic cycle keeps running as the
// safety net); any other value is a usage error (exit 2).  `--poll-interval-ms` is 100..86400000 in poll10s mode;
// M5-Fix P2-6: with `--eval-mode event` it is 100..60000 (the safety-net cycle must run at least once a minute) - a
// larger value is a usage error (exit 2), whatever the order of the two flags.
#pragma once

#include "broker/shioaji_transport.hpp"
#include "core/enums.hpp"
#include "storage/secrets_store.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace gt::api {

struct ServerArgs {
    std::string host = "127.0.0.1";
    long long port = 8000;
    std::string data_dir = "data";
    std::optional<std::string> static_dir;
    std::string sidecar_dir = "broker_sidecar";
    std::string python_bin = "python";
    broker::ShioajiTransportKind shioaji_transport{broker::ShioajiTransportKind::Python};
    std::string shioaji_bin;
    core::EvalMode eval_mode{core::EvalMode::Poll10s};
    long long poll_ms = 10'000;
    bool monitor{true};
    bool offline{false};
    bool sidecars{true};
    bool seed{true};
    bool readonly{false};
    bool help{false};  // --help / -h: print usage, exit 0
};

inline constexpr long long kEventMaxPollMs = 60'000;  // M5-Fix P2-6: --eval-mode event safety-net ceiling

struct ServerArgsError {
    std::string message;  // "gridtrader_cpp: <message>" on stderr, then the usage text
    int exit_code{2};
};

// args[0] is the program name.  Never throws.
[[nodiscard]] std::variant<ServerArgs, ServerArgsError> parse_server_args(const std::vector<std::string>& args,
                                                                          const storage::EnvLookup& env);
[[nodiscard]] const char* server_usage_text() noexcept;

}  // namespace gt::api
