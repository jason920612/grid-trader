// GridTrader route C - 3-lane scheduler for the native Shioaji HTTP transport.
//
// Hardened per audit P1-04:
//   - Propagates a single shared absolute monotonic deadline AND shared atomic cancel flag into the task callback
//     so preflight lookups and HTTP transfers abort immediately when a waiter times out or the session invalidates.
//   - Queue wait time is deducted before dispatch; expired queue waits or insufficient remaining budget (< 500 ms
//     mutations, < 1,000 ms order.sync) abort pre-dispatch with -32025 QUEUE_EXPIRED (outcome_unknown: false).
#pragma once

#include "broker/sidecar_rpc.hpp"
#include "core/clock.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

namespace gt::broker::native {

enum class NativeLane : std::uint8_t {
    Order = 0,
    Query = 1,
    Quote = 2,
};

struct LaneStats {
    std::size_t pending{0};
    std::int64_t oldest_inflight_ms{0};
};

struct SchedulerTaskSpec {
    NativeLane lane{NativeLane::Query};
    int priority{1};             // 0 = high (mutations), 1 = normal
    std::string method;
    bool is_mutation{false};
    int sdk_budget_ms{15'000};
    int max_queue_ms{0};         // 0 = no queue cap
    int min_remaining_ms{0};     // 500 ms mutations, 1000 ms sync
    std::shared_ptr<const std::atomic<bool>> kill_abort{nullptr};  // P1-01: abort queued risk mutations on Kill Switch
};

using SchedulerTaskFn = std::function<RpcResult(std::int64_t deadline_mono_ms, const std::atomic<bool>& cancelled,
                                                std::atomic<std::uint8_t>& dispatch_state)>;

class NativeScheduler {
public:
    explicit NativeScheduler(const core::IClock& clock);
    ~NativeScheduler();
    NativeScheduler(const NativeScheduler&) = delete;
    NativeScheduler& operator=(const NativeScheduler&) = delete;

    void start();
    void stop();

    // Runs `fn(deadline_mono_ms, cancelled, dispatch_state)` on the requested lane.
    RpcResult submit(const SchedulerTaskSpec& spec, int caller_timeout_ms, SchedulerTaskFn fn);

    // Backwards-compatible overload for callers that only need remaining_ms.
    RpcResult submit(const SchedulerTaskSpec& spec, int caller_timeout_ms, std::function<RpcResult(int)> fn);

    // Waits up to timeout_ms for currently active workers on `lane` to finish (P2-04 relogin drain barrier).
    bool wait_lane_idle(NativeLane lane, int timeout_ms);

    [[nodiscard]] LaneStats lane_stats(NativeLane lane) const;

private:
    struct Item {
        int priority{1};
        std::uint64_t seq{0};
        std::int64_t enqueue_mono_ms{0};
        std::int64_t deadline_mono_ms{0};
        SchedulerTaskSpec spec;
        SchedulerTaskFn fn;
        std::shared_ptr<std::mutex> done_mu;
        std::shared_ptr<std::condition_variable> done_cv;
        std::shared_ptr<bool> completed;
        std::shared_ptr<std::atomic<bool>> cancelled;
        std::shared_ptr<std::atomic<std::uint8_t>> dispatch_state;  // 0=Queued, 1=Claimed, 2=TimedOut, 3=Completed
        std::shared_ptr<RpcResult> result;
    };

    struct ItemGreater {
        bool operator()(const Item& a, const Item& b) const noexcept {
            if (a.priority != b.priority) return a.priority > b.priority;
            return a.seq > b.seq;
        }
    };

    struct LaneState {
        mutable std::mutex mu;
        std::condition_variable cv;
        std::condition_variable idle_cv;
        std::priority_queue<Item, std::vector<Item>, ItemGreater> q;
        std::vector<std::thread> workers;
        std::vector<std::int64_t> active_started_mono;
        bool stopping{false};
        std::uint64_t next_seq{0};
    };

    void worker_loop(std::size_t lane_idx, std::size_t worker_idx);

    const core::IClock& clock_;
    LaneState lanes_[3];
    std::atomic<bool> started_{false};
};

}  // namespace gt::broker::native
