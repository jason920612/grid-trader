// GridTrader route C - sidecar process: platform-independent parts (see sidecar_process.hpp).  The OS specific
// spawn / kill code lives in sidecar_process_win.cpp and sidecar_process_posix.cpp.
#include "broker/sidecar_process.hpp"

#include "broker/sidecar_process_internal.hpp"
#include "core/crypto.hpp"
#include "market/feeds/feed_json_parse.hpp"
#include "storage/sqlite.hpp"

namespace gt::broker {

std::string_view to_string(SidecarTier t) noexcept {
    switch (t) {
        case SidecarTier::Live: return "live";
        case SidecarTier::Sim: return "sim";
    }
    return "sim";
}

std::optional<std::string> SidecarProcess::check_live_firewall(const SidecarConfig& config) {
    if (config.tier != SidecarTier::Live) return std::nullopt;
    if (config.script.filename() != "sidecar.py") {
        return "live tier refuses script '" + config.script.filename().string() +
               "': only broker_sidecar/sidecar.py may run a real-money session (never fake_sidecar.py)";
    }
    if (!config.extra_args.empty()) return "live tier refuses extra sidecar arguments (no fake / scenario switches)";
    return std::nullopt;
}

std::string SidecarProcess::new_token() {
    auto bytes = core::crypto::random_bytes(32);
    std::string t = core::crypto::urlsafe_base64_encode(bytes, false);
    core::crypto::secure_zero(bytes);
    return t;
}

namespace detail {

std::vector<std::string> sidecar_argv(const SidecarConfig& cfg, const std::string& transport_flag,
                                      const std::string& transport_value) {
    // UTF-8 (never the ANSI code page): the repository may live under a CJK directory on Windows.
    std::vector<std::string> a{storage::utf8_path(cfg.python), "-I", "-B", storage::utf8_path(cfg.script), "--tier",
                               std::string(to_string(cfg.tier))};
    if (transport_flag == "--tcp") {
        a.insert(a.end(), {"--tcp-host", "127.0.0.1", "--tcp-port", "0"});
    } else {
        a.insert(a.end(), {"--unix-socket", transport_value});
    }
    a.insert(a.end(), {"--max-sessions", std::to_string(cfg.max_sessions < 1 ? 1 : cfg.max_sessions)});
    if (cfg.tier == SidecarTier::Sim) a.insert(a.end(), cfg.extra_args.begin(), cfg.extra_args.end());
    return a;
}

tl::expected<SidecarEndpoint, std::string> parse_ready_line(const std::string& line, const std::string& token,
                                                             SidecarTier tier) {
    feeds::FeedJson j;
    try {
        j = feeds::parse_feed_json(line, 8);
    } catch (const feeds::FeedParseError& e) {
        return tl::unexpected(std::string("sidecar ready line is not JSON: ") + e.what());
    }
    if (!j.is_object() || j.value("event", std::string()) != "ready") return tl::unexpected("sidecar ready line lacks event=ready");
    SidecarEndpoint ep;
    ep.token = token;
    ep.tier = j.value("tier", std::string());
    if (ep.tier != to_string(tier)) return tl::unexpected("sidecar announced tier '" + ep.tier + "' (expected " + std::string(to_string(tier)) + ")");
    if (!j.contains("pid") || !j["pid"].is_number_integer()) return tl::unexpected("sidecar ready line lacks pid");
    ep.pid = j["pid"].get<std::int64_t>();
    const std::string transport = j.value("transport", std::string());
    if (transport == "tcp") {
        ep.host = j.value("host", std::string());
        if (ep.host != "127.0.0.1" && ep.host != "::1") return tl::unexpected("sidecar TCP host is not loopback");
        if (!j.contains("port") || !j["port"].is_number_integer()) return tl::unexpected("sidecar ready line lacks port");
        const std::int64_t port = j["port"].get<std::int64_t>();
        if (port <= 0 || port > 65535) return tl::unexpected("sidecar port out of range");
        ep.port = static_cast<std::uint16_t>(port);
    } else if (transport == "unix") {
        ep.unix_socket = true;
        ep.path = j.value("path", std::string());
        if (ep.path.empty()) return tl::unexpected("sidecar ready line lacks path");
    } else {
        return tl::unexpected("sidecar announced unknown transport '" + transport + "'");
    }
    return ep;
}

}  // namespace detail
}  // namespace gt::broker
