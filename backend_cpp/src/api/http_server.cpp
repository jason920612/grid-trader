// GridTrader route C - Asio + llhttp HTTP/1.1 and WebSocket server (see http_server.hpp).
#include "api/http_server.hpp"

#include "api/ws.hpp"
#include "core/text.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <optional>
#include <stdexcept>
#include <thread>
#include <unordered_set>

#include <asio.hpp>
#include <llhttp.h>

namespace gt::api {
using asio::ip::tcp;

class Connection;

struct HttpServer::Impl {
    ServerConfig cfg;
    ServerHandlers handlers;
    asio::io_context ioc{1};
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> guard;
    tcp::acceptor acceptor{ioc};
    asio::steady_timer accept_timer{ioc};
    std::unique_ptr<asio::thread_pool> workers;
    std::unique_ptr<asio::thread_pool> priority_workers;  // M4-Fix-2 P1-18: reserved emergency lane
    std::thread net;
    std::atomic<std::uint16_t> port{0};
    bool bound{false};  // bind() / start() / stop() run on the owner's thread
    std::atomic<bool> started{false};
    std::atomic<bool> stopping{false};
    std::atomic<std::size_t> ws_sessions{0};
    std::atomic<std::size_t> live{0};
    std::atomic<std::size_t> pending_jobs{0};
    std::atomic<std::size_t> priority_jobs{0};
    std::atomic<std::uint64_t> priority_dispatched{0};
    std::atomic<std::uint64_t> refused{0}, request_timeouts{0}, write_timeouts{0}, queue_full{0}, net_exceptions{0},
        accept_errors{0}, ws_overflows{0};
    std::unordered_set<std::shared_ptr<Connection>> conns;  // touched on the net thread only
    void accept_next();
    void on_accept_error(const std::error_code& ec);
    void report(std::string_view event, std::string_view detail) noexcept {
        if (!handlers.on_error) return;
        try {
            handlers.on_error(event, detail);
        } catch (...) {  // a diagnostics sink must never take the net thread down
        }
    }
    // A worker slot (P1-1): false when max_pending_jobs requests are already queued / running.
    bool try_reserve_job() noexcept {
        std::size_t cur = pending_jobs.load();
        while (cur < cfg.max_pending_jobs) {
            if (pending_jobs.compare_exchange_weak(cur, cur + 1)) return true;
        }
        queue_full.fetch_add(1);
        return false;
    }
    // M4-Fix-2 P1-18: a slot on the reserved lane for a request the priority predicate selects.
    bool try_reserve_priority(const HttpRequest& req) noexcept {
        if (!priority_workers || (!handlers.priority_req && !handlers.priority)) return false;
        try {
            if (handlers.priority_req ? !handlers.priority_req(req) : !handlers.priority(req.method, req.path)) return false;
        } catch (...) {
            return false;
        }
        std::size_t cur = priority_jobs.load();
        while (cur < cfg.max_priority_jobs) {
            if (priority_jobs.compare_exchange_weak(cur, cur + 1)) {
                priority_dispatched.fetch_add(1);
                return true;
            }
        }
        return false;  // budget exhausted: the regular lane (or its 503) takes it
    }
};

namespace {

bool contains_token(std::string_view header_value, std::string_view token) {
    const std::string v = core::text::ascii_lower(header_value);
    std::size_t start = 0;
    while (start <= v.size()) {
        const std::size_t comma = v.find(',', start);
        const std::string_view part = core::text::py_strip(
            std::string_view(v).substr(start, comma == std::string::npos ? std::string::npos : comma - start));
        if (part == token) return true;
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return false;
}

}  // namespace

// ================================================================================================= Connection
class Connection : public std::enable_shared_from_this<Connection> {
public:
    Connection(HttpServer::Impl& s, tcp::socket sock)
        : s_(s), sock_(std::move(sock)), timer_(s.ioc), req_timer_(s.ioc), write_timer_(s.ioc) {
        llhttp_settings_init(&settings_);
        settings_.on_message_begin = &Connection::on_message_begin;
        settings_.on_url = &Connection::on_url;
        settings_.on_header_field = &Connection::on_header_field;
        settings_.on_header_value = &Connection::on_header_value;
        settings_.on_headers_complete = &Connection::on_headers_complete;
        settings_.on_body = &Connection::on_body;
        settings_.on_message_complete = &Connection::on_message_complete;
        llhttp_init(&parser_, HTTP_REQUEST, &settings_);
        parser_.data = this;
        std::error_code ec;
        const auto ep = sock_.remote_endpoint(ec);
        if (!ec) {
            auto addr = ep.address();
            if (addr.is_v6() && addr.to_v6().is_v4_mapped()) addr = asio::ip::make_address_v4(asio::ip::v4_mapped, addr.to_v6());
            peer_ = addr.to_string();
        }
    }

    void start() {
        s_.live.fetch_add(1);
        read_more();
    }

    void close_now() {
        if (closed_) return;
        closed_ = true;
        cancel_idle();
        cancel_request_deadline();
        ++write_gen_;
        write_timer_.cancel();
        if (!writing_) {
            outq_.clear();
        } else if (outq_.size() > 1) {
            outq_.erase(outq_.begin() + 1, outq_.end());
        }
        for (auto& o : outq_) o.after = {};
        std::error_code ec;
        sock_.shutdown(tcp::socket::shutdown_both, ec);
        sock_.close(ec);
        if (ws_) s_.ws_sessions.fetch_sub(1);
        s_.live.fetch_sub(1);
        s_.conns.erase(shared_from_this());
    }

    void send_ws_text(const std::string& text) {
        if (!ws_ || closing_ || closed_) return;
        enqueue_ws(ws::encode_frame(ws::Opcode::Text, text));
    }

    void go_away() {
        if (ws_) close_ws(ws::kCloseGoingAway);
        else if (!busy_) close_now();
    }
    void close_ws_with(std::uint16_t code) { if (ws_) close_ws(code); }

    [[nodiscard]] bool is_ws() const noexcept { return ws_; }

private:
    // ------------------------------------------------------------------------------------------ llhttp hooks
    static Connection& self(llhttp_t* p) { return *static_cast<Connection*>(p->data); }
    static int fail(llhttp_t* p, int status, const char* why) {
        self(p).err_status_ = status;
        llhttp_set_error_reason(p, why);
        return HPE_USER;
    }
    static int on_message_begin(llhttp_t* p) {
        Connection& c = self(p);
        c.arm_request_deadline();  // P1-1: the whole request must arrive within request_timeout_ms (no-op if armed)
        c.target_.clear(); c.field_.clear(); c.value_.clear(); c.headers_.clear(); c.body_.clear();
        c.header_bytes_ = 0; c.header_count_ = 0;
        c.last_was_value_ = false; c.headers_done_ = false; c.head_ = false;
        return 0;
    }
    static int on_url(llhttp_t* p, const char* at, std::size_t n) {
        Connection& c = self(p);
        c.target_.append(at, n);
        return c.target_.size() > c.s_.cfg.max_target_bytes ? fail(p, 414, "target too long") : 0;
    }
    static int on_header_field(llhttp_t* p, const char* at, std::size_t n) {
        Connection& c = self(p);
        if (c.headers_done_) return 0;  // D07-P2: ignore chunked trailers so they can never mutate request headers
        if (c.last_was_value_) {
            c.headers_.push_back({core::text::ascii_lower(c.field_), std::move(c.value_)});
            c.field_.clear(); c.value_.clear(); c.last_was_value_ = false;
        }
        if (c.field_.empty()) {
            if (++c.header_count_ > c.s_.cfg.max_header_count) return fail(p, 431, "too many headers");
            c.header_bytes_ += 4;  // ": " + "\r\n" wire overhead
        }
        c.field_.append(at, n);
        c.header_bytes_ += n;
        return c.header_bytes_ > c.s_.cfg.max_header_bytes ? fail(p, 431, "headers too large") : 0;
    }
    static int on_header_value(llhttp_t* p, const char* at, std::size_t n) {
        Connection& c = self(p);
        if (c.headers_done_) return 0;
        c.value_.append(at, n);
        c.last_was_value_ = true;
        c.header_bytes_ += n;
        return c.header_bytes_ > c.s_.cfg.max_header_bytes ? fail(p, 431, "headers too large") : 0;
    }
    static int on_headers_complete(llhttp_t* p) {
        Connection& c = self(p);
        if (!c.field_.empty()) {
            c.headers_.push_back({core::text::ascii_lower(c.field_), std::move(c.value_)});
            c.field_.clear(); c.value_.clear(); c.last_was_value_ = false;
        }
        c.headers_done_ = true;
        bool has_cl = false, has_te = false;
        for (const auto& h : c.headers_) {
            has_cl = has_cl || h.name == "content-length";
            has_te = has_te || h.name == "transfer-encoding";
        }
        if ((has_cl && has_te) || has_duplicate_security_header(c.headers_)) {  // smuggling / duplicate security header guard
            c.err_status_ = 400;
            return -1;
        }
        if (p->content_length > c.s_.cfg.max_body_bytes && has_cl) {
            c.err_status_ = 413;
            return -1;
        }
        return 0;
    }
    static int on_body(llhttp_t* p, const char* at, std::size_t n) {
        Connection& c = self(p);
        if (c.body_.size() + n > c.s_.cfg.max_body_bytes) return fail(p, 413, "body too large");
        c.body_.append(at, n);
        return 0;
    }
    static int on_message_complete(llhttp_t* p) {
        Connection& c = self(p);
        c.keep_alive_ = llhttp_should_keep_alive(p) != 0;
        return llhttp_get_upgrade(p) != 0 ? 0 : HPE_PAUSED;
    }

    // ------------------------------------------------------------------------------------------- timers
    // Every timer carries a generation: a completion that was already queued when the timer was re-armed or
    // cancelled is ignored (never closes a connection that just made progress).
    void arm_timer(int ms) {
        const std::uint64_t gen = ++idle_gen_;
        timer_.expires_after(std::chrono::milliseconds(ms));
        timer_.async_wait([self = shared_from_this(), gen](const std::error_code& ec) {
            if (!ec && gen == self->idle_gen_) self->close_now();
        });
    }
    void cancel_idle() {
        ++idle_gen_;
        timer_.cancel();
    }
    // Idempotent while armed: a deadline started by the FIRST byte of an idle connection is never extended by
    // on_message_begin (llhttp skips leading CRLFs without a callback - a "\r\n" trickle cannot dodge it, P2-1).
    void arm_request_deadline() {
        if (s_.cfg.request_timeout_ms <= 0 || closed_ || req_armed_) return;
        req_armed_ = true;
        const std::uint64_t gen = ++req_gen_;
        req_timer_.expires_after(std::chrono::milliseconds(s_.cfg.request_timeout_ms));
        req_timer_.async_wait([self = shared_from_this(), gen](const std::error_code& ec) {
            if (ec || gen != self->req_gen_ || self->closed_) return;
            self->s_.request_timeouts.fetch_add(1);
            self->close_now();
        });
    }
    void cancel_request_deadline() {
        ++req_gen_;
        req_armed_ = false;
        req_timer_.cancel();
    }

    // ------------------------------------------------------------------------------------------- reading

    void read_more() {
        if (closed_) return;
        arm_timer(ws_ ? s_.cfg.ws_idle_timeout_ms : s_.cfg.idle_timeout_ms);
        sock_.async_read_some(asio::buffer(buf_), [self = shared_from_this()](const std::error_code& ec, std::size_t n) {
            if (ec) {
                self->close_now();
                return;
            }
            if (self->ws_) {
                self->on_ws_bytes(std::string_view(self->buf_.data(), n));
            } else {
                if (n > 0) self->arm_request_deadline();  // P2-1: the first byte starts the whole-request clock
                self->feed(std::string(self->buf_.data(), n));
            }
        });
    }

    void feed(const std::string& data) {
        if (closed_) return;
        const llhttp_errno_t e = llhttp_execute(&parser_, data.data(), data.size());
        if (e == HPE_OK) {
            read_more();
            return;
        }
        if (e == HPE_PAUSED || e == HPE_PAUSED_UPGRADE) {
            const char* pos = llhttp_get_error_pos(&parser_);
            const std::size_t used = pos == nullptr ? data.size() : static_cast<std::size_t>(pos - data.data());
            pending_ = data.substr(used);
            if (e == HPE_PAUSED) dispatch();
            else handle_upgrade();
            return;
        }
        const int status = err_status_ != 0 ? err_status_ : 400;
        HttpResponse r = HttpResponse::detail(status, std::string(reason_phrase(status)));
        keep_alive_ = false;
        respond(r);
    }

    HttpRequest make_request() {
        HttpRequest r;
        r.method = llhttp_method_name(static_cast<llhttp_method_t>(llhttp_get_method(&parser_)));
        r.target = std::move(target_);
        const auto q = r.target.find('?');
        r.path = percent_decode(std::string_view(r.target).substr(0, q), false);
        if (q != std::string::npos) r.query = r.target.substr(q + 1);
        r.headers = std::move(headers_);
        r.body = std::move(body_);
        // D07-P1-1: never retain oversized per-connection heap capacity across keep-alive requests
        target_.clear();
        headers_.clear();
        body_.clear();
        if (field_.capacity() > 4096) std::string().swap(field_);
        if (value_.capacity() > 4096) std::string().swap(value_);
        r.peer_ip = peer_;
        r.keep_alive = keep_alive_;
        return r;
    }

    static HttpResponse busy_response() {
        auto r = HttpResponse::json(503, {{"detail", "伺服器忙碌中，請稍後再試"}, {"definitely_unsent", true}});
        r.set("retry-after", "1");
        return r;
    }

    void dispatch() {
        cancel_idle();
        cancel_request_deadline();
        busy_ = true;
        HttpRequest req = make_request();
        head_ = req.method == "HEAD";
        if (s_.try_reserve_priority(req)) {  // M4-Fix-2 P1-18: the emergency kill never waits behind the pool
            run_job(*s_.priority_workers, s_.priority_jobs, std::move(req));
            return;
        }
        if (!s_.try_reserve_job()) {  // P1-1: bounded worker queue -> 503 right away (never queue unboundedly)
            respond(busy_response());
            return;
        }
        run_job(*s_.workers, s_.pending_jobs, std::move(req));
    }
    // `slots` is the reserved budget counter of `pool`; it outlives every job (HttpServer::stop joins both pools).
    void run_job(asio::thread_pool& pool, std::atomic<std::size_t>& slots, HttpRequest req) {
        asio::post(pool, [self = shared_from_this(), &slots, req = std::move(req)]() {
            HttpResponse resp;
            try {
                resp = self->s_.handlers.http(req);
            } catch (...) {
                resp = HttpResponse::detail(500, "Internal Server Error");
            }
            slots.fetch_sub(1);
            asio::post(self->s_.ioc, [self, resp = std::move(resp)]() mutable { self->respond(resp); });
        });
    }

    void respond(const HttpResponse& r) {
        if (closed_) return;
        const bool keep = keep_alive_ && !s_.stopping.load() && err_status_ == 0;
        std::string out = "HTTP/1.1 " + std::to_string(r.status) + " " + std::string(reason_phrase(r.status)) + "\r\n";
        for (const auto& h : r.headers) {
            const std::string n = core::text::ascii_lower(h.name);
            if (n == "content-length" || n == "connection" || n == "transfer-encoding") continue;
            if (h.value.find_first_of("\r\n") != std::string::npos) continue;  // never allow header injection
            out += h.name + ": " + h.value + "\r\n";
        }
        // P2-28 (RFC 9110 9.3.2 / 8.6): a HEAD answer carries the content-length of the GET body but no body
        out += "content-length: " + std::to_string(r.body.size()) + "\r\n";
        out += keep ? "connection: keep-alive\r\n\r\n" : "connection: close\r\n\r\n";
        if (!head_) out += r.body;
        enqueue(std::move(out), [keep](Connection& c) {
            c.busy_ = false;
            if (!keep) {
                if (c.err_status_ != 0) c.linger_close();  // rejected mid-request: let the client read it
                else c.close_now();
                return;
            }
            llhttp_resume(&c.parser_);
            const std::string rest = std::move(c.pending_);
            c.pending_.clear();
            if (rest.empty()) c.read_more();
            else c.feed(rest);
        });
    }

    // Lingering close after an error response (413 / 400 / 431 while the client is still sending): closing with
    // unread input would make the kernel send RST and the client would never see the response.  Half-close our
    // side, then discard input for at most 1 s / 8 MiB before closing.
    void linger_close() {
        if (closed_) return;
        std::error_code ec;
        sock_.shutdown(tcp::socket::shutdown_send, ec);
        arm_timer(1000);
        drain();
    }
    void drain() {
        sock_.async_read_some(asio::buffer(buf_), [self = shared_from_this()](const std::error_code& ec, std::size_t n) {
            if (ec || self->closed_) {
                self->close_now();
                return;
            }
            self->drained_ += n;
            if (self->drained_ > 8U * 1024U * 1024U) self->close_now();
            else self->drain();
        });
    }

    // ------------------------------------------------------------------------------------------- websocket
    void handle_upgrade() {
        HttpRequest req = make_request();
        const auto upgrade = req.header("upgrade").value_or("");
        const auto connection = req.header("connection").value_or("");
        const auto key = req.header("sec-websocket-key").value_or("");
        keep_alive_ = false;
        head_ = req.method == "HEAD";
        if (req.path != s_.cfg.ws_path) {
            respond(HttpResponse::detail(404, "Not Found"));
            return;
        }
        if (req.method != "GET" || !contains_token(upgrade, "websocket") || !contains_token(connection, "upgrade") ||
            core::text::py_strip(req.header("sec-websocket-version").value_or("")) != "13" || !ws::valid_client_key(key)) {
            HttpResponse r = HttpResponse::detail(400, "Bad WebSocket upgrade request");
            r.set("sec-websocket-version", "13");
            respond(r);
            return;
        }
        cancel_idle();
        cancel_request_deadline();
        if (!s_.try_reserve_job()) {  // P1-1: bounded worker queue
            respond(busy_response());
            return;
        }
        busy_ = true;
        asio::post(*s_.workers, [self = shared_from_this(), req = std::move(req), key]() {
            WsDecision d;
            try {
                d = self->s_.handlers.ws_open(req);
            } catch (...) {
                d = WsDecision{false, ws::kCloseTryAgain};
            }
            self->s_.pending_jobs.fetch_sub(1);
            asio::post(self->s_.ioc, [self, d, key]() { self->finish_upgrade(d, key); });
        });
    }

    void finish_upgrade(WsDecision d, const std::string& key) {
        if (closed_) return;
        busy_ = false;
        std::string out = "HTTP/1.1 101 Switching Protocols\r\nupgrade: websocket\r\nconnection: Upgrade\r\n"
                          "sec-websocket-accept: " + ws::accept_key(key) + "\r\n\r\n";
        ws_ = true;
        s_.ws_sessions.fetch_add(1);
        if (!d.accept || s_.stopping.load()) {
            closing_ = true;
            out += ws::encode_close(d.accept ? ws::kCloseGoingAway : d.close_code);
            enqueue(std::move(out), [](Connection& c) { c.close_now(); });
            return;
        }
        enqueue(std::move(out), {});
        const std::string rest = std::move(pending_);
        pending_.clear();
        if (!rest.empty()) on_ws_bytes(rest, false);
        if (!closed_ && !closing_) read_more();
    }

    void close_ws(std::uint16_t code) {
        if (closing_ || closed_) return;
        closing_ = true;
        enqueue(ws::encode_close(code), [](Connection& c) { c.close_now(); });
    }

    void on_ws_bytes(std::string_view bytes, bool continue_reading = true) {
        frames_.feed(bytes);
        while (!closing_ && !closed_) {
            auto m = frames_.next();
            if (!m) break;
            switch (m->op) {
                case ws::Opcode::Text:
                    if (s_.handlers.ws_text) {
                        std::optional<std::string> reply;
                        try {
                            reply = s_.handlers.ws_text(m->payload);
                        } catch (...) {  // P2-5: a throwing handler never escapes onto the net thread
                            close_ws(ws::kCloseTryAgain);
                            break;
                        }
                        if (reply) enqueue_ws(ws::encode_frame(ws::Opcode::Text, *reply));
                    }
                    break;
                case ws::Opcode::Binary:
                    close_ws(ws::kCloseUnsupported);
                    break;
                case ws::Opcode::Ping:
                    enqueue_ws(ws::encode_frame(ws::Opcode::Pong, m->payload));  // P2-1: capped like broadcasts
                    break;
                case ws::Opcode::Pong:
                    break;
                case ws::Opcode::Close: {
                    const std::uint16_t code = ws::close_code_of(m->payload);
                    close_ws(code == 1005 ? ws::kCloseNormal : code);
                    break;
                }
                case ws::Opcode::Continuation:
                    close_ws(ws::kCloseProtocol);
                    break;
            }
        }
        if (const auto err = frames_.error(); err && !closing_) close_ws(*err);
        if (continue_reading && !closing_ && !closed_) read_more();
    }

    // ------------------------------------------------------------------------------------------- writing
    struct Out {
        std::string data;
        std::function<void(Connection&)> after;
    };
    void enqueue(std::string data, std::function<void(Connection&)> after) {
        if (closed_) return;
        outq_.push_back(Out{std::move(data), std::move(after)});
        if (!writing_) write_next();
    }
    // P2-1: every outbound WebSocket data / pong frame goes through ONE per-connection cap; a client that does not
    // read is closed (1008) instead of growing the queue without bound.  The close frame itself bypasses the cap.
    void enqueue_ws(std::string frame) {
        if (closing_ || closed_) return;
        if (outq_.size() >= s_.cfg.max_ws_queue) {
            s_.ws_overflows.fetch_add(1);
            close_ws(ws::kClosePolicy);
            return;
        }
        enqueue(std::move(frame), {});
    }
    void write_next() {
        if (outq_.empty() || closed_) {
            writing_ = false;
            return;
        }
        writing_ = true;
        const std::uint64_t gen = ++write_gen_;
        if (s_.cfg.write_timeout_ms > 0) {  // P1-1: a peer that stops reading cannot pin the socket forever
            write_timer_.expires_after(std::chrono::milliseconds(s_.cfg.write_timeout_ms));
            write_timer_.async_wait([self = shared_from_this(), gen](const std::error_code& ec) {
                if (ec || gen != self->write_gen_ || self->closed_) return;
                self->s_.write_timeouts.fetch_add(1);
                self->close_now();
            });
        }
        asio::async_write(sock_, asio::buffer(outq_.front().data),
                          [self = shared_from_this()](const std::error_code& ec, std::size_t) {
                              ++self->write_gen_;  // this write's deadline no longer applies
                              self->write_timer_.cancel();
                              if (ec || self->closed_) {
                                  self->writing_ = false;
                                  self->outq_.clear();
                                  self->close_now();
                                  return;
                              }
                              auto after = std::move(self->outq_.front().after);
                              self->outq_.pop_front();
                              self->writing_ = false;
                              if (after) after(*self);
                              if (!self->writing_ && !self->outq_.empty()) self->write_next();
                          });
    }

    HttpServer::Impl& s_;
    tcp::socket sock_;
    asio::steady_timer timer_;        // idle
    asio::steady_timer req_timer_;    // whole-request deadline (P1-1)
    asio::steady_timer write_timer_;  // per-write deadline (P1-1)
    std::uint64_t idle_gen_{0};
    std::uint64_t req_gen_{0};
    bool req_armed_{false};           // a request deadline is running (armed by the first byte, M3 P2-1)
    std::uint64_t write_gen_{0};
    llhttp_settings_t settings_{};
    llhttp_t parser_{};
    std::array<char, 16 * 1024> buf_{};
    std::string peer_;
    std::string target_, field_, value_, body_, pending_;
    std::vector<Header> headers_;
    std::size_t header_bytes_{0};
    std::size_t header_count_{0};
    std::size_t drained_{0};
    bool last_was_value_{false}, headers_done_{false};
    bool keep_alive_{true}, head_{false};  // head_ = HEAD request (P2-28)
    int err_status_{0};
    bool busy_{false}, ws_{false}, closing_{false}, closed_{false}, writing_{false};
    std::deque<Out> outq_;
    ws::FrameParser frames_;
};

// ================================================================================================= HttpServer
void HttpServer::Impl::accept_next() {
    acceptor.async_accept([this](const std::error_code& ec, tcp::socket sock) {
        if (!acceptor.is_open() || stopping.load() || ec == asio::error::operation_aborted) return;
        if (ec) {
            on_accept_error(ec);
            return;
        }
        if (conns.size() >= cfg.max_connections) {  // P1-1: refuse beyond the cap (best-effort 503, then close)
            refused.fetch_add(1);
            static constexpr std::string_view k503 =
                "HTTP/1.1 503 Service Unavailable\r\ncontent-length: 0\r\nretry-after: 1\r\nconnection: close\r\n\r\n";
            std::error_code ignore;
            sock.non_blocking(true, ignore);
            (void)sock.send(asio::buffer(k503.data(), k503.size()), 0, ignore);
            sock.shutdown(tcp::socket::shutdown_both, ignore);
            sock.close(ignore);
        } else {
            auto c = std::make_shared<Connection>(*this, std::move(sock));
            conns.insert(c);
            c->start();
        }
        accept_next();
    });
}

// P1-1: a peer that reset before accept() is retried at once; everything else (EMFILE / ENFILE / ENOBUFS / ENOMEM /
// unexpected) backs off accept_backoff_ms so the net thread never spins on a failing accept().
void HttpServer::Impl::on_accept_error(const std::error_code& ec) {
    accept_errors.fetch_add(1);
    if (ec == asio::error::connection_aborted) {
        accept_next();
        return;
    }
    report("accept_error", ec.message());
    accept_timer.expires_after(std::chrono::milliseconds(cfg.accept_backoff_ms < 1 ? 1 : cfg.accept_backoff_ms));
    accept_timer.async_wait([this](const std::error_code& wait_ec) {
        if (wait_ec || !acceptor.is_open() || stopping.load()) return;
        accept_next();
    });
}

HttpServer::HttpServer(ServerConfig config, ServerHandlers handlers) : impl_(std::make_unique<Impl>()) {
    impl_->cfg = std::move(config);
    impl_->handlers = std::move(handlers);
}

HttpServer::~HttpServer() { stop(); }

void HttpServer::bind() {
    Impl& s = *impl_;
    if (s.bound) return;
    try {
        const auto addr = asio::ip::make_address(s.cfg.host);
        const tcp::endpoint ep(addr, s.cfg.port);
        s.acceptor.open(ep.protocol());
#if !defined(_WIN32)
        s.acceptor.set_option(tcp::acceptor::reuse_address(true));
#endif
        s.acceptor.bind(ep);
        s.acceptor.listen(asio::socket_base::max_listen_connections);
        s.port.store(s.acceptor.local_endpoint().port());
    } catch (...) {
        std::error_code ec;
        s.acceptor.close(ec);  // a failed bind leaves no half-open socket behind
        throw;
    }
    s.bound = true;
}

void HttpServer::set_handlers(ServerHandlers handlers) {  // M5-Fix P1-F: nothing reads them before start()
    if (impl_->started.load()) throw std::logic_error("HttpServer::set_handlers after start()");
    impl_->handlers = std::move(handlers);
}

void HttpServer::start() {
    Impl& s = *impl_;
    if (s.started.load()) return;
    bind();
    s.workers = std::make_unique<asio::thread_pool>(static_cast<std::size_t>(s.cfg.worker_threads < 1 ? 1 : s.cfg.worker_threads));
    if ((s.handlers.priority || s.handlers.priority_req) && s.cfg.priority_threads > 0 && s.cfg.max_priority_jobs > 0) {
        s.priority_workers = std::make_unique<asio::thread_pool>(static_cast<std::size_t>(s.cfg.priority_threads));
    }
    s.guard.emplace(asio::make_work_guard(s.ioc));
    s.accept_next();
    s.net = std::thread([&s]() {
        // P2-5: an exception escaping a handler must never std::terminate the process: log it and keep serving
        // (io_context::run may be re-entered after a handler threw; a stop() makes run() return normally).
        for (;;) {
            try {
                s.ioc.run();
                return;
            } catch (const std::exception& e) {
                s.net_exceptions.fetch_add(1);
                s.report("net_thread_exception", e.what());
            } catch (...) {
                s.net_exceptions.fetch_add(1);
                s.report("net_thread_exception", "non-standard exception");
            }
        }
    });
    s.started.store(true);
}

void HttpServer::stop() {
    if (!impl_) return;
    if (!impl_->started.load()) {  // bound but never served (e.g. the engine start failed): release the port
        if (impl_->bound) {
            std::error_code ec;
            impl_->acceptor.close(ec);
            impl_->bound = false;
        }
        return;
    }
    if (impl_->stopping.exchange(true)) return;
    Impl& s = *impl_;
    asio::post(s.ioc, [&s]() {
        std::error_code ec;
        s.acceptor.close(ec);
        s.accept_timer.cancel();
    });
    s.workers->join();  // in-flight handlers finish and post their responses
    if (s.priority_workers) s.priority_workers->join();
    asio::post(s.ioc, [&s]() {
        const auto snapshot = s.conns;
        for (const auto& c : snapshot) c->go_away();
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (s.live.load() > 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    asio::post(s.ioc, [&s]() {
        const auto snapshot = s.conns;
        for (const auto& c : snapshot) c->close_now();
        s.guard.reset();
    });
    if (s.net.joinable()) s.net.join();
    s.conns.clear();
}

std::uint16_t HttpServer::port() const noexcept { return impl_->port.load(); }

void HttpServer::broadcast_text(std::string text) {
    Impl& s = *impl_;
    if (!s.started.load() || s.stopping.load()) return;
    asio::post(s.ioc, [&s, text = std::move(text)]() {
        const auto snapshot = s.conns;
        for (const auto& c : snapshot) { if (c->is_ws()) c->send_ws_text(text); }
    });
}

void HttpServer::close_all_ws(std::uint16_t code) {
    Impl& s = *impl_;
    if (!s.started.load() || s.stopping.load()) return;
    asio::post(s.ioc, [&s, code]() {
        const auto snapshot = s.conns;
        for (const auto& c : snapshot) c->close_ws_with(code);
    });
}

std::size_t HttpServer::ws_session_count() const noexcept { return impl_->ws_sessions.load(); }

void HttpServer::run_on_net_thread(std::function<void()> fn) {
    Impl& s = *impl_;
    if (!s.started.load() || s.stopping.load() || !fn) return;
    asio::post(s.ioc, std::move(fn));
}

ServerStats HttpServer::stats() const noexcept {
    const Impl& s = *impl_;
    ServerStats out;
    out.refused_connections = s.refused.load();
    out.request_timeouts = s.request_timeouts.load();
    out.write_timeouts = s.write_timeouts.load();
    out.queue_full_503 = s.queue_full.load();
    out.net_exceptions = s.net_exceptions.load();
    out.accept_errors = s.accept_errors.load();
    out.ws_queue_overflows = s.ws_overflows.load();
    out.open_connections = s.live.load();
    out.pending_jobs = s.pending_jobs.load();
    out.priority_jobs = s.priority_jobs.load();
    out.priority_dispatched = s.priority_dispatched.load();
    return out;
}

}  // namespace gt::api
