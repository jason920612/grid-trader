// GridTrader route C - shared native Shioaji daemon readiness probe & port allocation (see native_process.hpp).
#include "broker/native/native_process.hpp"

#include "broker/shioaji_common.hpp"
#include "core/crypto.hpp"
#include "core/text.hpp"

#include <charconv>
#include <chrono>
#include <thread>

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>

namespace gt::broker::native {
namespace {

std::filesystem::path default_runtime_dir() {
    std::error_code ec;
    auto base = std::filesystem::temp_directory_path(ec);
    if (base.empty()) base = std::filesystem::current_path(ec);
    return base / "gt-shioaji-native";
}

}  // namespace

bool is_supported_shioaji_version(std::string_view ver) noexcept {
    const std::string_view s = core::text::py_strip(ver);
    if (s.empty()) return false;
    const std::size_t dot1 = s.find('.');
    if (dot1 == std::string_view::npos || dot1 == 0) return false;
    const std::size_t dot2 = s.find('.', dot1 + 1);
    const std::string_view maj_s = s.substr(0, dot1);
    const std::string_view min_s =
        dot2 == std::string_view::npos ? s.substr(dot1 + 1) : s.substr(dot1 + 1, dot2 - dot1 - 1);
    int maj = 0;
    int min = 0;
    int patch = 0;
    const auto r1 = std::from_chars(maj_s.data(), maj_s.data() + maj_s.size(), maj);
    const auto r2 = std::from_chars(min_s.data(), min_s.data() + min_s.size(), min);
    if (r1.ec != std::errc() || r1.ptr != maj_s.data() + maj_s.size() || r2.ec != std::errc() ||
        r2.ptr != min_s.data() + min_s.size()) {
        return false;
    }
    if (dot2 != std::string_view::npos) {
        std::string_view rest = s.substr(dot2 + 1);
        const std::size_t sep = rest.find_first_of("-+");
        if (sep != std::string_view::npos) rest = rest.substr(0, sep);
        if (rest.empty()) return false;
        const auto r3 = std::from_chars(rest.data(), rest.data() + rest.size(), patch);
        if (r3.ec != std::errc() || r3.ptr != rest.data() + rest.size()) return false;
    }
    // P1-06: require approved Shioaji 1.8.1+ (reject older 1.8.0 and unqualified major >= 2).
    if (maj != 1) return false;
    return (min > 8) || (min == 8 && patch >= 1);
}

tl::expected<std::uint16_t, std::string> reserve_loopback_port() {
    try {
        asio::io_context io;
        asio::ip::tcp::acceptor acc(io);
        asio::error_code ec;
        acc.open(asio::ip::tcp::v4(), ec);
        if (ec) return tl::unexpected("failed to open loopback probe socket: " + ec.message());
        acc.bind(asio::ip::tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0), ec);
        if (ec) return tl::unexpected("failed to bind ephemeral loopback port: " + ec.message());
        const std::uint16_t port = acc.local_endpoint(ec).port();
        acc.close(ec);
        if (ec || port == 0) return tl::unexpected("failed to read ephemeral loopback port");
        return port;
    } catch (const std::exception& ex) {
        return tl::unexpected(std::string("ephemeral port allocation error: ") + ex.what());
    }
}

std::vector<std::string> build_native_argv(const NativeProcessConfig& cfg) {
    std::vector<std::string> args = {cfg.shioaji_bin.string(), "server", "start", "--no-open", "--auth"};
    if (cfg.tier == SidecarTier::Live) args.emplace_back("--production");
    return args;
}

void NativeProcess::stop(int grace_ms) {
    stop_os(grace_ms);
    cleanup_uds();
    pid_ = 0;
}

void NativeProcess::kill_now() {
    kill_os();
    cleanup_uds();
    pid_ = 0;
}

bool NativeProcess::alive() const { return alive_os(); }

void NativeProcess::cleanup_uds() {
    if (uds_path_.empty()) return;
    std::error_code ec;
    std::filesystem::remove(uds_path_, ec);
    uds_path_.clear();
}

tl::expected<NativeProcessStarted, std::string> NativeProcess::start() {
    if (alive()) return tl::unexpected(std::string("native shioaji daemon already running"));
    if (cfg_.shioaji_bin.empty()) return tl::unexpected(std::string("native shioaji binary path is empty"));
    // P2-05: require absolute executable path on Live tier; resolve canonical path before exec.
    if (cfg_.tier == SidecarTier::Live && !cfg_.shioaji_bin.is_absolute()) {
        return tl::unexpected(std::string("live native shioaji binary path must be absolute"));
    }
    std::error_code ec;
    const std::filesystem::path abs_bin = std::filesystem::weakly_canonical(cfg_.shioaji_bin, ec);
    if (!ec && !abs_bin.empty()) cfg_.shioaji_bin = abs_bin;
    if (!std::filesystem::is_regular_file(cfg_.shioaji_bin, ec)) {
        return tl::unexpected("native shioaji binary not found: " + cfg_.shioaji_bin.string());
    }
    if (cfg_.api_key.empty() || cfg_.secret_key.empty()) {
        return tl::unexpected(std::string("missing SJ_API_KEY / SJ_SEC_KEY for native shioaji daemon"));
    }
    if (cfg_.tier == SidecarTier::Live && (cfg_.ca_path.empty() || cfg_.ca_passwd.empty())) {
        return tl::unexpected(std::string("live native shioaji daemon requires CA path and CA password"));
    }

    const auto port = reserve_loopback_port();
    if (!port) return tl::unexpected(port.error());

    const std::filesystem::path rt_dir = cfg_.runtime_dir.empty() ? default_runtime_dir() : cfg_.runtime_dir;
    std::filesystem::create_directories(rt_dir, ec);
    if (ec) return tl::unexpected("cannot create native runtime dir: " + ec.message());

    const std::string tag = cfg_.session_tag.empty() ? "default" : cfg_.session_tag.substr(0, 16);
    const std::string tier_s(to_string(cfg_.tier));
    const std::filesystem::path home_dir = rt_dir / ("home-" + tier_s + "-" + tag);
    std::filesystem::create_directories(home_dir, ec);
    if (ec) return tl::unexpected("cannot create native SJ_HOME_PATH: " + ec.message());

    const std::string rand_hex = core::crypto::hex_encode(core::crypto::random_bytes(6));
#if defined(_WIN32)
    const bool use_uds = false;
    uds_path_.clear();
#else
    const bool use_uds = true;
    uds_path_ = (rt_dir / ("sj-" + tier_s + "-" + rand_hex + ".sock")).string();
    if (uds_path_.size() >= 100) {
        return tl::unexpected("native UDS socket path exceeds sun_path limit");
    }
    std::filesystem::remove(uds_path_, ec);
#endif

    std::vector<std::pair<std::string, std::string>> child_env;
    child_env.emplace_back("SJ_API_KEY", cfg_.api_key);
    child_env.emplace_back("SJ_SEC_KEY", cfg_.secret_key);
    child_env.emplace_back("SJ_PRODUCTION", cfg_.tier == SidecarTier::Live ? "true" : "false");
    child_env.emplace_back("SJ_HOME_PATH", home_dir.string());
    child_env.emplace_back("SJ_HTTP_ADDR", "127.0.0.1:" + std::to_string(*port));
    child_env.emplace_back("SJ_UDS_DISABLE", use_uds ? "false" : "true");
    if (use_uds) child_env.emplace_back("SJ_UDS_PATH", uds_path_);
    child_env.emplace_back("SJ_HTTP_AUTH", "true");
    child_env.emplace_back("SJ_HTTP_CORS", "false");
    child_env.emplace_back("SJ_HTTP_LOG", "false");
    child_env.emplace_back("SJ_TIMEOUT", std::to_string(std::max(cfg_.sdk_timeout_ms, 5'000)));
    child_env.emplace_back("SJ_HTTP_TIMEOUT", std::to_string(std::max(cfg_.http_timeout_s, 10)));
    if (cfg_.tier == SidecarTier::Live) {
        child_env.emplace_back("SJ_CA_PATH", cfg_.ca_path);
        child_env.emplace_back("SJ_CA_PASSWD", cfg_.ca_passwd);
    }

    struct EnvWiper {
        std::vector<std::pair<std::string, std::string>>& env;
        ~EnvWiper() {
            for (auto& [k, v] : env) core::crypto::secure_zero(v);
        }
    } wipe_env{child_env};

    // P1-12: on Live production, discard raw daemon stdout/stderr to /dev/null / NUL (never persist unredacted logs).
    const std::filesystem::path log_path =
        (cfg_.tier == SidecarTier::Live || cfg_.log_dir.empty())
            ? std::filesystem::path()
            : (cfg_.log_dir / ("shioaji_native_" + tier_s + ".log"));

    const auto spawn_res = spawn_os(build_native_argv(cfg_), child_env, log_path);
    for (auto& [k, v] : child_env) {
        core::crypto::secure_zero(v);
    }
    if (!spawn_res) {
        cleanup_uds();
        return tl::unexpected(spawn_res.error());
    }

    NativeEndpoint ep;
    ep.use_uds = use_uds;
    ep.uds_path = uds_path_;
    ep.base_url = use_uds ? std::string("http://localhost") : ("http://127.0.0.1:" + std::to_string(*port));
    ep.auth_header = "Bearer " + cfg_.api_key + ":" + cfg_.secret_key;

    const auto fail_wipe = [&](std::string msg) -> tl::expected<NativeProcessStarted, std::string> {
        core::crypto::secure_zero(ep.auth_header);
        kill_now();
        return tl::unexpected(std::move(msg));
    };

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(cfg_.ready_timeout_ms, 5'000));
    std::string last_probe_err = "daemon did not become ready";
    while (std::chrono::steady_clock::now() < deadline) {
        if (!alive()) {
            return fail_wipe("native shioaji daemon exited prematurely before ready (" + last_probe_err + ")");
        }
        NativeHttpRequest info_req;
        info_req.method = "GET";
        info_req.path = "/api/v1/info";
        info_req.timeout_ms = 2'000;
        info_req.connect_timeout_ms = 1'000;
        info_req.require_auth = false;
        const NativeHttpResponse info_resp = perform_native_http(ep, info_req);
        if (info_resp.transport_ok && info_resp.http_status == 200) {
            const auto info_json = parse_native_json(info_resp.body);
            if (!info_json || !info_json->is_object()) {
                last_probe_err = "malformed /api/v1/info JSON";
            } else {
                const FeedJson& sim_v = field(*info_json, "simulation");
                const bool want_sim = (cfg_.tier == SidecarTier::Sim);
                if (!sim_v.is_boolean() || sim_v.get<bool>() != want_sim) {
                    return fail_wipe("native shioaji daemon tier/simulation mismatch (hard firewall)");
                }
                const std::string ver = wire_str(field(*info_json, "version"));
                if (!is_supported_shioaji_version(ver)) {
                    return fail_wipe("unsupported native shioaji server version: " + ver);
                }
                // P1-05: require unambiguous non-empty instance_id consistent between body and header!
                const std::string body_inst = wire_str(field(*info_json, "instance_id"));
                if (body_inst.empty() || info_resp.instance_header_count != 1 || info_resp.instance_id != body_inst) {
                    return fail_wipe("native shioaji daemon /info X-Shioaji-Instance missing or disagreed with body");
                }
                const FeedJson& harness = field(*info_json, "agent_harness");
                const bool harness_on =
                    harness.is_object() && field(harness, "enabled").is_boolean() && field(harness, "enabled").get<bool>();

                NativeHttpRequest health_req;
                health_req.method = "GET";
                health_req.path = "/api/v1/health";
                health_req.timeout_ms = 3'000;
                health_req.connect_timeout_ms = 1'000;
                health_req.require_auth = false;
                const NativeHttpResponse h_resp = perform_native_http(ep, health_req);
                if (h_resp.transport_ok && h_resp.http_status == 200) {
                    const auto h_json = parse_native_json(h_resp.body);
                    if (h_json && h_json->is_object()) {
                        const std::string h_body_inst = wire_str(field(*h_json, "instance_id"));
                        const bool h_inst_ok = h_resp.instance_header_count == 1 && h_resp.instance_id == body_inst &&
                                               !h_body_inst.empty() && h_body_inst == body_inst;
                        const std::string h_status = core::text::ascii_lower(wire_str(field(*h_json, "status")));
                        const FeedJson& ts_v = field(*h_json, "token_stale");
                        const bool token_stale_invalid = !ts_v.is_null() && !ts_v.is_boolean();
                        const bool token_stale = token_stale_invalid || (ts_v.is_boolean() && ts_v.get<bool>());
                        if (!h_inst_ok) {
                            return fail_wipe("native shioaji daemon /health X-Shioaji-Instance mismatch");
                        }
                        if (h_status == "healthy" && !token_stale && alive()) {
                            NativeProcessStarted out;
                            out.endpoint = std::move(ep);
                            out.instance_id = body_inst;
                            out.server_version = ver;
                            out.simulation = want_sim;
                            out.agent_harness_enabled = harness_on;
                            out.pid = pid_;
                            out.info = *info_json;
                            out.health = *h_json;
                            return out;
                        }
                        last_probe_err = token_stale ? "health token_stale=true" : ("health status=" + h_status);
                    }
                } else {
                    last_probe_err = h_resp.transport_ok ? ("health HTTP " + std::to_string(h_resp.http_status)) : h_resp.error;
                }
            }
        } else {
            last_probe_err = info_resp.transport_ok ? ("info HTTP " + std::to_string(info_resp.http_status)) : info_resp.error;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    return fail_wipe("native shioaji daemon startup timed out (" + last_probe_err + ")");
}

}  // namespace gt::broker::native
