// GridTrader route C - 3-lane scheduler for the native Shioaji HTTP transport (see native_scheduler.hpp).
#include "broker/native/native_scheduler.hpp"

#include "broker/native/native_http_client.hpp"

#include <algorithm>
#include <chrono>

namespace gt::broker::native {

NativeScheduler::NativeScheduler(const core::IClock& clock) : clock_(clock) {}

NativeScheduler::~NativeScheduler() { stop(); }

void NativeScheduler::start() {
    if (started_.exchange(true)) return;
    constexpr std::size_t kWorkerCount[3] = {1, 2, 2};
    for (std::size_t i = 0; i < 3; ++i) {
        LaneState& ls = lanes_[i];
        const std::lock_guard<std::mutex> lock(ls.mu);
        ls.stopping = false;
        ls.active_started_mono.assign(kWorkerCount[i], 0);
        ls.workers.clear();
        for (std::size_t w = 0; w < kWorkerCount[i]; ++w) {
            ls.workers.emplace_back([this, i, w]() { worker_loop(i, w); });
        }
    }
}

void NativeScheduler::stop() {
    if (!started_.exchange(false)) return;
    for (std::size_t i = 0; i < 3; ++i) {
        LaneState& ls = lanes_[i];
        std::vector<Item> dropped;
        {
            const std::lock_guard<std::mutex> lock(ls.mu);
            ls.stopping = true;
            while (!ls.q.empty()) {
                dropped.push_back(std::move(const_cast<Item&>(ls.q.top())));
                ls.q.pop();
            }
        }
        ls.cv.notify_all();
        for (auto& item : dropped) {
            item.cancelled->store(true, std::memory_order_release);
            std::uint8_t exp = 0U;
            (void)item.dispatch_state->compare_exchange_strong(exp, 2U, std::memory_order_acq_rel);
            const std::lock_guard<std::mutex> lk(*item.done_mu);
            *item.result = tl::unexpected(make_unsent_error(item.spec.method, -32000, "native scheduler stopping"));
            *item.completed = true;
            item.done_cv->notify_all();
        }
        for (auto& t : ls.workers) {
            if (t.joinable()) t.join();
        }
        ls.workers.clear();
    }
}

void NativeScheduler::worker_loop(std::size_t lane_idx, std::size_t worker_idx) {
    LaneState& ls = lanes_[lane_idx];
    for (;;) {
        Item item;
        {
            std::unique_lock<std::mutex> lock(ls.mu);
            ls.cv.wait(lock, [&]() { return ls.stopping || !ls.q.empty(); });
            if (ls.stopping && ls.q.empty()) return;
            item = std::move(const_cast<Item&>(ls.q.top()));
            ls.q.pop();
            ls.active_started_mono[worker_idx] = clock_.now_mono_ms();
        }

        const std::int64_t now = clock_.now_mono_ms();
        const std::int64_t waited_ms = std::max<std::int64_t>(0, now - item.enqueue_mono_ms);
        const std::int64_t remaining_ms = std::max<std::int64_t>(0, item.deadline_mono_ms - now);

        RpcResult res;
        if (item.cancelled->load(std::memory_order_acquire) ||
            item.dispatch_state->load(std::memory_order_acquire) == 2U) {
            res = tl::unexpected(make_unsent_error(item.spec.method, -32025, "caller timed out before dispatch",
                                                   "QueueExpiredError"));
        } else if (item.spec.kill_abort && item.spec.kill_abort->load(std::memory_order_acquire)) {
            std::uint8_t exp = 0U;
            (void)item.dispatch_state->compare_exchange_strong(exp, 2U, std::memory_order_acq_rel);
            res = tl::unexpected(make_unsent_error(item.spec.method, -32026,
                                                   "全域急停（Kill Switch）已啟動，排隊中的請求已於派送前取消",
                                                   "KillSwitchError"));
        } else if (item.spec.max_queue_ms > 0 && waited_ms > item.spec.max_queue_ms) {
            std::uint8_t exp = 0U;
            (void)item.dispatch_state->compare_exchange_strong(exp, 2U, std::memory_order_acq_rel);
            res = tl::unexpected(make_unsent_error(
                item.spec.method, -32025,
                "native lane queue wait " + std::to_string(waited_ms) + "ms exceeded max_queue_ms=" +
                    std::to_string(item.spec.max_queue_ms),
                "QueueExpiredError"));
        } else if (item.spec.min_remaining_ms > 0 && remaining_ms < item.spec.min_remaining_ms) {
            std::uint8_t exp = 0U;
            (void)item.dispatch_state->compare_exchange_strong(exp, 2U, std::memory_order_acq_rel);
            res = tl::unexpected(make_unsent_error(
                item.spec.method, -32025,
                "native lane remaining budget " + std::to_string(remaining_ms) + "ms below minimum " +
                    std::to_string(item.spec.min_remaining_ms) + "ms",
                "QueueExpiredError"));
        } else {
            try {
                res = item.fn(item.deadline_mono_ms, *item.cancelled, *item.dispatch_state);
            } catch (const std::exception& ex) {
                const bool claimed = item.dispatch_state->load(std::memory_order_acquire) == 1U;
                RpcError e;
                e.code = -32000;
                e.message = ex.what();
                e.method = item.spec.method;
                e.data = FeedJson{{"outcome_unknown", item.spec.is_mutation && claimed}};
                res = tl::unexpected(std::move(e));
            } catch (...) {
                const bool claimed = item.dispatch_state->load(std::memory_order_acquire) == 1U;
                RpcError e;
                e.code = -32000;
                e.message = "unknown exception in native scheduler worker";
                e.method = item.spec.method;
                e.data = FeedJson{{"outcome_unknown", item.spec.is_mutation && claimed}};
                res = tl::unexpected(std::move(e));
            }
        }

        if (!res && item.spec.method == "order.cancel" && !res.error().outcome_unknown() &&
            !res.error().data.contains("cancel_dispatched")) res.error().data["cancel_dispatched"] = false;
        {
            const std::lock_guard<std::mutex> lock(ls.mu);
            ls.active_started_mono[worker_idx] = 0;
        }
        ls.idle_cv.notify_all();
        {
            const std::lock_guard<std::mutex> lk(*item.done_mu);
            item.dispatch_state->store(3U, std::memory_order_release);
            *item.result = std::move(res);
            *item.completed = true;
            item.done_cv->notify_all();
        }
    }
}

RpcResult NativeScheduler::submit(const SchedulerTaskSpec& spec, int caller_timeout_ms, SchedulerTaskFn fn) {
    if (!started_.load()) {
        return tl::unexpected(make_unsent_error(spec.method, -32000, "native scheduler not started"));
    }
    const std::size_t idx = static_cast<std::size_t>(spec.lane);
    LaneState& ls = lanes_[idx];

    const int wait_ms = std::max(caller_timeout_ms > 0 ? caller_timeout_ms : gt::broker::rpc_timeout_ms(spec.method), 1000);
    const std::int64_t now = clock_.now_mono_ms();
    // Single shared absolute deadline bounded by BOTH sdk_budget_ms and caller wait_ms (P1-04).
    const std::int64_t eff_budget =
        spec.sdk_budget_ms > 0 ? std::min<std::int64_t>(spec.sdk_budget_ms, wait_ms) : static_cast<std::int64_t>(wait_ms);

    Item item;
    item.priority = spec.priority;
    item.enqueue_mono_ms = now;
    item.deadline_mono_ms = now + eff_budget;
    item.spec = spec;
    item.fn = std::move(fn);
    item.done_mu = std::make_shared<std::mutex>();
    item.done_cv = std::make_shared<std::condition_variable>();
    item.completed = std::make_shared<bool>(false);
    item.cancelled = std::make_shared<std::atomic<bool>>(false);
    item.dispatch_state = std::make_shared<std::atomic<std::uint8_t>>(0U);
    item.result = std::make_shared<RpcResult>(tl::unexpected(make_unsent_error(spec.method, -32000, "pending")));

    auto done_mu = item.done_mu;
    auto done_cv = item.done_cv;
    auto completed = item.completed;
    auto cancelled = item.cancelled;
    auto dispatch_state = item.dispatch_state;
    auto result = item.result;

    {
        const std::lock_guard<std::mutex> lock(ls.mu);
        if (ls.stopping) return tl::unexpected(make_unsent_error(spec.method, -32000, "native scheduler stopping"));
        item.seq = ++ls.next_seq;
        ls.q.push(std::move(item));
    }
    ls.cv.notify_one();

    std::unique_lock<std::mutex> lk(*done_mu);
    if (!done_cv->wait_for(lk, std::chrono::milliseconds(wait_ms), [&]() { return *completed; })) {
        cancelled->store(true, std::memory_order_release);
        // P1-04: atomic Queued(0) -> TimedOut(2) transition proves unclaimed mutation was NEVER sent!
        std::uint8_t prev = 0U;
        const bool stopped_before_dispatch =
            dispatch_state->compare_exchange_strong(prev, 2U, std::memory_order_acq_rel, std::memory_order_acquire);
        if (stopped_before_dispatch) {
            return tl::unexpected(make_unsent_error(
                spec.method, -32025,
                "native RPC " + spec.method + " timed out in queue before dispatch (" + std::to_string(wait_ms) + "ms)",
                "QueueExpiredError"));
        }
        const bool maybe_sent = spec.is_mutation && (prev == 1U || prev == 3U);
        RpcError e;
        e.code = -32005;
        e.timeout = true;
        e.method = spec.method;
        e.message = "native RPC " + spec.method + " timed out after " + std::to_string(wait_ms) + "ms";
        e.data = FeedJson::object();
        e.data["outcome_unknown"] = maybe_sent;
        if (!maybe_sent && spec.method == "order.cancel") e.data["cancel_dispatched"] = false;
        if (maybe_sent) {
            e.data["exc_type"] = "OrderOutcomeUnknownError";
            e.data["exc_mro"] = FeedJson::array({"OrderOutcomeUnknownError"});
            e.data["retryable"] = false;
        }
        return tl::unexpected(std::move(e));
    }
    return std::move(*result);
}

RpcResult NativeScheduler::submit(const SchedulerTaskSpec& spec, int caller_timeout_ms, std::function<RpcResult(int)> fn) {
    return submit(spec, caller_timeout_ms,
                  [this, f = std::move(fn)](std::int64_t deadline_mono, const std::atomic<bool>&,
                                            std::atomic<std::uint8_t>& dispatch_state) -> RpcResult {
                      std::uint8_t expected = 0U;
                      if (!dispatch_state.compare_exchange_strong(expected, 1U, std::memory_order_acq_rel,
                                                                  std::memory_order_acquire)) {
                          return tl::unexpected(
                              make_unsent_error("rpc", -32025, "caller timed out before dispatch", "QueueExpiredError"));
                      }
                      const int rem = static_cast<int>(std::max<std::int64_t>(500, deadline_mono - clock_.now_mono_ms()));
                      return f(rem);
                  });
}

bool NativeScheduler::wait_lane_idle(NativeLane lane, int timeout_ms) {
    LaneState& ls = lanes_[static_cast<std::size_t>(lane)];
    std::unique_lock<std::mutex> lock(ls.mu);
    const auto is_idle = [&]() {
        for (const std::int64_t started : ls.active_started_mono) {
            if (started > 0) return false;
        }
        return true;
    };
    return ls.idle_cv.wait_for(lock, std::chrono::milliseconds(std::max(timeout_ms, 0)), is_idle);
}

LaneStats NativeScheduler::lane_stats(NativeLane lane) const {
    const LaneState& ls = lanes_[static_cast<std::size_t>(lane)];
    const std::lock_guard<std::mutex> lock(ls.mu);
    LaneStats st;
    st.pending = ls.q.size();
    const std::int64_t now = clock_.now_mono_ms();
    for (const std::int64_t started : ls.active_started_mono) {
        if (started > 0) st.oldest_inflight_ms = std::max(st.oldest_inflight_ms, std::max<std::int64_t>(0, now - started));
    }
    return st;
}

}  // namespace gt::broker::native
