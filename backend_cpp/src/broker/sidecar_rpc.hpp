// GridTrader route C - asynchronous NDJSON JSON-RPC 2.0 client of one broker sidecar (protocol.md v1.1).
//
//   transport   Asio on a private `net` thread: Unix socket (Linux) / 127.0.0.1 TCP (Windows).
//   line size   16 MiB by default; sys.hello's `max_line_bytes` (the sidecar's own cap, both directions) is adopted,
//               clamped to [64 KiB, 32 MiB] (M3 P1-2).  An over-long incoming line never drops the connection (that
//               would restart the sidecar and log in again, forever): it is discarded up to its newline, counted
//               (oversize_lines) and the call whose id it carried fails at once.  An over-long request is refused
//               before it is written (provably not sent).
//   calls       every call has its OWN deadline (rpc_timeout_ms: order.place / order.cancel / stock.reserve 10 s,
//               order.sync 20 s, session.open 60 s, sys.ping 3 s, others 15 s).  A timed-out call completes with
//               RpcError{timeout}; its late response is counted and dropped.  The blocking call() additionally waits
//               at most deadline + 5 s for the completion (never an unbounded wait).  NOTHING is ever retried here:
//               for a mutation, timeout / transport loss / data.outcome_unknown != false all mean OUTCOME UNKNOWN
//               (RpcError::outcome_unknown()) - the broker maps that to OrderOutcome::Unknown and reconciles.
//   events      evt.tick / evt.bidask / evt.order / evt.trades / evt.session / evt.halt / evt.log are queued from the
//               reader and delivered on a separate dispatcher thread (the reader never blocks on a handler); quote
//               events are dropped (counted) beyond 50,000 queued, order / trade / session events never.
//   numbers     replies are parsed with feeds::parse_feed_json: a JSON float can never become a binary double.
#pragma once

#include "broker/sidecar_process.hpp"
#include "market/feeds/feed_json_parse.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <tl/expected.hpp>

namespace gt::broker {

using feeds::FeedJson;

inline constexpr int kPlaceSdkTimeoutMs = 15'000;   // TW/US place_order & stock.reserve SDK reply wait (handles 08:30 TW open rush)
inline constexpr int kPlaceMaxQueueMs = 2'500;      // sidecar order-lane queue cap before fail-closed pre-send abort
inline constexpr int kRpcPlaceTimeoutMs = 20'000;   // strictly > kPlaceSdkTimeoutMs (15s) + kPlaceMaxQueueMs (2.5s) and < kMutationTimeoutMs (25s)
inline constexpr int kRpcCancelTimeoutMs = 25'000;  // V-P1-14: strictly > sidecar order.cancel total budget (22s)
inline constexpr int kRpcSyncTimeoutMs = 20'000;
inline constexpr int kRpcLoginTimeoutMs = 60'000;
inline constexpr int kRpcPingTimeoutMs = 3'000;
inline constexpr int kRpcCompletionGraceMs = 5'000;
inline constexpr std::size_t kRpcDefaultMaxLineBytes = std::size_t{16} << 20U;
inline constexpr std::size_t kRpcMinMaxLineBytes = std::size_t{64} << 10U;
inline constexpr std::size_t kRpcMaxMaxLineBytes = std::size_t{32} << 20U;
int rpc_timeout_ms(std::string_view method) noexcept;
bool is_mutation_method(std::string_view method) noexcept;
// sys.hello `max_line_bytes` -> the line cap this client uses (default when absent / not a positive integer).
std::size_t negotiate_max_line_bytes(const FeedJson& hello) noexcept;
// The integer `"id":N` near the start of a reply line (an over-long line's call is failed at once), if any.
std::optional<std::int64_t> reply_id_of_prefix(std::string_view head) noexcept;

struct RpcError {
    int code{0};
    std::string message;
    FeedJson data;
    bool timeout{false};    // no reply within the call's deadline
    bool transport{false};  // connection lost / not connected
    std::string method;
    // Mutation semantics: true unless the sidecar proved the request never reached the SDK / exchange.
    [[nodiscard]] bool outcome_unknown() const;
    [[nodiscard]] std::string exc_type() const;
};

using RpcResult = tl::expected<FeedJson, RpcError>;

class SidecarRpc {
public:
    using EventHandler = std::function<void(const std::string& method, const FeedJson& params)>;
    using DisconnectHandler = std::function<void(const std::string& reason)>;

    SidecarRpc();
    ~SidecarRpc();
    SidecarRpc(const SidecarRpc&) = delete;
    SidecarRpc& operator=(const SidecarRpc&) = delete;

    // Connects and performs sys.hello with the one-time token; returns the hello result.
    tl::expected<FeedJson, std::string> connect(const SidecarEndpoint& endpoint, const std::string& client_name,
                                                int timeout_ms = 10'000);
    RpcResult call(const std::string& method, FeedJson params, int timeout_ms = 0);  // 0 -> rpc_timeout_ms(method)
    // P1-01: re-checks kill_abort on caller thread AND on the net thread immediately before queueing on socket.
    RpcResult call_guarded(const std::string& method, FeedJson params, int timeout_ms,
                           std::shared_ptr<const std::atomic<bool>> kill_abort);
    void call_async(const std::string& method, FeedJson params, int timeout_ms, std::function<void(RpcResult)> done,
                    std::shared_ptr<const std::atomic<bool>> kill_abort = {});
    void set_event_handler(EventHandler handler);
    void set_disconnect_handler(DisconnectHandler handler);
    void close();
    [[nodiscard]] bool connected() const noexcept;
    [[nodiscard]] std::size_t max_line_bytes() const noexcept;

    struct Stats {
        std::uint64_t requests{0};
        std::uint64_t responses{0};
        std::uint64_t late_responses{0};
        std::uint64_t timeouts{0};
        std::uint64_t events{0};
        std::uint64_t events_dropped{0};
        std::uint64_t oversize_lines{0};
    };
    [[nodiscard]] Stats stats() const;

    struct Impl;

private:
    std::shared_ptr<Impl> impl_;
};

}  // namespace gt::broker
