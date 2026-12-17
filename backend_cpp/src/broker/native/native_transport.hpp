// GridTrader route C - zero-Python native C++20 IShioajiTransport for standalone `shioaji 1.8.1 server` (HTTP + SSE).
//
// Hardened lifecycle & concurrency architecture (eliminates P0-01, P0-02, P0-03, P1-07, P1-08, P1-10):
//   - Dedicated long-lived supervisor_thread_ owns NativeProcess::start() and stop(), so Linux PR_SET_PDEATHSIG is
//     permanently tied to supervisor_thread_ (never a short-lived reconnect_thread_).
//   - Asynchronous non-blocking loss queue (request_daemon_loss) handles X-Shioaji-Instance mismatches and SSE drops
//     WITHOUT acquiring session_mu_ or calling sse_.stop() from inside session.open or the SSE worker thread.
//   - Immutable SessionSnapshot is published ONLY after complete bootstrap (info, health, accounts, live CA expiry,
//     trade subscriptions, SSE, US halt book), eliminating cross-account queued mutations and data races.
#pragma once

#include "broker/native/native_process.hpp"
#include "broker/native/native_protocol.hpp"
#include "broker/native/native_scheduler.hpp"
#include "broker/native/native_sse.hpp"
#include "broker/shioaji_transport.hpp"
#include "core/clock.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace gt::broker::native {

struct NativeTransportOptions {
    SidecarTier tier{SidecarTier::Sim};
    std::filesystem::path shioaji_bin;
    std::filesystem::path runtime_dir;
    std::filesystem::path log_dir;
    bool watchdog{true};
    int ping_interval_ms{5'000};
    int ready_timeout_ms{45'000};
    int order_lane_stall_ms{45'000};
    int query_lane_stall_ms{90'000};
    int quote_lane_stall_ms{60'000};
    int sse_stale_ms{NativeSseClient::kDefaultStaleMs};
    ProtocolTiming timing{};
    // Sim-only test seam; unconditionally refused when tier == SidecarTier::Live.
    std::string base_url_override;
};

class NativeShioajiTransport final : public IShioajiTransport {
public:
    NativeShioajiTransport(NativeTransportOptions options, const core::IClock& clock);
    ~NativeShioajiTransport() override;
    NativeShioajiTransport(const NativeShioajiTransport&) = delete;
    NativeShioajiTransport& operator=(const NativeShioajiTransport&) = delete;

    tl::expected<FeedJson, std::string> start() override;
    void stop() override;
    RpcResult call(const std::string& method, FeedJson params, int timeout_ms = 0) override;
    RpcResult call_guarded(const std::string& method, FeedJson params, int timeout_ms,
                           std::shared_ptr<const std::atomic<bool>> kill_abort) override;

    void add_event_handler(const std::string& key, SidecarRpc::EventHandler handler) override;
    void add_restart_handler(const std::string& key, std::function<void(int generation)> handler) override;
    void remove_handlers(const std::string& key) override;
    void request_halt_resync(const std::string& session_id) noexcept override;

    [[nodiscard]] bool ready() const override;
    [[nodiscard]] int generation() const override;
    [[nodiscard]] SidecarTier tier() const noexcept override { return opt_.tier; }
    [[nodiscard]] ShioajiTransportKind kind() const noexcept override { return ShioajiTransportKind::Http; }
    [[nodiscard]] std::string last_error() const override;

    [[nodiscard]] bool sse_live() const;
    [[nodiscard]] bool halt_coverage_ok() const;
    [[nodiscard]] std::string current_instance_id() const;

private:
    struct LossNotice {
        int daemon_gen{0};
        std::string reason;
    };

    RpcResult handle_sys_hello();
    RpcResult handle_sys_ping(const FeedJson& params);
    RpcResult handle_sys_shutdown();
    RpcResult handle_session_open(const FeedJson& params, int timeout_ms);
    RpcResult handle_session_close(const FeedJson& params);
    RpcResult handle_report_ack_recovery(const FeedJson& params);

    // Executes process spawn/stop synchronously ON supervisor_thread_ (guarantees Linux PR_SET_PDEATHSIG lifetime).
    tl::expected<NativeProcessStarted, std::string> spawn_on_supervisor(NativeProcessConfig pcfg);
    void stop_proc_on_supervisor();

    tl::expected<void, RpcError> ensure_trade_subscriptions(const RequestFence& fence, InstanceLossCallback on_inst = {});
    void bootstrap_us_halts(const RequestFence& fence, InstanceLossCallback on_inst = {});
    void start_sse_for(const std::shared_ptr<const SessionSnapshot>& snap);
    void teardown_active_session(int expected_daemon_gen, const std::string& reason, bool notify_restart);
    void request_daemon_loss(int daemon_gen, std::string reason);  // strictly non-blocking (safe from any thread)
    void emit_event(const std::string& method, const FeedJson& params);
    void emit_log(const std::string& level, const std::string& message);
    void supervisor_loop();
    [[nodiscard]] bool on_supervisor_thread() const noexcept;
    [[nodiscard]] std::shared_ptr<const SessionSnapshot> validate_session_snap(const FeedJson& params,
                                                                               std::string* out_err = nullptr) const;
    [[nodiscard]] static std::string compute_session_id(const std::string& api_key, bool simulation);

    NativeTransportOptions opt_;
    const core::IClock& clock_;
    NativeScheduler scheduler_;
    NativeSseClient sse_;
    NativeSessionState state_;

    mutable std::mutex lifecycle_mu_;
    mutable std::mutex err_mu_;  // H3: leaf mutex for last_error_ (never deadlocks lifecycle_mu_ vs sup_thread_!)
    std::mutex session_mu_;      // serializes session.open / session.close (NEVER locked from SSE or callbacks!)
    mutable std::mutex sup_mu_;
    std::condition_variable sup_cv_;
    bool sup_accepting_{false};
    std::thread::id sup_tid_{};
    std::deque<std::function<void()>> sup_tasks_;
    std::deque<LossNotice> loss_queue_;
    std::thread sup_thread_;
    std::unique_ptr<NativeProcess> proc_;  // owned strictly by sup_thread_

    std::atomic<bool> ready_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<int> generation_{0};
    bool ever_opened_{false};
    std::string last_error_;

    mutable std::mutex handlers_mu_;
    std::map<std::string, SidecarRpc::EventHandler> event_handlers_;
    std::map<std::string, std::function<void(int)>> restart_handlers_;
};

}  // namespace gt::broker::native
