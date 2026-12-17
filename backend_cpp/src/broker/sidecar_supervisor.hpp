// GridTrader route C - owns ONE tier's sidecar process + RPC connection and keeps it alive.
//
//   hello firewall  protocol MAJOR must be 1; announced tier must match; hello.pid must equal the ready-line pid;
//                   the LIVE tier accepts ONLY an SDK named exactly "shioaji" (allow-list, M3 P2-6: a test double or
//                   any unknown SDK can never carry real money).
//   watchdog        sys.ping every 5 s with a 3 s deadline; a missed ping, a lost connection or a dead process kills
//                   the tree and restarts with back-off 1 / 2 / 5 / 10 / 20 / 30 / 60 s (300 s, silent, inside the
//                   SinoPac 06:00-08:00 Taipei maintenance window).  Crash-loop guard (M3 P1-4): the back-off step
//                   resets only after the sidecar stayed healthy for stable_reset_ms (300 s) in a row, and at most
//                   max_restarts_per_hour spawns happen per rolling hour - beyond that every restart waits the
//                   maintenance interval (300 s).  After every successful (re)start the restart handler runs
//                   (brokers re-open their sessions through their own reconnect back-off and run a FULL order.sync -
//                   orders placed before the crash are reconciled, never re-sent).
//   threads         every spawn happens on the supervisor's own long-lived thread (PR_SET_PDEATHSIG is tied to the
//                   spawning THREAD on Linux).
#pragma once

#include "broker/shioaji_transport.hpp"
#include "broker/sidecar_process.hpp"
#include "broker/sidecar_rpc.hpp"
#include "core/clock.hpp"

#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace gt::broker {

struct SupervisorOptions {
    SidecarConfig process;
    std::string client_name = "gridtrader-cpp/0.3.0-m3";
    int ping_interval_ms = 5'000;
    int ping_timeout_ms = 3'000;
    int order_lane_stall_ms = 45'000;    // V-P1-3: order lane stuck > 45 s triggers watchdog teardown & restart
    int query_lane_stall_ms = 90'000;    // V-P1-3: query lane stuck > 90 s triggers watchdog teardown & restart
    int quote_lane_stall_ms = 60'000;    // D05-P2: quote lane stuck > 60 s triggers watchdog teardown & restart
    std::vector<int> backoff_ms{1'000, 2'000, 5'000, 10'000, 20'000, 30'000, 60'000};
    int maintenance_backoff_ms = 300'000;
    int stable_reset_ms = 300'000;       // healthy this long in a row before the back-off step resets
    int max_restarts_per_hour = 12;      // spawns per rolling window; beyond it: maintenance_backoff_ms per restart
    int restart_window_ms = 3'600'000;
    bool watchdog = true;
};

// Delay before the next spawn: maintenance window or restart cap -> maintenance_backoff_ms, else backoff[attempt].
int restart_delay_ms(const SupervisorOptions& options, int attempt, std::size_t restarts_in_window,
                     bool maintenance_window) noexcept;

class SidecarSupervisor final : public IShioajiTransport {
public:
    SidecarSupervisor(SupervisorOptions options, const core::IClock& clock);
    ~SidecarSupervisor() override;
    SidecarSupervisor(const SidecarSupervisor&) = delete;
    SidecarSupervisor& operator=(const SidecarSupervisor&) = delete;

    // Spawns, connects and validates; returns the hello result (or why it refused).  Starts the watchdog.
    tl::expected<FeedJson, std::string> start() override;
    void stop() override;
    RpcResult call(const std::string& method, FeedJson params, int timeout_ms = 0) override;
    RpcResult call_guarded(const std::string& method, FeedJson params, int timeout_ms,
                           std::shared_ptr<const std::atomic<bool>> kill_abort) override;
    void set_kill_gate(const std::string& account_kind, bool active, std::uint64_t seq = 0) noexcept override;
    // Several brokers (TW + US of one tier) share the sidecar: handlers are keyed and fanned out.
    void add_event_handler(const std::string& key, SidecarRpc::EventHandler handler) override;
    void add_restart_handler(const std::string& key, std::function<void(int generation)> handler) override;
    void remove_handlers(const std::string& key) override;
    // Test / fault hooks: kill the process tree now (the watchdog must notice and restart).
    void kill_process_for_test();

    [[nodiscard]] bool ready() const override;
    [[nodiscard]] int generation() const override;
    [[nodiscard]] int restarts() const;
    [[nodiscard]] int restart_attempt() const;   // current back-off step (0 after a stable period)
    [[nodiscard]] bool restarts_capped() const;  // the per-hour restart cap is in force
    [[nodiscard]] std::int64_t pid() const;
    [[nodiscard]] FeedJson hello() const;
    [[nodiscard]] SidecarTier tier() const noexcept override { return opt_.process.tier; }
    [[nodiscard]] ShioajiTransportKind kind() const noexcept override { return ShioajiTransportKind::Python; }
    [[nodiscard]] std::string last_error() const override;

    static std::optional<std::string> validate_hello(SidecarTier tier, const FeedJson& hello, std::int64_t ready_pid);

private:
    tl::expected<FeedJson, std::string> spawn_once();
    void teardown(const std::string& reason = {});
    void notify_sidecar_exit();
    void loop();
    bool wait_or_stop(int ms);           // true when stopping
    bool wait_ping_or_disconnect(int ms);  // true when stopping (wakes early on disconnect)

    SupervisorOptions opt_;
    const core::IClock& clock_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread thread_;
    std::unique_ptr<SidecarProcess> proc_;
    std::shared_ptr<SidecarRpc> rpc_;
    std::shared_ptr<std::map<std::string, SidecarRpc::EventHandler>> on_event_ =
        std::make_shared<std::map<std::string, SidecarRpc::EventHandler>>();
    std::map<std::string, std::function<void(int)>> on_restart_;
    SidecarRpc::EventHandler fanout();
    FeedJson hello_;
    std::string last_error_;
    bool stopping_{false};
    bool ready_{false};
    bool disconnected_{false};
    bool start_done_{false};
    tl::expected<FeedJson, std::string> start_result_{tl::unexpected(std::string("not started"))};
    int generation_{0};
    int restarts_{0};
    int attempt_{0};
    bool capped_{false};
    std::int64_t pid_{0};
    struct KillGateState {
        std::uint64_t last_src_seq{0};
        std::uint64_t wire_seq{0};
        bool active{false};
    };
    std::uint64_t kill_seq_{0};
    std::map<std::string, KillGateState> kill_gates_;  // R7-03: separate source seq vs supervisor wire seq
};

}  // namespace gt::broker
