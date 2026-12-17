// M4-C2 API test rig: a REAL api::AppServer (all 54 routes, /ws, SPA) on 127.0.0.1:0 over a temp data dir and a temp
// frontend dist, offline market data, no monitor, no sidecars, scripted (failing) HTTP clients - zero network.
#pragma once

#include "doctest_include.hpp"
#include "m2_http_client.hpp"
#include "m3_mock_http.hpp"

#include "api/app_server.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

namespace m4capi {

using Json = nlohmann::json;

class TempDir {
public:
    explicit TempDir(const char* tag) {
        static std::atomic<int> n{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() / (std::string("gt_m4c_") + tag + "_" + std::to_string(stamp) + "_" + std::to_string(++n));
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

struct Reply {
    int status{0};
    m2test::Resp raw;
    Json json;
    [[nodiscard]] std::string header(const std::string& lower) const { return raw.header(lower); }
    [[nodiscard]] std::string detail() const {
        return json.is_object() && json.contains("detail") && json["detail"].is_string() ? json["detail"].get<std::string>() : std::string();
    }
};

struct Rig {
    TempDir data{"data"};
    TempDir dist{"dist"};
    std::unique_ptr<gt::api::AppServer> srv;
    std::uint16_t port{0};

    explicit Rig(bool seed = false, bool trust_reverse_proxy = false) {
        std::filesystem::create_directories(dist.path() / "assets");
        std::ofstream(dist.path() / "index.html") << "<!doctype html><title>GridTrader</title>";
        std::ofstream(dist.path() / "assets" / "app.js") << "console.log('gt');";
        gt::api::AppServerConfig c;
        c.host = "127.0.0.1";
        c.port = 0;
        c.data_dir = data.path();
        c.static_dir = dist.path();
        c.monitor = false;
        c.offline = true;
        c.sidecars = false;
        c.seed_demo = seed;
        c.http_workers = 16;
        c.market_http = std::make_shared<m3test::MockHttp>();
        c.telegram_http = std::make_shared<m3test::MockHttp>();
        c.env = [trust_reverse_proxy](std::string_view name) -> std::optional<std::string> {
            if (trust_reverse_proxy && name == "GRIDTRADER_TRUST_REVERSE_PROXY") return "1";
            return std::nullopt;
        };
        srv = std::make_unique<gt::api::AppServer>(c);
        srv->start();
        port = srv->port();
    }
    ~Rig() {
        if (srv) srv->stop();
    }

    Reply call(const std::string& method, const std::string& target, const std::string& body = {}, const std::string& account = "paper",
               m2test::Headers extra = {}) {
        bool own_host = false;
        for (const auto& e : extra) own_host = own_host || e.first == "Host";
        m2test::Headers h = {{"Content-Type", "application/json"}};
        if (!own_host) h.emplace_back("Host", "127.0.0.1");
        if (!account.empty()) h.emplace_back("X-Account-Id", account);
        for (auto& e : extra) h.push_back(std::move(e));
        Reply r;
        r.raw = m2test::request(port, method, target, h, body);
        r.status = r.raw.status;
        try {
            r.json = r.raw.body.empty() ? Json() : Json::parse(r.raw.body);
        } catch (const std::exception&) {
            r.json = Json();
        }
        return r;
    }
    Reply post(const std::string& target, const Json& body, const std::string& account = "paper", m2test::Headers extra = {}) {
        return call("POST", target, body.dump(), account, std::move(extra));
    }
};

inline m2test::Headers idem(const std::string& key) { return {{"X-Idempotency-Key", key}}; }

}  // namespace m4capi
