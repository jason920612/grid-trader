// GridTrader route C - NDJSON JSON-RPC 2.0 sidecar client (see sidecar_rpc.hpp).
#include "broker/sidecar_rpc.hpp"

#include "core/text.hpp"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <thread>

#include <asio.hpp>

namespace gt::broker {

#if defined(_WIN32)
using RpcSocket = asio::ip::tcp::socket;
#else
using RpcSocket = asio::local::stream_protocol::socket;
#endif

namespace {
constexpr std::size_t kMaxQueuedQuotes = 50'000;
constexpr std::size_t kIdScanBytes = 256;

bool droppable(std::string_view method) { return method == "evt.tick" || method == "evt.bidask" || method == "evt.log"; }

// M5-Fix P2-10: an OS error text (Windows: the ANSI code page, e.g. CP950) as valid UTF-8 - it ends up in RpcError
// messages, i.e. order notes / events / broker status, which are serialized as strict JSON.
std::string os_text(const std::error_code& ec) { return core::text::sanitize_utf8(ec.message()); }
}  // namespace

std::size_t negotiate_max_line_bytes(const FeedJson& hello) noexcept {
    if (!hello.is_object()) return kRpcDefaultMaxLineBytes;
    const auto it = hello.find("max_line_bytes");
    if (it == hello.end() || !it->is_number_integer()) return kRpcDefaultMaxLineBytes;
    const std::int64_t v = it->get<std::int64_t>();
    if (v <= 0) return kRpcDefaultMaxLineBytes;
    const auto u = static_cast<std::uint64_t>(v);
    if (u < kRpcMinMaxLineBytes) return kRpcMinMaxLineBytes;
    if (u > kRpcMaxMaxLineBytes) return kRpcMaxMaxLineBytes;
    return static_cast<std::size_t>(u);
}

std::optional<std::int64_t> reply_id_of_prefix(std::string_view head) noexcept {
    head = head.substr(0, kIdScanBytes);
    const std::size_t k = head.find("\"id\":");
    if (k == std::string_view::npos) return std::nullopt;
    std::size_t i = k + 5;
    while (i < head.size() && head[i] == ' ') ++i;
    std::int64_t v = 0;
    std::size_t digits = 0;
    for (; i < head.size() && head[i] >= '0' && head[i] <= '9' && digits < 18; ++i, ++digits) v = v * 10 + (head[i] - '0');
    if (digits == 0 || digits >= 18) return std::nullopt;
    if (i < head.size() && head[i] != ',' && head[i] != '}' && head[i] != ' ') return std::nullopt;
    return v;
}

int rpc_timeout_ms(std::string_view method) noexcept {
    if (method == "order.cancel") return kRpcCancelTimeoutMs;  // V-P1-14
    if (method == "order.place" || method == "stock.reserve") return kRpcPlaceTimeoutMs;
    if (method == "order.sync") return kRpcSyncTimeoutMs;
    if (method == "session.open") return kRpcLoginTimeoutMs;
    if (method == "sys.ping") return kRpcPingTimeoutMs;
    return 15'000;
}

bool is_mutation_method(std::string_view method) noexcept {
    return method == "order.place" || method == "order.cancel" || method == "stock.reserve";
}

namespace {
FeedJson unsent_data(std::string_view method) {
    FeedJson data{{"outcome_unknown", false}};
    if (method == "order.cancel") data["cancel_dispatched"] = false;
    return data;
}

// Both the timer and the waiting caller can win the abort. State 2 always proves
// that the writer never claimed the frame. A claimed write (1) remains uncertain.
bool abort_before_write(const std::shared_ptr<std::atomic<int>>& state) {
    int queued = 0;
    return state && (state->compare_exchange_strong(queued, 2, std::memory_order_acq_rel) || queued == 2);
}
}  // namespace

bool RpcError::outcome_unknown() const {
    // V-P1-6 / V-P1-3: explicit pre-send proofs (e.g. !rpc / !open before socket write, or sidecar QUEUE_EXPIRED
    // before SDK call) carry data["outcome_unknown"] = false; honor explicit boolean first, then fail closed.
    if (data.is_object()) {
        const auto it = data.find("outcome_unknown");
        if (it != data.end() && it->is_boolean()) return it->get<bool>();
    }
    if (timeout || transport) return true;  // written to socket or timed out: the request may have reached the exchange
    return true;  // never assume "not sent" without explicit proof
}

std::string RpcError::exc_type() const {
    if (data.is_object() && data.contains("exc_type") && data["exc_type"].is_string()) return data["exc_type"].get<std::string>();
    return {};
}

struct SidecarRpc::Impl : std::enable_shared_from_this<SidecarRpc::Impl> {
    asio::io_context ioc{1};
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> guard;
    RpcSocket sock{ioc};
    std::thread net;
    std::string rbuf;
    // R7-19: atomic state (0 = queued, 1 = socket-write claimed, 2 = timed out / aborted) prevents late post-timeout writes!
    struct QueuedWrite {
        std::int64_t id{0};
        std::string line;
        std::shared_ptr<const std::atomic<bool>> kill_abort;
        std::chrono::steady_clock::time_point deadline;
        std::shared_ptr<std::atomic<int>> send_state;
    };
    std::deque<std::string> urgent_wq;  // P1-01: sys.kill_gate jumps ahead of normal queued frames
    std::deque<QueuedWrite> wq;
    std::string active_write;
    bool writing{false};
    struct Pending {
        std::string method;
        std::function<void(RpcResult)> done;
        std::unique_ptr<asio::steady_timer> timer;
        std::shared_ptr<std::atomic<int>> send_state;
    };
    std::map<std::int64_t, Pending> pending;  // net thread only
    std::int64_t next_id{1};
    bool discarding{false};                   // net thread only: dropping the tail of an over-long line
    std::atomic<std::size_t> max_line{kRpcDefaultMaxLineBytes};
    std::atomic<bool> open{false};
    // D05-P1-1: state_mu serializes connect/call_async/close transitions & asio::post against guard.reset();
    // close_mu serializes concurrent close() joins without ever blocking call_async() on join().
    std::mutex state_mu;
    bool started{false};
    bool closing{false};
    std::mutex close_mu;
    std::mutex qm;
    std::condition_variable qcv;
    std::deque<std::function<void()>> q;
    std::size_t queued_quotes{0};
    bool qstop{false};
    std::thread dispatcher;
    std::mutex hm;
    EventHandler on_event;
    DisconnectHandler on_disc;
    std::atomic<std::uint64_t> n_req{0}, n_resp{0}, n_late{0}, n_timeout{0}, n_evt{0}, n_drop{0}, n_oversize{0};

    void fail_one(std::int64_t id, int code, const std::string& why) {
        const auto it = pending.find(id);
        if (it == pending.end()) return;
        Pending p = std::move(it->second);
        pending.erase(it);
        if (p.timer) p.timer->cancel();
        RpcError e;
        e.code = code;
        e.message = p.method + ": " + why;
        e.method = p.method;
        if (p.done) p.done(tl::unexpected(e));
    }

    void enqueue(std::function<void()> fn, bool quote) {
        {
            const std::lock_guard<std::mutex> lock(qm);
            if (qstop) return;
            if (quote) {
                if (queued_quotes >= kMaxQueuedQuotes) {
                    n_drop.fetch_add(1);
                    return;
                }
                ++queued_quotes;
                q.emplace_back([this, f = std::move(fn)]() {
                    {
                        const std::lock_guard<std::mutex> l(qm);
                        --queued_quotes;
                    }
                    f();
                });
            } else {
                q.push_back(std::move(fn));
            }
        }
        qcv.notify_one();
    }

    void dispatch_loop() {
        for (;;) {
            std::function<void()> fn;
            {
                std::unique_lock<std::mutex> lock(qm);
                qcv.wait(lock, [this] { return qstop || !q.empty(); });
                if (q.empty()) return;
                fn = std::move(q.front());
                q.pop_front();
            }
            try {
                fn();
            } catch (...) {  // a handler bug never kills the dispatcher
            }
        }
    }

    void fail_all(const std::string& why) {
        auto moved = std::move(pending);
        pending.clear();
        for (auto& [id, p] : moved) {
            if (p.timer) p.timer->cancel();
            RpcError e;
            e.transport = true;
            e.message = why;
            e.method = p.method;
            if (abort_before_write(p.send_state)) e.data = unsent_data(p.method);
            if (p.done) p.done(tl::unexpected(e));
        }
    }

    void on_closed(const std::string& why) {
        if (!open.exchange(false)) return;
        std::error_code ec;
        sock.close(ec);
        if (!writing) {
            urgent_wq.clear();
            wq.clear();
        }
        fail_all(why);
        DisconnectHandler h;
        {
            const std::lock_guard<std::mutex> lock(hm);
            h = on_disc;
        }
        if (h) enqueue([h, why]() { h(why); }, false);
    }

    void handle_line(const std::string& line) {
        FeedJson msg;
        try {
            msg = feeds::parse_feed_json(line, 64);
        } catch (const feeds::FeedParseError&) {
            return;
        }
        if (!msg.is_object()) return;
        if (msg.contains("method") && msg["method"].is_string() && !msg.contains("id")) {
            n_evt.fetch_add(1);
            const std::string method = msg["method"].get<std::string>();
            FeedJson params = msg.contains("params") ? msg["params"] : FeedJson::object();
            EventHandler h;
            {
                const std::lock_guard<std::mutex> lock(hm);
                h = on_event;
            }
            if (h) enqueue([h, method, p = std::move(params)]() { h(method, p); }, droppable(method));
            return;
        }
        if (!msg.contains("id") || !msg["id"].is_number_integer()) return;
        const auto it = pending.find(msg["id"].get<std::int64_t>());
        if (it == pending.end()) {
            n_late.fetch_add(1);  // its call already timed out: dropped, never re-applied
            return;
        }
        Pending p = std::move(it->second);
        pending.erase(it);
        if (p.timer) p.timer->cancel();
        n_resp.fetch_add(1);
        // R9-19 + R10-18: enforce strict JSON-RPC 2.0 mutual exclusion (even error:null + result!) AND well-formed
        // error objects (valid non-zero int code + string message) before ever trusting outcome_unknown=false!
        const bool has_err_key = msg.contains("error");
        const bool has_res_key = msg.contains("result");
        if (has_err_key && has_res_key) {
            RpcError e;
            e.code = -32603;
            e.method = p.method;
            e.message = "malformed JSON-RPC response containing both error and result";
            e.data = FeedJson{{"outcome_unknown", true}};
            if (p.done) p.done(tl::unexpected(e));
            return;
        }
        if (has_err_key) {
            RpcError e;
            e.method = p.method;
            const FeedJson& err = msg["error"];
            bool valid_err = err.is_object() && err.contains("code") && err["code"].is_number_integer() &&
                             err.contains("message") && err["message"].is_string();
            int code_int = 0;
            if (valid_err) {
                const FeedJson& cv = err["code"];
                // R11-19: validate unsigned integers BEFORE signed conversion so UINT64_MAX never wraps to -1!
                if (cv.is_number_unsigned()) {
                    const auto u = cv.get<std::uint64_t>();
                    if (u == 0 || u > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) valid_err = false;
                    else code_int = static_cast<int>(u);
                } else {
                    const auto s = cv.get<std::int64_t>();
                    if (s == 0 || s < std::numeric_limits<int>::min() || s > std::numeric_limits<int>::max()) valid_err = false;
                    else code_int = static_cast<int>(s);
                }
                if (err.contains("data") && !err["data"].is_null() && !err["data"].is_object()) valid_err = false;
            }
            if (valid_err) {
                e.code = code_int;
                e.message = err["message"].get<std::string>();
                e.data = err.contains("data") && err["data"].is_object() ? err["data"] : FeedJson();
                if (p.method == "order.cancel" && !e.outcome_unknown() && !e.data.contains("cancel_dispatched"))
                    e.data["cancel_dispatched"] = false;
            } else {
                e.code = -32603;
                e.message = "malformed JSON-RPC error object: " + err.dump();
                e.data = FeedJson{{"outcome_unknown", true}};
            }
            if (p.done) p.done(tl::unexpected(e));
            return;
        }
        if (!has_res_key) {
            RpcError e;
            e.code = -32603;
            e.method = p.method;
            e.message = "malformed JSON-RPC response missing result";
            e.data = FeedJson{{"outcome_unknown", true}};
            if (p.done) p.done(tl::unexpected(e));
            return;
        }
        if (p.done) p.done(msg["result"]);
    }

    void read_next() {
        asio::async_read_until(sock, asio::dynamic_buffer(rbuf, max_line.load()), '\n',
                               [self = shared_from_this()](const std::error_code& ec, std::size_t n) {
                                   if (ec == asio::error::not_found && self->open.load()) {
                                       self->on_oversize();  // buffer full without a newline: skip, never drop
                                       return;
                                   }
                                   if (ec) {
                                       self->on_closed("sidecar connection lost: " + os_text(ec));
                                       return;
                                   }
                                   std::string line = self->rbuf.substr(0, n - 1);
                                   self->rbuf.erase(0, n);
                                   if (self->discarding) {
                                       self->discarding = false;  // the tail of an over-long line
                                   } else {
                                       // R8-17: guarantee read_next() ALWAYS re-arms even if frame decoding throws!
                                       try {
                                           self->handle_line(line);
                                       } catch (...) {
                                       }
                                   }
                                   self->read_next();
                               });
    }

    void on_oversize() {
        if (!discarding) {
            n_oversize.fetch_add(1);
            if (const auto id = reply_id_of_prefix(rbuf)) {
                fail_one(*id, -32603, "reply exceeds max_line_bytes (" + std::to_string(max_line.load()) +
                                          "); dropped without closing the connection");
            }
        }
        discarding = true;
        rbuf.clear();
        read_next();
    }

    void write_next() {
        if ((urgent_wq.empty() && wq.empty()) || writing || !open.load()) return;
        std::vector<std::function<void()>> deferred_fails;
        if (!urgent_wq.empty()) {
            active_write = std::move(urgent_wq.front());
            urgent_wq.pop_front();
        } else {
            // H03 + R7-19 + R8-16: sample steady_clock::now() per item immediately before CAS and run failure callbacks
            // outside queue selection so slow callbacks NEVER make deadline checks stale!
            bool found = false;
            while (!wq.empty()) {
                QueuedWrite item = std::move(wq.front());
                wq.pop_front();
                const auto pit = pending.find(item.id);
                if (pit == pending.end()) continue;  // timer already timed it out: never write dead frame!
                if (item.kill_abort && item.kill_abort->load(std::memory_order_acquire)) {
                    if (item.send_state) item.send_state->store(2, std::memory_order_release);
                    Pending p = std::move(pit->second);
                    pending.erase(pit);
                    if (p.timer) p.timer->cancel();
                    if (p.done) deferred_fails.push_back([done = std::move(p.done), m = p.method]() {
                        done(tl::unexpected(make_kill_aborted(m)));
                    });
                    continue;
                }
                int expected = 0;
                const bool expired = (std::chrono::steady_clock::now() >= item.deadline);
                const bool claimed =
                    !expired && (!item.send_state || item.send_state->compare_exchange_strong(expected, 1, std::memory_order_acq_rel));
                if (!claimed) {
                    const bool unsent = abort_before_write(item.send_state);
                    Pending p = std::move(pit->second);
                    pending.erase(pit);
                    if (p.timer) p.timer->cancel();
                    n_timeout.fetch_add(1);
                    RpcError e;
                    e.timeout = true;
                    e.method = p.method;
                    e.message = p.method + " timed out before socket write (not sent)";
                    if (unsent) e.data = unsent_data(p.method);
                    if (p.done) deferred_fails.push_back([done = std::move(p.done), err = std::move(e)]() mutable {
                        done(tl::unexpected(std::move(err)));
                    });
                    continue;
                }
                active_write = std::move(item.line);
                found = true;
                break;
            }
            if (!found) {
                for (auto& fn : deferred_fails) fn();
                return;
            }
        }
        writing = true;
        asio::async_write(sock, asio::buffer(active_write), [self = shared_from_this()](const std::error_code& ec, std::size_t) {
            self->writing = false;
            self->active_write.clear();
            if (ec || !self->open.load()) {
                self->urgent_wq.clear();
                self->wq.clear();
                self->on_closed(ec ? ("sidecar write failed: " + os_text(ec)) : "sidecar closed");
                return;
            }
            self->write_next();
        });
        for (auto& fn : deferred_fails) fn();
    }

    static RpcError make_kill_aborted(const std::string& method) {
        RpcError e;
        e.code = -32026;
        e.method = method;
        e.message = "全域急停（Kill Switch）已啟動，已於送出前攔截";
        e.data = FeedJson{{"outcome_unknown", false},
                          {"exc_type", "KillSwitchError"},
                          {"exc_mro", FeedJson::array({"KillSwitchError"})},
                          {"retryable", false}};
        if (method == "order.cancel") e.data["cancel_dispatched"] = false;
        return e;
    }

    void start_call(std::string method, FeedJson params, std::chrono::steady_clock::time_point deadline,
                    std::function<void(RpcResult)> done, std::shared_ptr<const std::atomic<bool>> kill_abort = {},
                    std::shared_ptr<std::atomic<int>> send_state = {}) {
        if (kill_abort && kill_abort->load(std::memory_order_acquire)) {
            if (send_state) send_state->store(2, std::memory_order_release);
            if (done) done(tl::unexpected(make_kill_aborted(method)));
            return;
        }
        if (method != "sys.kill_gate" &&
            (std::chrono::steady_clock::now() >= deadline ||
             (send_state && send_state->load(std::memory_order_acquire) != 0))) {
            int exp = 0;
            if (send_state) send_state->compare_exchange_strong(exp, 2, std::memory_order_acq_rel);
            n_timeout.fetch_add(1);
            RpcError e;
            e.timeout = true;
            e.method = method;
            e.message = method + " timed out before I/O dispatch (not sent)";
            e.data = unsent_data(method);
            if (done) done(tl::unexpected(std::move(e)));
            return;
        }
        if (!open.load()) {
            RpcError e;
            e.transport = true;
            e.message = "sidecar not connected";
            e.data = unsent_data(method);
            e.method = method;
            if (done) done(tl::unexpected(e));
            return;
        }
        const std::int64_t id = next_id++;
        FeedJson req = FeedJson::object();
        req["jsonrpc"] = "2.0";
        req["id"] = id;
        req["method"] = method;
        req["params"] = params.is_null() ? FeedJson::object() : std::move(params);
        std::string line = req.dump(-1, ' ', true, nlohmann::json::error_handler_t::replace) + "\n";
        if (line.size() > max_line.load()) {  // the sidecar would refuse (and drop) it: never written at all
            RpcError e;
            e.code = -32600;
            e.message = method + " request exceeds max_line_bytes (not sent)";
            e.data = unsent_data(method);
            e.method = method;
            if (done) done(tl::unexpected(e));
            return;
        }
        Pending p;
        p.method = method;
        if (method != "sys.kill_gate") p.send_state = send_state;
        p.done = std::move(done);
        p.timer = std::make_unique<asio::steady_timer>(ioc);
        p.timer->expires_at(deadline);
        p.timer->async_wait([self = shared_from_this(), id, ss = send_state](const std::error_code& ec) {
            if (ec) return;
            const auto it = self->pending.find(id);
            if (it == self->pending.end()) return;
            const bool aborted_unsent = abort_before_write(ss);
            Pending timed_out = std::move(it->second);
            self->pending.erase(it);
            self->n_timeout.fetch_add(1);
            RpcError e;
            e.timeout = true;
            if (aborted_unsent) {
                e.message = timed_out.method + " timed out before socket write (not sent)";
                e.data = unsent_data(timed_out.method);
            } else {
                e.message = timed_out.method +
                            (is_mutation_method(timed_out.method)
                                 ? " timed out (no reply; outcome unknown for a mutation - never re-sent)"
                                 : " timed out (no reply)");
            }
            e.method = timed_out.method;
            if (timed_out.done) timed_out.done(tl::unexpected(e));
        });
        pending.emplace(id, std::move(p));
        if (method == "sys.kill_gate") {
            urgent_wq.push_back(std::move(line));
        } else {
            wq.push_back(QueuedWrite{id, std::move(line), std::move(kill_abort), deadline, std::move(send_state)});
        }
        n_req.fetch_add(1);
        write_next();
    }
};

SidecarRpc::SidecarRpc() : impl_(std::make_shared<Impl>()) {}

SidecarRpc::~SidecarRpc() { close(); }

tl::expected<FeedJson, std::string> SidecarRpc::connect(const SidecarEndpoint& ep, const std::string& client_name,
                                                        int timeout_ms) {
    Impl& s = *impl_;
    {
        const std::lock_guard<std::mutex> lock(s.state_mu);
        if (s.started || s.closing) return tl::unexpected("already connected");
    }
    std::error_code ec;
#if defined(_WIN32)
    if (ep.unix_socket) return tl::unexpected("Unix sockets are not used on Windows");
    s.sock.connect(asio::ip::tcp::endpoint(asio::ip::make_address(ep.host, ec), ep.port), ec);
#else
    if (!ep.unix_socket) return tl::unexpected("the Linux sidecar transport is a Unix socket");
    s.sock.connect(asio::local::stream_protocol::endpoint(ep.path), ec);
#endif
    if (ec) return tl::unexpected("cannot connect to the sidecar: " + os_text(ec));  // M5-Fix P2-10
    {
        const std::lock_guard<std::mutex> lock(s.state_mu);
        if (s.closing) return tl::unexpected("closed while connecting");
        s.open.store(true);
        s.started = true;
        s.guard.emplace(asio::make_work_guard(s.ioc));
    }
    s.read_next();
    s.net = std::thread([impl = impl_]() {
        for (;;) {
            try {
                impl->ioc.run();
                return;
            } catch (...) {  // keep the RPC thread alive
            }
        }
    });
    s.dispatcher = std::thread([impl = impl_]() { impl->dispatch_loop(); });
    FeedJson hello = FeedJson::object();
    hello["token"] = ep.token;
    hello["client"] = client_name;
    hello["protocol_version"] = "1.1";
    auto r = call("sys.hello", std::move(hello), timeout_ms);
    if (!r) return tl::unexpected("sys.hello failed: " + r.error().message);
    s.max_line.store(negotiate_max_line_bytes(*r));  // P1-2: both ends agree on one line cap
    return *r;
}

void SidecarRpc::call_async(const std::string& method, FeedJson params, int timeout_ms, std::function<void(RpcResult)> done,
                            std::shared_ptr<const std::atomic<bool>> kill_abort) {
    if (kill_abort && kill_abort->load(std::memory_order_acquire)) {
        if (done) done(tl::unexpected(Impl::make_kill_aborted(method)));
        return;
    }
    const int t = timeout_ms > 0 ? timeout_ms : rpc_timeout_ms(method);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(t);
    auto ss = std::make_shared<std::atomic<int>>(0);
    auto impl = impl_;
    {
        // D05-P1-1 + R7-19: single absolute entry deadline + atomic send_state shared across queue/timer/socket write.
        const std::lock_guard<std::mutex> lock(impl->state_mu);
        if (impl->started && !impl->closing && impl->open.load()) {
            asio::post(impl->ioc,
                       [impl, method, p = std::move(params), deadline, d = std::move(done), k = std::move(kill_abort),
                        ss = std::move(ss)]() mutable {
                           impl->start_call(method, std::move(p), deadline, std::move(d), std::move(k), std::move(ss));
                       });
            return;
        }
    }
    RpcError e;
    e.transport = true;
    e.message = "sidecar not connected";
    e.data = unsent_data(method);
    e.method = method;
    if (done) done(tl::unexpected(e));
}

RpcResult SidecarRpc::call_guarded(const std::string& method, FeedJson params, int timeout_ms,
                                   std::shared_ptr<const std::atomic<bool>> kill_abort) {
    if (kill_abort && kill_abort->load(std::memory_order_acquire)) {
        return tl::unexpected(Impl::make_kill_aborted(method));
    }
    const int t = timeout_ms > 0 ? timeout_ms : rpc_timeout_ms(method);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(t);
    auto ss = std::make_shared<std::atomic<int>>(0);
    auto promise = std::make_shared<std::promise<RpcResult>>();
    auto fut = promise->get_future();
    {
        auto impl = impl_;
        bool posted = false;
        {
            const std::lock_guard<std::mutex> lock(impl->state_mu);
            if (impl->started && !impl->closing && impl->open.load()) {
                asio::post(impl->ioc, [impl, method, p = std::move(params), deadline, promise, k = std::move(kill_abort),
                                       ss]() mutable {
                    impl->start_call(
                        method, std::move(p), deadline,
                        [promise](RpcResult r) {
                            try {
                                promise->set_value(std::move(r));
                            } catch (...) {
                            }
                        },
                        std::move(k), std::move(ss));
                });
                posted = true;
            }
        }
        if (!posted) {
            RpcError e;
            e.transport = true;
            e.message = "sidecar not connected";
            e.data = unsent_data(method);
            e.method = method;
            return tl::unexpected(std::move(e));
        }
    }
    if (fut.wait_until(deadline + std::chrono::milliseconds(kRpcCompletionGraceMs)) !=
        std::future_status::ready) {  // P2-2 + R7-19: atomic CAS blocks late socket write if net thread was stalled!
        const bool aborted_unsent = abort_before_write(ss);
        RpcError e;
        e.timeout = true;
        if (aborted_unsent) {
            e.message = method + " timed out before socket write (not sent)";
            e.data = unsent_data(method);
        } else {
            e.message = method +
                        (is_mutation_method(method) ? " did not complete within its deadline + grace (outcome unknown for a mutation)"
                                                    : " did not complete within its deadline + grace");
        }
        e.method = method;
        return tl::unexpected(e);
    }
    return fut.get();
}

RpcResult SidecarRpc::call(const std::string& method, FeedJson params, int timeout_ms) {
    return call_guarded(method, std::move(params), timeout_ms, {});
}

void SidecarRpc::set_event_handler(EventHandler handler) {
    const std::lock_guard<std::mutex> lock(impl_->hm);
    impl_->on_event = std::move(handler);
}

void SidecarRpc::set_disconnect_handler(DisconnectHandler handler) {
    const std::lock_guard<std::mutex> lock(impl_->hm);
    impl_->on_disc = std::move(handler);
}

void SidecarRpc::close() {
    Impl& s = *impl_;
    const std::lock_guard<std::mutex> close_lock(s.close_mu);
    bool was_started = false;
    {
        const std::lock_guard<std::mutex> lock(s.state_mu);
        if (!s.closing) {
            s.closing = true;
            was_started = s.started;
            if (was_started) {
                auto impl = impl_;
                asio::post(s.ioc, [impl]() {
                    impl->on_closed("closed by client");
                    impl->guard.reset();
                });
            }
        }
    }
    bool joined_net = false;
    if (was_started && s.net.joinable()) {
        if (s.net.get_id() != std::this_thread::get_id()) {
            s.net.join();
            joined_net = true;
        } else {
            s.net.detach();
        }
    }
    // D05-P1-1: drain any unexecuted handlers so no shared_ptr<Impl> cycle (or session.open credential copy) can leak
    if (joined_net) {
        s.ioc.restart();
        s.ioc.poll();
    }
    {
        const std::lock_guard<std::mutex> lock(s.qm);
        s.qstop = true;
    }
    s.qcv.notify_all();
    if (s.dispatcher.joinable()) {
        if (s.dispatcher.get_id() != std::this_thread::get_id()) s.dispatcher.join();
        else s.dispatcher.detach();
    }
    {
        const std::lock_guard<std::mutex> lock(s.hm);
        s.on_event = {};
        s.on_disc = {};
    }
    {
        const std::lock_guard<std::mutex> lock(s.qm);
        s.q.clear();
    }
}

bool SidecarRpc::connected() const noexcept { return impl_->open.load(); }

std::size_t SidecarRpc::max_line_bytes() const noexcept { return impl_->max_line.load(); }

SidecarRpc::Stats SidecarRpc::stats() const {
    Stats st;
    st.requests = impl_->n_req.load();
    st.responses = impl_->n_resp.load();
    st.late_responses = impl_->n_late.load();
    st.timeouts = impl_->n_timeout.load();
    st.events = impl_->n_evt.load();
    st.events_dropped = impl_->n_drop.load();
    st.oversize_lines = impl_->n_oversize.load();
    return st;
}

}  // namespace gt::broker
