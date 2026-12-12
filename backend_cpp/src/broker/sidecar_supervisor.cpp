// GridTrader route C - sidecar supervisor / watchdog (see sidecar_supervisor.hpp).
#include "broker/sidecar_supervisor.hpp"

#include "market/session_tw.hpp"

#include <algorithm>
#include <deque>

namespace gt::broker {

int restart_delay_ms(const SupervisorOptions& o, int attempt, std::size_t restarts_in_window, bool maintenance) noexcept {
    if (maintenance) return o.maintenance_backoff_ms;
    if (o.max_restarts_per_hour > 0 && restarts_in_window >= static_cast<std::size_t>(o.max_restarts_per_hour)) {
        return o.maintenance_backoff_ms;  // crash loop: at most one login attempt per maintenance interval
    }
    if (o.backoff_ms.empty()) return 1'000;
    const std::size_t i = std::min<std::size_t>(static_cast<std::size_t>(std::max(attempt, 0)), o.backoff_ms.size() - 1);
    return o.backoff_ms[i];
}

SidecarSupervisor::SidecarSupervisor(SupervisorOptions options, const core::IClock& clock)
    : opt_(std::move(options)), clock_(clock) {}

SidecarSupervisor::~SidecarSupervisor() { stop(); }

std::optional<std::string> SidecarSupervisor::validate_hello(SidecarTier tier, const FeedJson& hello, std::int64_t ready_pid) {
    if (!hello.is_object()) return "sys.hello result is not an object";
    const std::string version = hello.value("protocol_version", std::string());
    if (version.substr(0, version.find('.')) != "1") return "sidecar protocol " + version + " (this client speaks 1.x)";
    if (hello.value("tier", std::string()) != to_string(tier)) return "sidecar tier mismatch in sys.hello";
    if (!hello.contains("pid") || !hello["pid"].is_number_integer() || hello["pid"].get<std::int64_t>() != ready_pid) {
        return "sys.hello pid does not match the ready-line pid";
    }
    std::string sdk_name;
    if (hello.contains("sdk") && hello["sdk"].is_object() && hello["sdk"].contains("name") && hello["sdk"]["name"].is_string()) {
        sdk_name = hello["sdk"]["name"].get<std::string>();
    }
    if (tier == SidecarTier::Live && sdk_name != "shioaji") {  // allow-list (P2-6): never a deny-list
        return "LIVE tier accepts only the real Shioaji SDK (sys.hello sdk.name must be \"shioaji\", got \"" + sdk_name +
               "\"; real-money firewall)";
    }
    return std::nullopt;
}

tl::expected<FeedJson, std::string> SidecarSupervisor::spawn_once() {
    auto proc = std::make_unique<SidecarProcess>(opt_.process);
    auto ep = proc->start();
    if (!ep) return tl::unexpected(ep.error());
    auto rpc = std::make_shared<SidecarRpc>();
    rpc->set_event_handler(fanout());
    auto hello = rpc->connect(*ep, opt_.client_name, 15'000);
    if (!hello) {
        rpc->close();
        proc->kill_now();
        return tl::unexpected(hello.error());
    }
    if (auto refused = validate_hello(opt_.process.tier, *hello, ep->pid)) {
        rpc->close();
        proc->kill_now();
        return tl::unexpected(*refused);
    }
    // V-P1-6: notify brokers immediately on unexpected sidecar disconnect and wake watchdog without waiting ping_interval_ms.
    rpc->set_disconnect_handler([this](const std::string&) { notify_sidecar_exit(); });
    const std::lock_guard<std::mutex> lock(mutex_);
    proc_ = std::move(proc);
    rpc_ = std::move(rpc);
    hello_ = *hello;
    pid_ = ep->pid;
    ready_ = true;
    disconnected_ = false;
    ++generation_;
    return *hello;
}

void SidecarSupervisor::notify_sidecar_exit() {
    bool emit_exit = false;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        emit_exit = ready_ && !stopping_;
        ready_ = false;
        disconnected_ = true;
    }
    cv_.notify_all();
    if (emit_exit) {
        FeedJson p = FeedJson::object();
        p["kind"] = "sidecar_exit";
        fanout()("evt.session", p);
    }
}

void SidecarSupervisor::teardown(const std::string& reason) {
    std::unique_ptr<SidecarProcess> proc;
    std::shared_ptr<SidecarRpc> rpc;
    bool emit_exit = false;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        emit_exit = ready_ && !stopping_;
        ready_ = false;
        disconnected_ = false;
        proc = std::move(proc_);
        rpc = std::move(rpc_);
    }
    if (rpc) {
        rpc->set_disconnect_handler(nullptr);
        rpc->close();
    }
    if (proc) proc->stop(3'000);
    if (emit_exit) {
        FeedJson p = FeedJson::object();
        p["kind"] = "sidecar_exit";
        if (!reason.empty()) p["reason"] = reason;
        fanout()("evt.session", p);
    }
}

bool SidecarSupervisor::wait_or_stop(int ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, std::chrono::milliseconds(ms), [this] { return stopping_; });
}

bool SidecarSupervisor::wait_ping_or_disconnect(int ms) {
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait_for(lock, std::chrono::milliseconds(ms), [this] { return stopping_ || disconnected_; });
    return stopping_;
}

void SidecarSupervisor::loop() {
    auto first = spawn_once();
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        start_result_ = first;
        start_done_ = true;
        if (!first) last_error_ = first.error();
    }
    cv_.notify_all();
    if (!first || !opt_.watchdog) {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] { return stopping_; });
        return;
    }
    int attempt = 0;
    int ping_misses = 0;
    std::int64_t healthy_since = clock_.now_mono_ms();
    std::deque<std::int64_t> spawns;  // mono ms of every restart spawn inside the rolling window
    for (;;) {
        if (wait_ping_or_disconnect(opt_.ping_interval_ms)) return;
        std::shared_ptr<SidecarRpc> rpc;
        bool alive = false;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            rpc = rpc_;
            alive = proc_ && proc_->running() && !disconnected_;
        }
        bool healthy = alive && rpc && rpc->connected();
        std::string down_reason;
        if (!alive) down_reason = "process_exited";
        else if (!rpc || !rpc->connected()) down_reason = "rpc_disconnected";
        if (healthy) {
            FeedJson nonce = FeedJson::object();
            nonce["nonce"] = generation();
            auto pong = rpc->call("sys.ping", std::move(nonce), opt_.ping_timeout_ms);
            if (!pong) {
                ++ping_misses;
                if (ping_misses < 2) continue;  // tolerate a single transient ping stall before killing live sidecar
                down_reason = "sys_ping_timeout";
                healthy = false;
            } else {
                ping_misses = 0;
            }
            // V-P1-3: detect deadlocked order/query lanes even when main read loop still replies to sys.ping.
            if (healthy && pong->is_object() && pong->contains("lanes") && (*pong)["lanes"].is_object()) {
                const FeedJson& lanes = (*pong)["lanes"];
                auto lane_stalled = [&](const char* lname, int max_ms) -> std::string {
                    if (max_ms <= 0 || !lanes.contains(lname) || !lanes[lname].is_object()) return {};
                    const FeedJson& st = lanes[lname];
                    if (st.contains("inflight_age_ms") && st["inflight_age_ms"].is_number_integer()) {
                        const std::int64_t age = st["inflight_age_ms"].get<std::int64_t>();
                        if (age > max_ms) {
                            const std::string m = st.value("inflight_method", std::string("unknown"));
                            return std::string(lname) + "_lane_stalled:" + m + ":" + std::to_string(age) + "ms";
                        }
                    }
                    return {};
                };
                for (const auto& [lname, max_ms] : {std::pair<const char*, int>{"order", opt_.order_lane_stall_ms},
                                                    {"query", opt_.query_lane_stall_ms},
                                                    {"quote", opt_.quote_lane_stall_ms}}) {
                    if (auto r = lane_stalled(lname, max_ms); !r.empty()) {
                        down_reason = std::move(r);
                        healthy = false;
                        break;
                    }
                }
            }
        }
        if (healthy) {
            ping_misses = 0;
            // P1-4: a sidecar that crashes every few minutes never earns a reset - only a stable window does.
            if (attempt > 0 && clock_.now_mono_ms() - healthy_since >= opt_.stable_reset_ms) attempt = 0;
            const std::lock_guard<std::mutex> lock(mutex_);
            attempt_ = attempt;
            continue;
        }
        ping_misses = 0;
        teardown(down_reason);  // hung or dead: kill the whole tree, then restart with back-off
        for (;;) {
            const std::int64_t now = clock_.now_mono_ms();
            while (!spawns.empty() && now - spawns.front() >= opt_.restart_window_ms) spawns.pop_front();
            const bool capped = opt_.max_restarts_per_hour > 0 &&
                                spawns.size() >= static_cast<std::size_t>(opt_.max_restarts_per_hour);
            {
                const std::lock_guard<std::mutex> lock(mutex_);
                attempt_ = attempt;
                capped_ = capped;
            }
            const int delay = restart_delay_ms(opt_, attempt, spawns.size(),
                                               market::is_sinopac_maintenance_window(clock_.now_utc_ms()));
            if (wait_or_stop(delay)) return;
            ++attempt;
            spawns.push_back(clock_.now_mono_ms());
            auto again = spawn_once();
            if (again) break;
            const std::lock_guard<std::mutex> lock(mutex_);
            last_error_ = again.error();
        }
        healthy_since = clock_.now_mono_ms();
        std::map<std::string, std::function<void(int)>> handlers;
        int gen = 0;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            ++restarts_;
            attempt_ = attempt;
            handlers = on_restart_;
            gen = generation_;
        }
        for (auto& [key, handler] : handlers) {
            try {
                if (handler) handler(gen);  // brokers: re-open sessions + FULL order.sync
            } catch (...) {
            }
        }
    }
}

tl::expected<FeedJson, std::string> SidecarSupervisor::start() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (thread_.joinable()) return start_result_;
    stopping_ = false;
    start_done_ = false;
    thread_ = std::thread([this]() { loop(); });
    cv_.wait(lock, [this] { return start_done_; });
    return start_result_;
}

void SidecarSupervisor::stop() {
    std::shared_ptr<SidecarRpc> rpc;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        rpc = rpc_;
    }
    cv_.notify_all();
    // D05-P1-3: close active RPC first so an in-flight sys.ping on loop() unblocks before joining thread_.
    if (rpc) {
        rpc->set_disconnect_handler(nullptr);
        rpc->close();
    }
    if (thread_.joinable()) thread_.join();
    teardown();
}

RpcResult SidecarSupervisor::call(const std::string& method, FeedJson params, int timeout_ms) {
    std::shared_ptr<SidecarRpc> rpc;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        rpc = rpc_;
    }
    if (!rpc) {
        RpcError e;
        e.transport = true;
        e.message = "sidecar is not running";
        e.data = FeedJson::object();
        e.data["outcome_unknown"] = false;  // V-P1-6: never written to any socket
        e.method = method;
        return tl::unexpected(e);
    }
    return rpc->call(method, std::move(params), timeout_ms);
}

SidecarRpc::EventHandler SidecarSupervisor::fanout() {
    std::weak_ptr<std::map<std::string, SidecarRpc::EventHandler>> weak = on_event_;
    return [this, weak](const std::string& method, const FeedJson& params) {
        std::vector<SidecarRpc::EventHandler> targets;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (auto m = weak.lock()) {
                for (const auto& [k, h] : *m) targets.push_back(h);
            }
        }
        for (const auto& h : targets) {
            if (h) h(method, params);
        }
    };
}

void SidecarSupervisor::add_event_handler(const std::string& key, SidecarRpc::EventHandler handler) {
    const std::lock_guard<std::mutex> lock(mutex_);
    (*on_event_)[key] = std::move(handler);
}

void SidecarSupervisor::add_restart_handler(const std::string& key, std::function<void(int)> handler) {
    const std::lock_guard<std::mutex> lock(mutex_);
    on_restart_[key] = std::move(handler);
}

void SidecarSupervisor::remove_handlers(const std::string& key) {
    const std::lock_guard<std::mutex> lock(mutex_);
    on_event_->erase(key);
    on_restart_.erase(key);
}

void SidecarSupervisor::kill_process_for_test() {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (proc_) proc_->kill_now();
}

bool SidecarSupervisor::ready() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return ready_;
}
int SidecarSupervisor::generation() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return generation_;
}
int SidecarSupervisor::restarts() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return restarts_;
}
int SidecarSupervisor::restart_attempt() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return attempt_;
}
bool SidecarSupervisor::restarts_capped() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return capped_;
}
std::int64_t SidecarSupervisor::pid() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return pid_;
}
FeedJson SidecarSupervisor::hello() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return hello_;
}
std::string SidecarSupervisor::last_error() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return last_error_;
}

}  // namespace gt::broker
