// GridTrader route C - HTTP/1.1 + WebSocket server on standalone Asio with llhttp parsing.
//
//   threads    ONE `net` thread runs the io_context (accept, parse, write, WS framing); request handlers run on a
//              small worker pool so a slow handler (PBKDF2, SQLite) never stalls the event loop.
//   parsing    llhttp, strict mode: requests may arrive in any fragmentation; keep-alive with one request in flight
//              per connection (pipelined bytes are buffered and parsed after the response); a request carrying BOTH
//              Content-Length and Transfer-Encoding is refused (400, request smuggling); body > 2 MiB -> 413;
//              headers > 64 KiB -> 431; target > 8 KiB -> 414; idle connections are closed after 60 s.
//   limits     (M2 red-team P1-1) at most max_connections (128) concurrent sockets - extra ones get a best-effort
//              503 and are closed; accept() failing with EMFILE / ENFILE / ENOBUFS backs off accept_backoff_ms
//              (100 ms) instead of spinning the net thread; a whole request (first byte -> complete message) must
//              arrive within request_timeout_ms (30 s: a Slowloris trickle cannot hold a socket forever); every
//              write must finish within write_timeout_ms (30 s); at most max_pending_jobs (64) requests may be
//              queued / running on the worker pool - beyond that the request is answered 503 immediately.
//   robust     (P2-5) the net thread runs the io_context under a top-level try/catch (logged via on_error, then
//              resumed): a throwing handler can never std::terminate the server.  (P2-1) every outbound
//              WebSocket frame - broadcasts, pongs, ws_text replies - shares one per-connection queue cap
//              (max_ws_queue): a client that does not read is closed with 1008 instead of growing memory.
//   websocket  GET <ws_path> with a valid RFC 6455 upgrade -> ws_open decides (accept, or a close code that is sent
//              right after the 101 so the client sees 4401 / 4403 / 1013); accepted sessions receive broadcasts.
//   priority   (M4-Fix-2 P1-18) requests the `priority` predicate selects (the emergency kill routes) run on a
//              reserved lane - priority_threads dedicated threads + their own max_priority_jobs budget - so a
//              saturated regular pool / queue (slow reads, 503 back-pressure) can never starve an emergency kill.
//              The SAME http handler runs there (auth / CSRF still enforced); only the executor differs.  A full
//              priority budget falls back to the regular lane.
//   HEAD       (P2-28) the body is omitted while content-length keeps the length a GET would have produced.
//   lifecycle  bind() binds + listens without accepting (a port conflict throws before the caller starts any
//              engine work; connections wait in the backlog); start() binds if needed, then serves.  M5-Fix P1-F:
//              set_handlers() (before start()) lets an owner bind first and build its router afterwards.
//   shutdown   stop(): stop accepting, let in-flight handlers finish, send 1001 to WebSocket clients, close all.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace gt::api {

struct Header {
    std::string name;  // requests: lower-case; responses: as written
    std::string value;
};

struct HttpRequest {
    std::string method;
    std::string target;  // raw request-target
    std::string path;    // percent-decoded path
    std::string query;   // raw query string (no '?')
    std::vector<Header> headers;
    std::string body;
    std::string peer_ip;
    bool keep_alive{true};
    [[nodiscard]] std::optional<std::string> header(std::string_view lower_name) const;
    [[nodiscard]] bool has_header(std::string_view lower_name) const;
    [[nodiscard]] std::optional<std::string> query_param(std::string_view name) const;
};

struct HttpResponse {
    int status{200};
    std::vector<Header> headers;
    std::string body;
    void set(std::string name, std::string value);
    [[nodiscard]] std::optional<std::string> get(std::string_view name) const;  // case-insensitive
    static HttpResponse json(int status, const nlohmann::ordered_json& body);
    static HttpResponse detail(int status, std::string_view message);  // FastAPI {"detail": "..."}
};

struct WsDecision {
    bool accept{false};
    std::uint16_t close_code{1008};
};

struct ServerHandlers {
    std::function<HttpResponse(const HttpRequest&)> http;
    std::function<WsDecision(const HttpRequest&)> ws_open;
    // A text message from a WebSocket client -> optional reply (e.g. "ping" -> {"type":"pong"}).
    std::function<std::optional<std::string>(std::string_view)> ws_text;
    // Optional diagnostics sink (net-thread exceptions, accept failures).  Called on the net thread; exceptions
    // thrown by it are swallowed.
    std::function<void(std::string_view event, std::string_view detail)> on_error;
    // M4-Fix-2 P1-18: true for (method, decoded path) pairs served on the reserved priority lane.  Called on the
    // net thread; must be cheap and must not block (an exception counts as "not priority").
    std::function<bool(std::string_view method, std::string_view path)> priority;
    // V-P1-20: optional full-request priority predicate (supersedes `priority` when set; must be cheap & non-blocking).
    std::function<bool(const HttpRequest&)> priority_req;
};

struct ServerConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 8001;  // 0 = random free port (tests)
    std::size_t max_body_bytes = 2 * 1024 * 1024;
    std::size_t max_header_bytes = 64 * 1024;
    std::size_t max_header_count = 64;   // D07-P1-1: prevent header-count heap amplification
    std::size_t max_target_bytes = 8 * 1024;
    int idle_timeout_ms = 60'000;
    int ws_idle_timeout_ms = 120'000;
    int worker_threads = 4;
    std::string ws_path = "/ws";
    std::size_t max_connections = 128;   // P1-1
    int request_timeout_ms = 30'000;     // P1-1: first byte -> complete request
    int write_timeout_ms = 30'000;       // P1-1: per write
    std::size_t max_pending_jobs = 64;   // P1-1: queued + running worker jobs
    int accept_backoff_ms = 100;         // P1-1: EMFILE / ENFILE back-off
    std::size_t max_ws_queue = 1024;     // P2-1: outbound frames per WebSocket connection
    int priority_threads = 2;            // M4-Fix-2 P1-18: reserved lane (only when handlers.priority is set)
    std::size_t max_priority_jobs = 16;  // M4-Fix-2 P1-18: queued + running priority jobs
};

struct ServerStats {
    std::uint64_t refused_connections{0};  // over max_connections
    std::uint64_t request_timeouts{0};
    std::uint64_t write_timeouts{0};
    std::uint64_t queue_full_503{0};
    std::uint64_t net_exceptions{0};
    std::uint64_t accept_errors{0};
    std::uint64_t ws_queue_overflows{0};
    std::size_t open_connections{0};
    std::size_t pending_jobs{0};
    std::size_t priority_jobs{0};          // M4-Fix-2 P1-18: queued + running on the reserved lane
    std::uint64_t priority_dispatched{0};  // requests served on the reserved lane
};

std::string_view reason_phrase(int status) noexcept;
std::string percent_decode(std::string_view s, bool plus_is_space);
bool has_duplicate_security_header(const std::vector<Header>& headers) noexcept;

class HttpServer {
public:
    HttpServer(ServerConfig config, ServerHandlers handlers);
    ~HttpServer();
    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    void bind();   // binds and listens only (throws std::system_error on failure); idempotent
    void set_handlers(ServerHandlers handlers);  // M5-Fix P1-F: before start() only (std::logic_error afterwards)
    void start();  // bind() if needed, then spawns the net + worker threads and starts accepting
    void stop();   // graceful, idempotent
    [[nodiscard]] std::uint16_t port() const noexcept;
    void broadcast_text(std::string text);  // thread-safe: queued to every accepted WebSocket session
    void close_all_ws(std::uint16_t code);  // thread-safe: closes every accepted WebSocket session with `code`
    [[nodiscard]] std::size_t ws_session_count() const noexcept;
    [[nodiscard]] ServerStats stats() const noexcept;
    // Runs fn on the net thread (diagnostics / fault-injection tests).  An exception thrown by fn is caught by the
    // net thread's top-level guard (counted in stats().net_exceptions, reported via on_error).
    void run_on_net_thread(std::function<void()> fn);

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace gt::api
