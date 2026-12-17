// GridTrader route C - NativeShioajiTransport lifecycle, control-plane RPC dispatch, and dedicated supervisor thread.
#include "broker/native/native_transport.hpp"

#include "broker/shioaji_common.hpp"
#include "core/crypto.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"

#include <algorithm>
#include <chrono>
#include <future>
#include <vector>

namespace gt::broker::native {
namespace {

int param_int_or(const FeedJson& params, const char* key, int fallback) {
    if (const auto v = strict_json_int64(field(params, key)); v && *v > 0 && *v <= 300'000) {
        return static_cast<int>(*v);
    }
    return fallback;
}

}  // namespace

NativeShioajiTransport::NativeShioajiTransport(NativeTransportOptions options, const core::IClock& clock)
    : opt_(std::move(options)), clock_(clock), scheduler_(clock), sse_(clock, opt_.sse_stale_ms) {}

NativeShioajiTransport::~NativeShioajiTransport() { stop(); }

std::string NativeShioajiTransport::compute_session_id(const std::string& api_key, bool simulation) {
    std::string raw = api_key + "|" + (simulation ? "sim" : "live");
    const core::crypto::WipeOnExit<std::string> wipe(raw);
    const auto digest = core::crypto::sha256(core::crypto::bytes_of(raw));
    return core::crypto::hex_encode(digest);
}

tl::expected<FeedJson, std::string> NativeShioajiTransport::start() {
    const std::lock_guard<std::mutex> lock(lifecycle_mu_);
    if (ready_.load(std::memory_order_acquire)) {
        auto h = handle_sys_hello();
        if (h) return *h;
    }
    auto set_err = [&](std::string msg) {
        const std::lock_guard<std::mutex> ek(err_mu_);
        last_error_ = std::move(msg);
        return tl::unexpected(last_error_);
    };
    if (opt_.tier == SidecarTier::Live && !opt_.base_url_override.empty()) {
        return set_err("base_url_override is strictly forbidden on SidecarTier::Live");
    }
    if (opt_.base_url_override.empty()) {
        if (opt_.tier == SidecarTier::Live && !opt_.shioaji_bin.is_absolute()) {
            return set_err("live native shioaji binary path must be absolute");
        }
        std::error_code ec;
        if (opt_.shioaji_bin.empty() || !std::filesystem::is_regular_file(opt_.shioaji_bin, ec)) {
            return set_err("找不到永豐獨立 native 執行檔 (shioaji 1.8.1)：" + opt_.shioaji_bin.string());
        }
    } else if (!is_loopback_http_url(opt_.base_url_override)) {
        return set_err("native test base_url_override must target numeric loopback http://127.0.0.1:<port>");
    }

    stopping_.store(false, std::memory_order_release);
    scheduler_.start();
    // P1-07: monotonic transport generation across restarts (never resets back to 1).
    generation_.fetch_add(1, std::memory_order_acq_rel);
    ready_.store(true, std::memory_order_release);
    {
        const std::lock_guard<std::mutex> ek(err_mu_);
        last_error_.clear();
    }

    // Always run dedicated long-lived supervisor_thread_ so child process PR_SET_PDEATHSIG & async loss handling work!
    {
        const std::lock_guard<std::mutex> lk(sup_mu_);
        sup_accepting_ = true;
    }
    if (!sup_thread_.joinable()) {
        sup_thread_ = std::thread([this]() { supervisor_loop(); });
    }
    return *handle_sys_hello();
}

void NativeShioajiTransport::stop() {
    // NEW-P0-01 + NEW-P1-01 + H1: single lifecycle owner; atomically flip stopping_ & sup_accepting_=false under sup_mu_!
    const std::lock_guard<std::mutex> lc(lifecycle_mu_);
    ready_.store(false, std::memory_order_release);
    {
        const std::lock_guard<std::mutex> sl(state_.mu);
        if (state_.active_snap) state_.active_snap->invalidated->store(true, std::memory_order_release);
        if (state_.pending_snap) state_.pending_snap->invalidated->store(true, std::memory_order_release);
    }
    sse_.request_stop_for_gen(0);
    {
        const std::lock_guard<std::mutex> lk(sup_mu_);
        stopping_.store(true, std::memory_order_release);
        sup_accepting_ = false;
    }
    sup_cv_.notify_all();
    // Supervisor drains EVERY already-accepted task before returning, so any thread holding session_mu_ completes cleanly!
    if (sup_thread_.joinable()) sup_thread_.join();
    sse_.stop();
    {
        const std::lock_guard<std::mutex> lock(session_mu_);
        const std::lock_guard<std::mutex> sl(state_.mu);
        if (state_.active_snap) state_.active_snap->invalidated->store(true, std::memory_order_release);
        if (state_.pending_snap) state_.pending_snap->invalidated->store(true, std::memory_order_release);
        state_.active_snap.reset();
        state_.pending_snap.reset();
        state_.last_session_id.clear();
        state_.trades_by_alias.clear();
        state_.archived_trades_by_day.clear();
        state_.alias_by_current.clear();
        state_.contracts.clear();
        state_.subscriptions.clear();
    }
    scheduler_.stop();
}

void NativeShioajiTransport::add_event_handler(const std::string& key, SidecarRpc::EventHandler handler) {
    const std::lock_guard<std::mutex> lock(handlers_mu_);
    event_handlers_[key] = std::move(handler);
}

void NativeShioajiTransport::add_restart_handler(const std::string& key, std::function<void(int)> handler) {
    const std::lock_guard<std::mutex> lock(handlers_mu_);
    restart_handlers_[key] = std::move(handler);
}

void NativeShioajiTransport::remove_handlers(const std::string& key) {
    const std::lock_guard<std::mutex> lock(handlers_mu_);
    event_handlers_.erase(key);
    restart_handlers_.erase(key);
}

void NativeShioajiTransport::request_halt_resync(const std::string& session_id) noexcept {
    if (stopping_.load(std::memory_order_acquire)) return;
    std::shared_ptr<const SessionSnapshot> snap;
    bool enqueue_now = false;
    try {
        const std::int64_t now = clock_.now_mono_ms();
        {
            const std::lock_guard<std::mutex> sl(state_.mu);
            snap = state_.active_snap;
            if (!snap || !snap->h_acct.valid() || !state_.sse_live) return;
            if (!session_id.empty() && snap->session_id != session_id) return;
            state_.halt_coverage_ok = false;
            if (state_.halt_buffering) {
                state_.halt_resync_pending_after_boot = true;
                return;
            }
            if (state_.halt_resync_queued) return;
            if (state_.halt_last_resync_req_mono > 0 && (now - state_.halt_last_resync_req_mono) < 2'000) {
                const std::int64_t next_at = state_.halt_last_resync_req_mono + 2'000;
                if (state_.halt_retry_after_mono <= 0 || next_at < state_.halt_retry_after_mono) {
                    state_.halt_retry_after_mono = next_at;
                }
                return;
            }
            state_.halt_last_resync_req_mono = now;
            state_.halt_resync_queued = true;
            state_.halt_retry_after_mono = now;
            enqueue_now = true;
        }
        if (enqueue_now) {
            bool queued = false;
            {
                const std::lock_guard<std::mutex> lk(sup_mu_);
                if (sup_accepting_) {
                    sup_tasks_.push_back([this, snap]() {
                        {
                            const std::lock_guard<std::mutex> sl(state_.mu);
                            state_.halt_resync_queued = false;
                        }
                        if (snap->invalidated->load(std::memory_order_acquire)) return;
                        const InstanceLossCallback on_inst = [this](int dgen, const std::string& nid) {
                            request_daemon_loss(dgen, "X-Shioaji-Instance changed during broker halt resync: " + nid);
                        };
                        const RequestFence f{snap, clock_.now_mono_ms() + 10'000, nullptr, nullptr};
                        bootstrap_us_halts(f, on_inst);
                    });
                    queued = true;
                }
            }
            if (queued) {
                sup_cv_.notify_all();
            } else {
                const std::lock_guard<std::mutex> sl(state_.mu);
                state_.halt_resync_queued = false;
            }
        }
    } catch (...) {
    }
}

bool NativeShioajiTransport::ready() const { return ready_.load(std::memory_order_acquire); }
int NativeShioajiTransport::generation() const { return generation_.load(std::memory_order_acquire); }

std::string NativeShioajiTransport::last_error() const {
    const std::lock_guard<std::mutex> lock(err_mu_);
    return last_error_;
}

bool NativeShioajiTransport::sse_live() const {
    const std::lock_guard<std::mutex> lock(state_.mu);
    return state_.sse_live;
}

bool NativeShioajiTransport::halt_coverage_ok() const {
    const std::lock_guard<std::mutex> lock(state_.mu);
    return state_.halt_coverage_ok;
}

std::string NativeShioajiTransport::current_instance_id() const {
    const std::lock_guard<std::mutex> lock(state_.mu);
    return state_.active_snap ? state_.active_snap->instance_id : std::string();
}

void NativeShioajiTransport::emit_event(const std::string& method, const FeedJson& params) {
    std::vector<SidecarRpc::EventHandler> snapshot;
    {
        const std::lock_guard<std::mutex> lock(handlers_mu_);
        snapshot.reserve(event_handlers_.size());
        for (const auto& [k, fn] : event_handlers_) {
            if (fn) snapshot.push_back(fn);
        }
    }
    for (const auto& fn : snapshot) {
        try {
            fn(method, params);
        } catch (...) {
        }
    }
}

void NativeShioajiTransport::emit_log(const std::string& level, const std::string& message) {
    emit_event("evt.log", FeedJson{
                              {"level", level},
                              {"message", core::text::truncate_utf8_code_points(redact_url_diagnostics(message), 200)},
                              {"generation", generation_.load(std::memory_order_acquire)},
                          });
}

bool NativeShioajiTransport::on_supervisor_thread() const noexcept {
    const std::lock_guard<std::mutex> lk(sup_mu_);
    return sup_tid_ != std::thread::id{} && std::this_thread::get_id() == sup_tid_;
}

void NativeShioajiTransport::request_daemon_loss(int daemon_gen, std::string reason) {
    // Strictly non-blocking (P0-01, P0-02, NEW-P0-02): invalidate ONLY matching generation and stop ONLY matching SSE!
    {
        const std::lock_guard<std::mutex> sl(state_.mu);
        if (state_.active_snap && (daemon_gen == 0 || state_.active_snap->daemon_gen == daemon_gen)) {
            state_.active_snap->invalidated->store(true, std::memory_order_release);
        }
        if (state_.pending_snap && (daemon_gen == 0 || state_.pending_snap->daemon_gen == daemon_gen)) {
            state_.pending_snap->invalidated->store(true, std::memory_order_release);
        }
    }
    sse_.request_stop_for_gen(daemon_gen);
    {
        const std::lock_guard<std::mutex> lk(sup_mu_);
        if (!sup_accepting_) return;
        loss_queue_.push_back(LossNotice{daemon_gen, std::move(reason)});
    }
    sup_cv_.notify_all();
}

tl::expected<NativeProcessStarted, std::string> NativeShioajiTransport::spawn_on_supervisor(NativeProcessConfig pcfg) {
    auto prom = std::make_shared<std::promise<tl::expected<NativeProcessStarted, std::string>>>();
    auto fut = prom->get_future();
    {
        const std::lock_guard<std::mutex> lk(sup_mu_);
        if (!sup_accepting_ || stopping_.load(std::memory_order_acquire)) {
            return tl::unexpected(std::string("transport stopping"));
        }
        sup_tasks_.push_back([this, cfg = std::move(pcfg), prom]() mutable {
            // NEW-P0-01: guarantee promise fulfillment even on exception or cancellation.
            try {
                if (stopping_.load(std::memory_order_acquire)) {
                    prom->set_value(tl::unexpected(std::string("transport stopping")));
                    return;
                }
                if (proc_) {
                    proc_->stop(1'500);
                    proc_.reset();
                }
                auto p = std::make_unique<NativeProcess>(std::move(cfg));
                auto res = p->start();
                if (res) proc_ = std::move(p);
                prom->set_value(std::move(res));
            } catch (const std::exception& ex) {
                prom->set_value(tl::unexpected(std::string("supervisor spawn exception: ") + ex.what()));
            } catch (...) {
                prom->set_value(tl::unexpected(std::string("supervisor spawn unknown exception")));
            }
        });
    }
    sup_cv_.notify_all();
    return fut.get();
}

void NativeShioajiTransport::stop_proc_on_supervisor() {
    if (on_supervisor_thread()) {
        if (proc_) {
            proc_->stop(1'500);
            proc_.reset();
        }
        return;
    }
    auto prom = std::make_shared<std::promise<void>>();
    auto fut = prom->get_future();
    {
        const std::lock_guard<std::mutex> lk(sup_mu_);
        // NEW-P0-01 + H1: once supervisor closes admission or stopping_ is set, supervisor_loop() stops proc_ itself!
        if (!sup_accepting_ || stopping_.load(std::memory_order_acquire)) return;
        sup_tasks_.push_back([this, prom]() {
            try {
                if (proc_) {
                    proc_->stop(1'500);
                    proc_.reset();
                }
            } catch (...) {
            }
            prom->set_value();
        });
    }
    sup_cv_.notify_all();
    fut.wait();
}

std::shared_ptr<const SessionSnapshot> NativeShioajiTransport::validate_session_snap(const FeedJson& params,
                                                                                     std::string* out_err) const {
    const std::string req_sid = wire_str(field(params, "session_id"));
    // P0-03: require non-empty session_id on every session-scoped RPC!
    if (req_sid.empty()) {
        if (out_err != nullptr) *out_err = "missing session_id";
        return nullptr;
    }
    const std::lock_guard<std::mutex> sl(state_.mu);
    if (!state_.active_snap || state_.active_snap->invalidated->load(std::memory_order_acquire)) {
        if (out_err != nullptr) *out_err = "native Shioaji session not open";
        return nullptr;
    }
    if (req_sid != state_.active_snap->session_id) {
        if (out_err != nullptr) *out_err = "unknown or closed session_id";
        return nullptr;
    }
    // H5: validate broker login_id when supplied so stale pre-relogin RPCs fail closed pre-dispatch!
    if (const FeedJson& lid_v = field(params, "login_id"); !lid_v.is_null()) {
        const auto lid = strict_json_int64(lid_v);
        if (!lid || *lid != state_.active_snap->login_id) {
            if (out_err != nullptr) *out_err = "stale login_id for session";
            return nullptr;
        }
    }
    return state_.active_snap;
}

RpcResult NativeShioajiTransport::handle_sys_hello() {
    std::string inst;
    std::string ver;
    {
        const std::lock_guard<std::mutex> sl(state_.mu);
        if (state_.active_snap) {
            inst = state_.active_snap->instance_id;
            ver = state_.active_snap->server_version;
        }
    }
    // P1-06 + P3-01: report real verified server version (empty when daemon not started yet — never fabricate!).
    return FeedJson{
        {"protocol", "1.1"},
        {"transport", "http"},
        {"tier", std::string(to_string(opt_.tier))},
        {"sdk", "shioaji-native-http"},
        {"version", ver},
        {"instance_id", inst},
        {"capabilities", FeedJson{{"cache_only_sync", true}, {"trade_cache_health", true}, {"us_halts", true},
                                  {"stock_reserve_reconcile", true}}},
    };
}

RpcResult NativeShioajiTransport::handle_sys_ping(const FeedJson& params) {
    FeedJson out = FeedJson::object();
    if (!field(params, "nonce").is_null()) out["nonce"] = field(params, "nonce");
    const LaneStats ord = scheduler_.lane_stats(NativeLane::Order);
    const LaneStats qry = scheduler_.lane_stats(NativeLane::Query);
    const LaneStats qte = scheduler_.lane_stats(NativeLane::Quote);
    out["lanes"] = FeedJson{
        {"order", FeedJson{{"pending", ord.pending}, {"oldest_inflight_ms", ord.oldest_inflight_ms}}},
        {"query", FeedJson{{"pending", qry.pending}, {"oldest_inflight_ms", qry.oldest_inflight_ms}}},
        {"quote", FeedJson{{"pending", qte.pending}, {"oldest_inflight_ms", qte.oldest_inflight_ms}}},
    };

    std::shared_ptr<const SessionSnapshot> snap;
    {
        const std::lock_guard<std::mutex> sl(state_.mu);
        snap = state_.active_snap;
        out["sse_live"] = state_.sse_live;
    }
    if (!snap || snap->invalidated->load(std::memory_order_acquire)) {
        out["ok"] = ready_.load(std::memory_order_acquire);
        out["status"] = "idle";
        return out;
    }
    NativeHttpRequest req;
    req.method = "GET";
    req.path = "/api/v1/health";
    req.timeout_ms = kRpcPingTimeoutMs;
    req.connect_timeout_ms = 1'500;
    req.require_auth = false;
    const NativeHttpResponse resp = perform_native_http(snap->endpoint, req);
    if (!snap->instance_id.empty()) {
        // P1-05: enforce instance continuity even on incomplete transfers if a mismatched header arrived.
        if (!resp.instance_id.empty() && resp.instance_id != snap->instance_id) {
            teardown_active_session(snap->daemon_gen, "X-Shioaji-Instance changed during sys.ping", true);
            return tl::unexpected(make_unsent_error("sys.ping", -32000, "daemon instance changed"));
        }
        if (resp.transport_ok && (resp.instance_header_count != 1 || resp.instance_id != snap->instance_id)) {
            return tl::unexpected(make_unsent_error("sys.ping", -32000, "missing or ambiguous X-Shioaji-Instance on /health"));
        }
    }
    if (!resp.transport_ok || resp.http_status != 200) {
        return tl::unexpected(map_native_http_error("sys.ping", false, resp, snap->instance_id));
    }
    const auto h = parse_native_json(resp.body);
    if (!h || !h->is_object()) {
        return tl::unexpected(make_unsent_error("sys.ping", -32000, "malformed /api/v1/health response"));
    }
    const std::string h_body_inst = wire_str(field(*h, "instance_id"));
    if (h_body_inst.empty() || h_body_inst != snap->instance_id) {
        teardown_active_session(snap->daemon_gen, "health body instance_id missing or mismatch during sys.ping", true);
        return tl::unexpected(make_unsent_error("sys.ping", -32000, "daemon health body instance_id mismatch"));
    }
    const std::string h_status = core::text::ascii_lower(wire_str(field(*h, "status")));
    const FeedJson& ts_v = field(*h, "token_stale");
    const bool token_stale = (!ts_v.is_null() && !ts_v.is_boolean()) || (ts_v.is_boolean() && ts_v.get<bool>());
    const bool ca_exp = !snap->simulation &&
                        ((field(*h, "ca_expired").is_boolean() && field(*h, "ca_expired").get<bool>()) ||
                         (snap->ca_expire_utc_ms > 0 && clock_.now_utc_ms() >= snap->ca_expire_utc_ms));
    if (h_status != "healthy" || token_stale || ca_exp) {
        return tl::unexpected(make_unsent_error("sys.ping", ca_exp ? -32013 : -32000,
                                                ca_exp ? "live CA certificate expired" : "daemon unhealthy or token_stale",
                                                ca_exp ? "CaExpiredError" : ""));
    }
    out["ok"] = true;
    out["health"] = *h;
    out["instance_id"] = snap->instance_id;
    return out;
}

RpcResult NativeShioajiTransport::handle_sys_shutdown() {
    teardown_active_session(0, "sys.shutdown", false);
    return FeedJson{{"ok", true}, {"reason", "sys.shutdown"}};
}

RpcResult NativeShioajiTransport::handle_report_ack_recovery(const FeedJson& params) {
    std::string sess_err;
    auto snap = validate_session_snap(params, &sess_err);
    if (!snap) return tl::unexpected(make_unsent_error("report.ack_recovery", -32011, sess_err, "SessionNotFoundError"));
    const auto sg = strict_json_int64(field(params, "sse_gen"));
    const auto wm = strict_json_int64(field(params, "watermark"));
    if (!sg || *sg < 0 || !wm || *wm < 0) {
        return tl::unexpected(make_unsent_error("report.ack_recovery", -32602, "invalid watermark", "ValueError"));
    }
    sse_.acknowledge_report_recovery(ReportWatermark{static_cast<std::uint64_t>(*sg), static_cast<std::uint64_t>(*wm)});
    return FeedJson{{"ok", true}};
}

RpcResult NativeShioajiTransport::call(const std::string& method, FeedJson params, int timeout_ms) {
    return call_guarded(method, std::move(params), timeout_ms, nullptr);
}

RpcResult NativeShioajiTransport::call_guarded(const std::string& method, FeedJson params, int timeout_ms,
                                               std::shared_ptr<const std::atomic<bool>> kill_abort) {
    if (!ready_.load(std::memory_order_acquire) && method != "sys.shutdown") {
        return tl::unexpected(make_unsent_error(method, -32000, "native Shioaji transport is not ready"));
    }
    if (method == "sys.hello") return handle_sys_hello();
    if (method == "sys.ping") return handle_sys_ping(params);
    if (method == "sys.shutdown") return handle_sys_shutdown();
    if (method == "session.open") return handle_session_open(params, timeout_ms > 0 ? timeout_ms : kRpcLoginTimeoutMs);
    if (method == "session.close") return handle_session_close(params);
    if (method == "report.ack_recovery") return handle_report_ack_recovery(params);

    std::string sess_err;
    auto snap = validate_session_snap(params, &sess_err);
    if (!snap) return tl::unexpected(make_unsent_error(method, -32011, sess_err, "SessionNotFoundError"));

    const InstanceLossCallback on_inst = [this](int dgen, const std::string& nid) {
        request_daemon_loss(dgen, "X-Shioaji-Instance changed: " + nid);
    };

    SchedulerTaskSpec spec;
    spec.method = method;
    spec.is_mutation = is_mutation_method(method);

    if (method == "order.place" || method == "stock.reserve") {
        // P1-01: refuse new risk mutations immediately when Kill Switch is latched (never blocks order.cancel/queries!).
        if (kill_abort && kill_abort->load(std::memory_order_acquire)) {
            return tl::unexpected(
                make_unsent_error(method, -32026, "全域急停（Kill Switch）已啟動，已於送出前攔截", "KillSwitchError"));
        }
        // P1-06: continuing Live CA expiry check before queuing any new risk mutation!
        if (!snap->simulation && snap->ca_expire_utc_ms > 0 && clock_.now_utc_ms() >= snap->ca_expire_utc_ms) {
            return tl::unexpected(
                make_unsent_error(method, -32013, "實盤 CA 憑證已過期，請更新憑證後重新連線", "CaExpiredError"));
        }
        spec.lane = NativeLane::Order;
        spec.priority = 0;
        spec.sdk_budget_ms = param_int_or(params, "timeout_ms", kPlaceSdkTimeoutMs);
        spec.max_queue_ms = param_int_or(params, "max_queue_ms", kPlaceMaxQueueMs);
        spec.min_remaining_ms = 500;
        spec.kill_abort = kill_abort;
        return scheduler_.submit(
            spec, timeout_ms > 0 ? timeout_ms : kRpcPlaceTimeoutMs,
            [this, snap, method, p = std::move(params), on_inst, kill_abort](
                std::int64_t dl, const std::atomic<bool>& cancel, std::atomic<std::uint8_t>& dstate) {
                const RequestFence fence{snap, dl, &cancel, &dstate, kill_abort.get()};
                return method == "order.place" ? handle_order_place(state_, fence, clock_, p, on_inst)
                                               : handle_stock_reserve(state_, fence, clock_, p, on_inst);
            });
    }
    if (method == "order.cancel") {
        spec.lane = NativeLane::Order;
        spec.priority = 0;
        spec.sdk_budget_ms = param_int_or(params, "timeout_ms", 22'000);
        spec.max_queue_ms = param_int_or(params, "max_queue_ms", 12'000);
        spec.min_remaining_ms = 500;
        return scheduler_.submit(
            spec, timeout_ms > 0 ? timeout_ms : kRpcCancelTimeoutMs,
            [this, snap, p = std::move(params), on_inst](std::int64_t dl, const std::atomic<bool>& cancel,
                                                         std::atomic<std::uint8_t>& dstate) {
                const RequestFence fence{snap, dl, &cancel, &dstate};
                return handle_order_cancel(state_, fence, clock_, p, opt_.timing, sse_.report_continuity_degraded(), on_inst);
            });
    }
    if (method == "order.sync" || method == "order.trade_cache_health") {
        spec.lane = NativeLane::Order;
        spec.priority = 1;
        spec.sdk_budget_ms = param_int_or(params, "timeout_ms", 14'000);
        spec.max_queue_ms = param_int_or(params, "max_queue_ms", 5'000);
        spec.min_remaining_ms = 1'000;
        return scheduler_.submit(
            spec, timeout_ms > 0 ? timeout_ms : kRpcSyncTimeoutMs,
            [this, snap, method, p = std::move(params), on_inst](std::int64_t dl, const std::atomic<bool>& cancel,
                                                                 std::atomic<std::uint8_t>& dstate) {
                const RequestFence fence{snap, dl, &cancel, &dstate};
                if (method == "order.trade_cache_health") return handle_trade_cache_health(fence, clock_, p, on_inst);
                // H9: return report_watermark to broker/engine; ack ONLY after strand order_sync finishes cleanly!
                const ReportWatermark wm = sse_.report_gap_watermark();
                return handle_order_sync(state_, fence, clock_, p, sse_.report_continuity_degraded(), on_inst, wm);
            });
    }
    if (method == "quote.subscribe" || method == "quote.unsubscribe" || method == "quote.snapshots") {
        spec.lane = NativeLane::Quote;
        spec.priority = 1;
        spec.sdk_budget_ms = param_int_or(params, "timeout_ms", 15'000);
        return scheduler_.submit(
            spec, timeout_ms > 0 ? timeout_ms : 15'000,
            [this, snap, method, p = std::move(params), on_inst](std::int64_t dl, const std::atomic<bool>& cancel,
                                                                 std::atomic<std::uint8_t>& dstate) {
                const RequestFence fence{snap, dl, &cancel, &dstate};
                if (method == "quote.snapshots") return handle_quote_snapshots(state_, fence, clock_, p, on_inst);
                return handle_quote_subscribe(state_, fence, clock_, p, method == "quote.subscribe", on_inst);
            });
    }

    spec.lane = NativeLane::Query;
    spec.priority = 1;
    spec.sdk_budget_ms = param_int_or(params, "timeout_ms", timeout_ms > 0 ? timeout_ms : 15'000);
    return scheduler_.submit(
        spec, timeout_ms > 0 ? timeout_ms : 15'000,
        [this, snap, method, p = std::move(params), on_inst](std::int64_t dl, const std::atomic<bool>& cancel,
                                                             std::atomic<std::uint8_t>& dstate) -> RpcResult {
            const RequestFence fence{snap, dl, &cancel, &dstate};
            if (method == "contract.fetch") return handle_contract_fetch(state_, fence, clock_, p, on_inst);
            if (method == "contract.get") return handle_contract_get(state_, fence, clock_, p, on_inst);
            if (method == "contract.info") return handle_contract_info(state_, fence, clock_, p, on_inst);
            if (method == "account.positions") return handle_account_positions(fence, clock_, p, on_inst);
            if (method == "account.balance") return handle_account_balance(fence, clock_, p, on_inst);
            if (method == "account.settlements") return handle_account_settlements(fence, clock_, p, on_inst);
            if (method == "stock.reserve_summary") return handle_stock_reserve_query(fence, clock_, false, on_inst);
            if (method == "stock.reserve_detail") return handle_stock_reserve_query(fence, clock_, true, on_inst);
            if (method == "session.usage") return handle_session_usage(fence, clock_, on_inst);
            if (method == "session.ca_expiry") return handle_session_ca_expiry(fence, clock_, p, on_inst);
            return tl::unexpected(make_unsent_error(method, -32601, "unsupported native RPC: " + method));
        });
}

void NativeShioajiTransport::supervisor_loop() {
    {
        const std::lock_guard<std::mutex> lk(sup_mu_);
        sup_tid_ = std::this_thread::get_id();
    }
    struct TidClearer {
        std::mutex& mu;
        std::thread::id& tid;
        ~TidClearer() {
            const std::lock_guard<std::mutex> lk(mu);
            tid = std::thread::id{};
        }
    } clear_tid{sup_mu_, sup_tid_};

    const int tick_ms = std::max(opt_.ping_interval_ms, 250);
    const int health_probe_ms = std::max(opt_.ping_interval_ms, 5'000);
    std::int64_t last_wd_mono = clock_.now_mono_ms();
    std::int64_t last_health_mono = last_wd_mono;
    std::int64_t last_gap_emit_mono = 0;
    ReportWatermark last_gap_wm{};
    int health_fail_streak = 0;

    for (;;) {
        std::deque<std::function<void()>> tasks;
        std::deque<LossNotice> losses;
        bool should_exit = false;
        {
            std::unique_lock<std::mutex> lk(sup_mu_);
            sup_cv_.wait_for(lk, std::chrono::milliseconds(std::min(tick_ms, 200)), [&]() {
                return !sup_accepting_ || !sup_tasks_.empty() || !loss_queue_.empty();
            });
            tasks.swap(sup_tasks_);
            losses.swap(loss_queue_);
            // H1: exit ONLY when sup_accepting_ is false AND sup_tasks_ is empty so no enqueued promise is ever stranded!
            should_exit = !sup_accepting_ && sup_tasks_.empty();
        }
        // NEW-P0-01: ALWAYS drain every accepted task so no future/promise is ever stranded!
        for (auto& fn : tasks) {
            try {
                fn();
            } catch (...) {
            }
        }
        if (should_exit) {
            // Final drain under lock in case any task slipped in right before sup_accepting_ flipped false.
            for (;;) {
                std::deque<std::function<void()>> tail;
                {
                    const std::lock_guard<std::mutex> lk(sup_mu_);
                    tail.swap(sup_tasks_);
                }
                if (tail.empty()) break;
                for (auto& fn : tail) {
                    try {
                        fn();
                    } catch (...) {
                    }
                }
            }
            if (proc_) {
                proc_->stop(1'500);
                proc_.reset();
            }
            return;
        }
        for (const auto& loss : losses) {
            teardown_active_session(loss.daemon_gen, loss.reason, true);
        }
        if (!opt_.watchdog) continue;
        const std::int64_t now = clock_.now_mono_ms();
        if (now - last_wd_mono < tick_ms) continue;
        last_wd_mono = now;

        std::shared_ptr<const SessionSnapshot> snap;
        bool need_halt_heal = false;
        {
            const std::lock_guard<std::mutex> sl(state_.mu);
            snap = state_.active_snap;
            if (snap && snap->h_acct.valid() && state_.sse_live && !state_.halt_coverage_ok && !state_.halt_buffering &&
                now >= state_.halt_retry_after_mono) {
                need_halt_heal = true;
            }
        }
        if (!snap || snap->invalidated->load(std::memory_order_acquire)) {
            health_fail_streak = 0;
            continue;
        }
        if (proc_ && !proc_->alive()) {
            teardown_active_session(snap->daemon_gen, "native shioaji child process exited unexpectedly", true);
            continue;
        }
        if (scheduler_.lane_stats(NativeLane::Order).oldest_inflight_ms > opt_.order_lane_stall_ms) {
            teardown_active_session(snap->daemon_gen, "native order lane stalled beyond threshold", true);
            continue;
        }
        if (scheduler_.lane_stats(NativeLane::Query).oldest_inflight_ms > opt_.query_lane_stall_ms) {
            teardown_active_session(snap->daemon_gen, "native query lane stalled beyond threshold", true);
            continue;
        }
        if (scheduler_.lane_stats(NativeLane::Quote).oldest_inflight_ms > opt_.quote_lane_stall_ms) {
            teardown_active_session(snap->daemon_gen, "native quote lane stalled beyond threshold", true);
            continue;
        }
        // P2-05 + P1-06: periodic /api/v1/health probe detects token_stale, CA expiry, or wedged daemon.
        if (now - last_health_mono >= health_probe_ms) {
            last_health_mono = now;
            const auto ping_r = handle_sys_ping(FeedJson::object());
            if (!ping_r) {
                ++health_fail_streak;
                const bool fatal_now = ping_r.error().code == -32013 ||
                                       ping_r.error().message.find("token_stale") != std::string::npos ||
                                       ping_r.error().message.find("instance") != std::string::npos;
                if (fatal_now || health_fail_streak >= 2) {
                    health_fail_streak = 0;
                    teardown_active_session(snap->daemon_gen, "native health probe failed: " + ping_r.error().message, true);
                    continue;
                }
            } else {
                health_fail_streak = 0;
            }
        }
        // P1-08 (Rule 6): closed-loop exponential-backoff self-healing of US halt coverage!
        if (need_halt_heal) {
            const InstanceLossCallback on_inst = [this](int dgen, const std::string& nid) {
                request_daemon_loss(dgen, "X-Shioaji-Instance changed during halt self-heal: " + nid);
            };
            const RequestFence f{snap, clock_.now_mono_ms() + 10'000, nullptr, nullptr};
            bootstrap_us_halts(f, on_inst);
        }
        // P1-09 + P2-05: throttle GAP_RECOVERY hints to avoid single-market sync storms (only authoritative sync clears).
        if (!sse_.poll_expired_gaps(now).empty()) {
            const ReportWatermark wm = sse_.report_gap_watermark();
            const bool new_wm = wm.sse_gen != last_gap_wm.sse_gen || wm.watermark != last_gap_wm.watermark;
            if (new_wm || last_gap_emit_mono == 0 || (now - last_gap_emit_mono) >= 15'000) {
                last_gap_wm = wm;
                last_gap_emit_mono = now;
                emit_event("evt.order",
                           FeedJson{{"session_id", snap->session_id}, {"state", "GAP_RECOVERY"}, {"event", FeedJson::object()}});
            }
        }
    }
}

}  // namespace gt::broker::native
