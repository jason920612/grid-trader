// GridTrader route C - transport abstraction between ShioajiBrokerBase and the underlying Shioaji bridge.
//
//   Python   SidecarSupervisor -> broker_sidecar/sidecar.py (NDJSON JSON-RPC 2.0 over UDS/TCP; default)
//   Http     NativeShioajiTransport -> official zero-Python standalone Rust `shioaji 1.8.1 server` (HTTP + SSE / UDS)
//
// Both transports expose the exact same session/RPC/event/restart contract so ShioajiBrokerBase, ShioajiTWBroker,
// ShioajiUSBroker, SessionPool, and every engine/ledger safeguard remain shared with zero business-logic duplication.
#pragma once

#include "broker/sidecar_process.hpp"
#include "broker/sidecar_rpc.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <tl/expected.hpp>

namespace gt::broker {

enum class ShioajiTransportKind : std::uint8_t {
    Python = 0,
    Http = 1,
};

[[nodiscard]] inline std::string_view to_string(ShioajiTransportKind kind) noexcept {
    switch (kind) {
        case ShioajiTransportKind::Python: return "python";
        case ShioajiTransportKind::Http: return "http";
    }
    return "python";
}

[[nodiscard]] inline std::optional<ShioajiTransportKind> parse_shioaji_transport(std::string_view raw) noexcept {
    if (raw == "python") return ShioajiTransportKind::Python;
    if (raw == "http") return ShioajiTransportKind::Http;
    return std::nullopt;
}

class IShioajiTransport {
public:
    virtual ~IShioajiTransport() = default;

    virtual tl::expected<FeedJson, std::string> start() = 0;
    virtual void stop() = 0;
    virtual RpcResult call(const std::string& method, FeedJson params, int timeout_ms = 0) = 0;
    // P1-01: pre-dispatch kill-latch aware call for new risk mutations (order.place / stock.reserve).
    virtual RpcResult call_guarded(const std::string& method, FeedJson params, int timeout_ms,
                                   std::shared_ptr<const std::atomic<bool>> /*kill_abort*/) {
        return call(method, std::move(params), timeout_ms);
    }
    // P1-01 + M01: immediately propagates account Kill Switch state out-of-band with monotonic sequence (never blocks cancels).
    virtual void set_kill_gate(const std::string& /*account_kind*/, bool /*active*/, std::uint64_t /*seq*/ = 0) noexcept {}
    // R9-14: coalesced, rate-limited request from broker when its local US halt replay buffer overflows.
    virtual void request_halt_resync(const std::string& /*session_id*/) noexcept {}

    virtual void add_event_handler(const std::string& key, SidecarRpc::EventHandler handler) = 0;
    virtual void add_restart_handler(const std::string& key, std::function<void(int generation)> handler) = 0;
    virtual void remove_handlers(const std::string& key) = 0;

    [[nodiscard]] virtual bool ready() const = 0;
    [[nodiscard]] virtual int generation() const = 0;
    [[nodiscard]] virtual SidecarTier tier() const noexcept = 0;
    [[nodiscard]] virtual ShioajiTransportKind kind() const noexcept = 0;
    [[nodiscard]] virtual std::string last_error() const = 0;
};

}  // namespace gt::broker
