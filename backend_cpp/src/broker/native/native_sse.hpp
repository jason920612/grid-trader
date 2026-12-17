// GridTrader route C - incremental SSE client & v1.8.1 event normalizers for GET /api/v1/stream/data.
//
// Hardened per audit P0-02, P0-10, P1-05, P1-09, P1-11, P1-17:
//   - Validates FINAL HTTP 200 header block: exact text/event-stream MIME type + single matching X-Shioaji-Instance
//     BEFORE announcing live mode or processing any SSE frames.
//   - on_instance_changed is strictly non-blocking (enqueues async teardown on supervisor thread; NEVER self-joins!).
//   - Activity timer and backoff reset ONLY on valid parsed events/heartbeats (never on raw/malformed traffic).
//   - Exact field-specific US microsecond timestamp validation; fail-closed halt parsing on missing status fields.
#pragma once

#include "broker/native/native_http_client.hpp"
#include "broker/native/native_report_identity.hpp"
#include "core/clock.hpp"
#include "core/crypto.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace gt::broker::native {

struct NormalizedSseEvent {
    std::string method;  // evt.tick | evt.bidask | evt.halt | evt.order | evt.trades
    FeedJson params;
    bool is_heartbeat{false};
    bool dropped_duplicate{false};
    bool untrackable{false};
    bool gap_opened{false};
    bool is_halt{false};
    bool halt_malformed{false};  // H10: invalid scope/code/exchange/seq/status fails coverage closed without advancing seq
    std::optional<std::int64_t> halt_seq;
};

[[nodiscard]] std::string format_tw_datetime_iso(std::string_view date, std::string_view time_str);
// Strict checked UTC epoch microseconds (US SSE tick/bidask contract) -> explicit "+00:00" ISO.
[[nodiscard]] std::string format_us_micros_iso_utc(std::int64_t epoch_us);

[[nodiscard]] std::optional<NormalizedSseEvent> normalize_sse_event(const std::string& session_id,
                                                                    std::string_view event_name,
                                                                    const FeedJson& payload, std::int64_t recv_ns,
                                                                    NativeReportIdentity& report_id,
                                                                    std::int64_t now_mono_ms);

struct ReportWatermark {
    std::uint64_t sse_gen{0};
    std::uint64_t watermark{0};
};

struct NativeSseCallbacks {
    std::function<void(const NormalizedSseEvent&)> on_event;
    std::function<void(bool is_reconnect)> on_connected;
    std::function<void(const std::string& reason, bool stale_timeout)> on_disconnected;
    // Must be non-blocking (never call sse.stop() or lock session_mu_ synchronously!).
    std::function<void(const std::string& new_instance_id)> on_instance_changed;
    std::function<void()> on_frame_overflow;
};

class NativeSseClient {
public:
    static constexpr int kDefaultStaleMs = 75'000;
    static constexpr std::size_t kMaxFrameBytes = std::size_t{4} << 20U;

    NativeSseClient(const core::IClock& clock, int stale_ms = kDefaultStaleMs);
    ~NativeSseClient();
    NativeSseClient(const NativeSseClient&) = delete;
    NativeSseClient& operator=(const NativeSseClient&) = delete;

    void start(int daemon_gen, NativeEndpoint endpoint, std::string session_id, std::string expected_instance_id,
               NativeSseCallbacks callbacks);
    void request_stop_for_gen(int daemon_gen);  // 0 = any generation; non-blocking & safe from any thread
    void request_stop() { request_stop_for_gen(0); }
    void stop();  // serialized under lifecycle_mu_; joins worker thread (never call from SSE thread)

    [[nodiscard]] bool live() const noexcept { return live_.load(std::memory_order_acquire); }
    [[nodiscard]] std::int64_t last_activity_mono_ms() const noexcept {
        return last_activity_mono_.load(std::memory_order_acquire);
    }
    // P2-03: monotonic counter incremented ONLY on validated parsed SSE event / heartbeat frames (never on HTTP 200 open).
    [[nodiscard]] std::uint64_t valid_frame_count() const noexcept {
        return valid_frame_count_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::vector<std::string> poll_expired_gaps(std::int64_t now_mono_ms);
    [[nodiscard]] ReportWatermark report_gap_watermark() const;
    [[nodiscard]] bool report_continuity_degraded() const;
    void mark_continuity_degraded();
    void acknowledge_report_recovery(ReportWatermark acked_watermark);

private:
    struct RunToken {
        int daemon_gen{0};
        std::uint64_t sse_gen{0};
        NativeEndpoint endpoint;
        std::string session_id;
        std::string expected_instance_id;
        NativeSseCallbacks cbs;
        std::atomic<bool> stop{false};
        std::mutex wake_mu;
        void* multi_handle{nullptr};

        ~RunToken() { core::crypto::secure_zero(endpoint.auth_header); }
    };

    void run_loop(std::shared_ptr<RunToken> tok);
    bool process_frame(const RunToken& tok, std::string_view event_name, std::string_view data_str);
    static void sleep_interruptible(const RunToken& tok, int ms);

    const core::IClock& clock_;
    int stale_ms_{kDefaultStaleMs};

    mutable std::mutex lifecycle_mu_;
    mutable std::mutex token_mu_;
    std::shared_ptr<RunToken> current_token_;
    std::uint64_t next_sse_gen_{0};

    mutable std::mutex id_mu_;
    std::uint64_t active_sse_gen_{0};
    NativeReportIdentity report_id_;

    std::atomic<bool> live_{false};
    std::atomic<std::int64_t> last_activity_mono_{0};
    std::atomic<std::uint64_t> valid_frame_count_{0};
    std::thread thread_;
};

}  // namespace gt::broker::native
