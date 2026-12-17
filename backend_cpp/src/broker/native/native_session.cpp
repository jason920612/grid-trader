// GridTrader route C - NativeShioajiTransport session open/close, trade subscriptions, SSE wiring, and US halt recovery.
#include "broker/native/native_transport.hpp"

#include "broker/shioaji_common.hpp"
#include "core/civil_time.hpp"
#include "core/crypto.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"

#include <algorithm>
#include <vector>

namespace gt::broker::native {
namespace {

AccountSelector parse_account_selector(const FeedJson& obj) {
    AccountSelector s;
    if (!field(obj, "broker_id").is_string() || !field(obj, "account_id").is_string()) return s;
    s.account_type = canonical_account_type(wire_str(field(obj, "account_type")));
    s.broker_id = wire_str(field(obj, "broker_id"));
    s.account_id = wire_str(field(obj, "account_id"));
    s.person_id = wire_str(field(obj, "person_id"));
    s.signed_flag = field(obj, "signed").is_boolean() && field(obj, "signed").get<bool>();
    return s;
}

}  // namespace

void NativeShioajiTransport::teardown_active_session(int expected_daemon_gen, const std::string& reason,
                                                     bool notify_restart) {
    const auto safe_reason = core::text::sanitize_sensitive_text(redact_url_diagnostics(reason));
    std::shared_ptr<const SessionSnapshot> dead_snap;
    int new_gen = 0;
    const bool on_sup = on_supervisor_thread();
    {
        std::unique_lock<std::mutex> lock(session_mu_, std::defer_lock);
        if (on_sup) {
            if (!lock.try_lock()) {
                // Avoid AB/BA deadlock when handle_session_open/close holds session_mu_ and waits on sup_tasks_.
                bool still_matches = false;
                {
                    const std::lock_guard<std::mutex> sl(state_.mu);
                    if (state_.active_snap &&
                        (expected_daemon_gen == 0 || state_.active_snap->daemon_gen == expected_daemon_gen)) {
                        state_.active_snap->invalidated->store(true, std::memory_order_release);
                        still_matches = true;
                    }
                    if (state_.pending_snap &&
                        (expected_daemon_gen == 0 || state_.pending_snap->daemon_gen == expected_daemon_gen)) {
                        state_.pending_snap->invalidated->store(true, std::memory_order_release);
                    }
                }
                if (still_matches && !stopping_.load(std::memory_order_acquire)) {
                    const std::lock_guard<std::mutex> lk(sup_mu_);
                    if (sup_accepting_) loss_queue_.push_back(LossNotice{expected_daemon_gen, safe_reason});
                }
                return;
            }
        } else {
            lock.lock();
        }
        {
            const std::lock_guard<std::mutex> sl(state_.mu);
            if (!state_.active_snap) return;
            if (expected_daemon_gen != 0 && state_.active_snap->daemon_gen != expected_daemon_gen) return;
            state_.active_snap->invalidated->store(true, std::memory_order_release);
            dead_snap = std::move(state_.active_snap);
            state_.sse_live = false;
            state_.s_baseline = false;
            state_.h_baseline = false;
            state_.s_health_ok = false;
            state_.h_health_ok = false;
            state_.halt_subscribed = false;
            state_.halt_coverage_ok = false;
            state_.halt_buffering = false;
            state_.halt_overflow = false;
            state_.halt_gap_pending_sse_confirm = false;
            state_.halt_gap_confirm_frame_seq = 0;
            state_.halt_last_seq = -1;
            state_.halt_last_gaps = -1;
            state_.halt_buffer.clear();
            state_.retained_us_halts = FeedJson::array();
            state_.halt_book.clear_all();
            state_.current_lease_epoch = 0;
            state_.subscriptions.clear();
            state_.alias_by_current.clear();
            // P1-07: advance public generation BEFORE releasing lock so no stale completion can pass!
            if (notify_restart) new_gen = generation_.fetch_add(1, std::memory_order_acq_rel) + 1;
        }
        sse_.stop();
        stop_proc_on_supervisor();
        if (!reason.empty()) {
            const std::lock_guard<std::mutex> lk(err_mu_);  // H3: leaf mutex (never lifecycle_mu_!)
            last_error_ = safe_reason;
        }
    }
    if (!dead_snap) return;
    emit_log("warn", "native daemon torn down: " + safe_reason);
    if (notify_restart && !stopping_.load(std::memory_order_acquire)) {
        emit_event("evt.session", FeedJson{
                                      {"kind", "sidecar_exit"},
                                      {"session_id", dead_snap->session_id},
                                      {"login_id", dead_snap->login_id},
                                      {"simulation", dead_snap->simulation},
                                      {"reason", safe_reason},
                                  });
        std::vector<std::function<void(int)>> rhandlers;
        {
            const std::lock_guard<std::mutex> lock(handlers_mu_);
            for (const auto& [k, fn] : restart_handlers_) {
                if (fn) rhandlers.push_back(fn);
            }
        }
        for (const auto& fn : rhandlers) {
            try {
                fn(new_gen);
            } catch (...) {
            }
        }
    }
}

RpcResult NativeShioajiTransport::handle_session_open(const FeedJson& params, int timeout_ms) {
    const std::lock_guard<std::mutex> lock(session_mu_);
    std::string api_key = std::string(core::text::py_strip(wire_str(field(params, "api_key"))));
    std::string secret_key = std::string(core::text::py_strip(wire_str(field(params, "secret_key"))));
    std::string ca_passwd = wire_str(field(params, "ca_passwd"));
    const core::crypto::WipeOnExit<std::string> wipe_ak(api_key), wipe_sk(secret_key), wipe_cp(ca_passwd);

    const bool sim = field(params, "simulation").is_boolean() ? field(params, "simulation").get<bool>() : true;
    const bool want_sim = (opt_.tier == SidecarTier::Sim);
    if (sim != want_sim) {
        return tl::unexpected(make_unsent_error("session.open", -32010,
                                                "simulation mode does not match transport tier", "TierMismatchError"));
    }
    if (api_key.empty() || secret_key.empty()) {
        return tl::unexpected(make_unsent_error("session.open", -32602, "missing api_key or secret_key", "ValueError"));
    }
    const std::string ca_path = wire_str(field(params, "ca_path"));
    const std::string person_id = wire_str(field(params, "person_id"));
    if (!sim && (ca_path.empty() || ca_passwd.empty())) {
        return tl::unexpected(make_unsent_error("session.open", -32013,
                                                "live session requires ca_path and ca_passwd", "CaActivationError"));
    }

    const std::string sid = compute_session_id(api_key, sim);
    const bool force = field(params, "force").is_boolean() && field(params, "force").get<bool>();
    const FeedJson& exp_v = field(params, "expect_login_id");
    std::int64_t expect_login = 0;
    if (!exp_v.is_null()) {
        const auto parsed_exp = strict_json_int64(exp_v);
        if (!parsed_exp || *parsed_exp < 0) {
            return tl::unexpected(make_unsent_error("session.open", -32602, "malformed expect_login_id", "ValueError"));
        }
        expect_login = *parsed_exp;
    }

    std::shared_ptr<const SessionSnapshot> existing;
    FeedJson retained_halts = FeedJson::array();
    bool existing_halt_cov = false;
    {
        const std::lock_guard<std::mutex> sl(state_.mu);
        existing = state_.active_snap;
        retained_halts = state_.retained_us_halts;
        existing_halt_cov = state_.halt_coverage_ok;
    }
    if (existing && !existing->invalidated->load(std::memory_order_acquire)) {
        // P0-03: refuse replacing another occupied session identity even with force=true!
        if (existing->session_id != sid) {
            return tl::unexpected(make_unsent_error("session.open", -32000,
                                                    "native tier runtime already occupied by another session identity"));
        }
        const bool ca_still_valid =
            existing->simulation || existing->ca_expire_utc_ms == 0 || clock_.now_utc_ms() < existing->ca_expire_utc_ms;
        const bool cas_already_renewed = force && expect_login > 0 && existing->login_id != expect_login;
        if ((!force || cas_already_renewed) && ca_still_valid) {
            std::int64_t new_lease = existing->lease_epoch;
            std::uint64_t existing_snap_gen = 0;
            std::uint64_t existing_pub_seq = 0;
            std::int64_t existing_wm = -1;
            {
                const std::lock_guard<std::mutex> sl(state_.mu);
                // H6 + R11-17: bump current_lease_epoch AND capture monotonic publish_seq on reuse!
                if (state_.active_snap == existing) {
                    new_lease = ++state_.next_lease_epoch;
                    state_.current_lease_epoch = new_lease;
                    existing_snap_gen = state_.halt_snapshot_gen;
                    existing_pub_seq = state_.halt_publish_seq;
                    existing_wm = state_.halt_last_seq;
                    retained_halts = state_.retained_us_halts;
                    existing_halt_cov = state_.halt_coverage_ok;
                }
            }
            FeedJson out{
                {"session_id", sid},
                {"reused", true},
                {"relogin", false},
                {"login_id", existing->login_id},
                {"lease_epoch", new_lease},
                {"transport_gen", generation_.load(std::memory_order_acquire)},
                {"simulation", sim},
                {"accounts", existing->accounts},
                {"stock_account", existing->stock_account},
                {"us_account", existing->us_account},
                {"us_halts", retained_halts},
                {"halt_coverage_ok", existing_halt_cov},
                {"halt_snapshot_gen", static_cast<std::int64_t>(existing_snap_gen)},
                {"publish_seq", static_cast<std::int64_t>(existing_pub_seq)},
            };
            if (existing_wm >= 0) out["watermark_seq"] = existing_wm;
            return out;
        }
    }

    const bool is_relogin = ever_opened_ && (existing != nullptr);
    const bool same_sid = [&]() {
        const std::lock_guard<std::mutex> sl(state_.mu);
        return state_.last_session_id == sid;
    }();

    int open_gen = generation_.load(std::memory_order_acquire);
    // Tear down any previous daemon cleanly BEFORE starting the new candidate (never publish half-initialized state!).
    if (existing) {
        existing->invalidated->store(true, std::memory_order_release);
        // P2-04: drain active Order-lane mutations before destroying shared daemon!
        (void)scheduler_.wait_lane_idle(NativeLane::Order, 3'000);
        // P1-07 + H5: bump public generation on forced replacement and return open_gen so caller does not self-reject!
        open_gen = generation_.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    sse_.stop();
    stop_proc_on_supervisor();
    {
        const std::lock_guard<std::mutex> sl(state_.mu);
        state_.active_snap.reset();
        state_.pending_snap.reset();
        state_.current_lease_epoch = 0;
        state_.sse_live = false;
        state_.s_baseline = false;
        state_.h_baseline = false;
        state_.s_health_ok = false;
        state_.h_health_ok = false;
        state_.halt_subscribed = false;
        state_.halt_coverage_ok = false;
        state_.halt_overflow = false;
        state_.halt_gap_pending_sse_confirm = false;
        state_.halt_gap_confirm_frame_seq = 0;
        state_.halt_last_seq = -1;
        state_.halt_last_gaps = -1;
        state_.retained_us_halts = FeedJson::array();
        state_.halt_book.clear_all();
        state_.subscriptions.clear();
        state_.alias_by_current.clear();
        if (!same_sid) {
            state_.trades_by_alias.clear();
            state_.archived_trades_by_day.clear();
            state_.contracts.clear();
        }
        // R11-17: keep state_.halt_publish_seq strictly monotonic across relogins (never reset to 0!)
    }

    // P1-12: if forced relogin tore down a shared session and the replacement subsequently fails, notify peer markets!
    auto notify_relogin_down = [&]() {
        if (!existing) return;
        std::uint64_t down_pub_seq = 0;
        {
            const std::lock_guard<std::mutex> sl(state_.mu);
            down_pub_seq = ++state_.halt_publish_seq;
        }
        emit_event("evt.session", FeedJson{
                                      {"kind", "session_down"},
                                      {"session_id", existing->session_id},
                                      {"login_id", existing->login_id},
                                      {"simulation", existing->simulation},
                                      {"reason", "relogin_failed"},
                                  });
        if (existing->h_acct.valid()) {
            emit_event("evt.halt", FeedJson{{"session_id", existing->session_id}, {"login_id", existing->login_id},
                                            {"region", "US"}, {"scope", "coverage"}, {"halt_coverage_ok", false},
                                            {"publish_seq", static_cast<std::int64_t>(down_pub_seq)}});
        }
    };

    NativeProcessStarted started;
    if (!opt_.base_url_override.empty()) {
        started.endpoint.use_uds = false;
        started.endpoint.base_url = opt_.base_url_override;
        started.endpoint.auth_header = "Bearer " + api_key + ":" + secret_key;
        NativeHttpRequest info_req;
        info_req.method = "GET";
        info_req.path = "/api/v1/info";
        info_req.timeout_ms = std::min(std::max(timeout_ms, 3'000), 10'000);
        info_req.require_auth = false;
        const NativeHttpResponse info_resp = perform_native_http(started.endpoint, info_req);
        if (!info_resp.transport_ok || info_resp.http_status != 200) {
            core::crypto::secure_zero(started.endpoint.auth_header);
            notify_relogin_down();
            return tl::unexpected(map_native_http_error("session.open", false, info_resp, ""));
        }
        const auto info_j = parse_native_json(info_resp.body);
        if (!info_j || !info_j->is_object()) {
            core::crypto::secure_zero(started.endpoint.auth_header);
            notify_relogin_down();
            return tl::unexpected(make_unsent_error("session.open", -32000, "malformed /api/v1/info JSON"));
        }
        const FeedJson& sim_v = field(*info_j, "simulation");
        if (!sim_v.is_boolean() || sim_v.get<bool>() != want_sim) {
            core::crypto::secure_zero(started.endpoint.auth_header);
            notify_relogin_down();
            return tl::unexpected(make_unsent_error("session.open", -32010, "server simulation mode mismatch", "TierMismatchError"));
        }
        const std::string ver = wire_str(field(*info_j, "version"));
        if (!is_supported_shioaji_version(ver)) {
            core::crypto::secure_zero(started.endpoint.auth_header);
            notify_relogin_down();
            return tl::unexpected(make_unsent_error("session.open", -32000, "unsupported server version: " + ver));
        }
        const std::string body_inst = wire_str(field(*info_j, "instance_id"));
        if (body_inst.empty() || body_inst.size() > 128 || info_resp.instance_header_count != 1 ||
            info_resp.instance_id != body_inst) {
            core::crypto::secure_zero(started.endpoint.auth_header);
            notify_relogin_down();
            return tl::unexpected(make_unsent_error("session.open", -32000, "/info missing or disagreed X-Shioaji-Instance"));
        }
        started.instance_id = body_inst;
        started.server_version = ver;
        started.simulation = want_sim;
        const FeedJson& ah = field(*info_j, "agent_harness");
        started.agent_harness_enabled = ah.is_object() && field(ah, "enabled").is_boolean() && field(ah, "enabled").get<bool>();

        NativeHttpRequest h_req;
        h_req.method = "GET";
        h_req.path = "/api/v1/health";
        h_req.timeout_ms = 5'000;
        h_req.require_auth = false;
        const NativeHttpResponse h_resp = perform_native_http(started.endpoint, h_req);
        if (!h_resp.transport_ok || h_resp.http_status != 200 || h_resp.instance_header_count != 1 ||
            h_resp.instance_id != body_inst) {
            core::crypto::secure_zero(started.endpoint.auth_header);
            notify_relogin_down();
            return tl::unexpected(make_unsent_error("session.open", -32000, "/health probe or instance identity failed"));
        }
        const auto hj = parse_native_json(h_resp.body);
        const bool h_body_inst_ok =
            hj && hj->is_object() &&
            (field(*hj, "instance_id").is_null() || wire_str(field(*hj, "instance_id")) == body_inst);
        const bool ts_bad =
            !hj || !hj->is_object() ||
            (!field(*hj, "token_stale").is_null() && !field(*hj, "token_stale").is_boolean()) ||
            (field(*hj, "token_stale").is_boolean() && field(*hj, "token_stale").get<bool>());
        if (!h_body_inst_ok || core::text::ascii_lower(wire_str(field(*hj, "status"))) != "healthy" || ts_bad) {
            core::crypto::secure_zero(started.endpoint.auth_header);
            notify_relogin_down();
            return tl::unexpected(make_unsent_error("session.open", -32000, "daemon /health not healthy or token_stale"));
        }
        started.health = *hj;
    } else {
        NativeProcessConfig pcfg;
        pcfg.tier = opt_.tier;
        pcfg.shioaji_bin = opt_.shioaji_bin;
        pcfg.runtime_dir = opt_.runtime_dir;
        pcfg.log_dir = opt_.log_dir;
        pcfg.session_tag = sid.substr(0, 16);
        pcfg.api_key = api_key;
        pcfg.secret_key = secret_key;
        if (!sim) {
            pcfg.ca_path = ca_path;
            pcfg.ca_passwd = ca_passwd;
        }
        pcfg.ready_timeout_ms = std::min(std::max(opt_.ready_timeout_ms, 10'000), std::max(timeout_ms, 15'000));
        // P1-10: spawn strictly ON supervisor_thread_ so Linux PR_SET_PDEATHSIG never fires when reconnect_thread_ exits!
        auto sp = spawn_on_supervisor(std::move(pcfg));
        if (!sp) {
            notify_relogin_down();
            return tl::unexpected(make_unsent_error("session.open", -32000, sp.error()));
        }
        started = std::move(*sp);
    }

    auto abort_bootstrap = [&](RpcError err) -> RpcResult {
        {
            const std::lock_guard<std::mutex> sl(state_.mu);
            if (state_.pending_snap) state_.pending_snap->invalidated->store(true, std::memory_order_release);
            state_.pending_snap.reset();
        }
        sse_.stop();
        stop_proc_on_supervisor();
        notify_relogin_down();
        return tl::unexpected(std::move(err));
    };

    if (!sim && field(started.health, "ca_expired").is_boolean() && field(started.health, "ca_expired").get<bool>()) {
        return abort_bootstrap(make_unsent_error("session.open", -32013, "永豐 CA 憑證已過期（health.ca_expired=true）",
                                                 "CaExpiredError"));
    }

    // Build UNPUBLISHED candidate SessionSnapshot (P0-01 + P0-03: no on_inst deadlock & zero premature publication!).
    auto cand = std::make_shared<SessionSnapshot>();
    {
        const std::lock_guard<std::mutex> sl(state_.mu);
        cand->login_id = ++state_.next_login_id;
        cand->lease_epoch = ++state_.next_lease_epoch;
        cand->daemon_gen = ++state_.next_daemon_gen;
        state_.pending_snap = cand;
    }
    cand->session_id = sid;
    cand->simulation = sim;
    cand->agent_harness_enabled = started.agent_harness_enabled;
    cand->endpoint = std::move(started.endpoint);
    cand->instance_id = std::move(started.instance_id);
    cand->server_version = std::move(started.server_version);

    const RequestFence boot_fence{cand, clock_.now_mono_ms() + std::max(timeout_ms, 15'000), nullptr, nullptr};
    const InstanceLossCallback boot_on_inst = [this, cand](int dgen, const std::string& nid) {
        cand->invalidated->store(true, std::memory_order_release);
        request_daemon_loss(dgen, "X-Shioaji-Instance changed during bootstrap: " + nid);
    };

    const auto accts_r =
        native_json_rpc(boot_fence, clock_, "session.open", "GET", "/api/v1/auth/accounts", std::nullopt, false, boot_on_inst);
    if (!accts_r || !accts_r->is_array()) {
        return abort_bootstrap(accts_r ? make_unsent_error("session.open", -32000, "/auth/accounts did not return array")
                                       : accts_r.error());
    }

    std::set<std::pair<std::string, std::string>> signed_s, signed_h;
    cand->accounts = *accts_r;
    for (FeedJson& row : cand->accounts) {
        if (!row.is_object()) continue;
        const AccountSelector sel = parse_account_selector(row);
        if (!sel.valid()) continue;
        row["account_type"] = sel.account_type;
        if (sel.account_type == "S") {
            if (sel.signed_flag) signed_s.emplace(sel.broker_id, sel.account_id);
            if (cand->stock_account.is_null() || (!cand->s_acct.signed_flag && sel.signed_flag)) {
                cand->stock_account = row;
                if (sim || sel.signed_flag) cand->s_acct = sel;
            }
        } else if (sel.account_type == "H") {
            if (sel.signed_flag) signed_h.emplace(sel.broker_id, sel.account_id);
            if (cand->us_account.is_null() || (!cand->h_acct.signed_flag && sel.signed_flag)) {
                cand->us_account = row;
                if (sim || sel.signed_flag) cand->h_acct = sel;
            }
        }
    }

    // P1-06 + P2-20 (Rule 8): isolate multi-signed ambiguity per market so multiple TW sub-accounts never block
    // an unambiguous US H account (and vice versa); refuse session ONLY if BOTH markets have no unambiguous signed acct.
    if (!sim) {
        if (signed_s.size() > 1) {
            cand->s_acct = {};
            cand->stock_account = nullptr;
        }
        if (signed_h.size() > 1) {
            cand->h_acct = {};
            cand->us_account = nullptr;
        }
        if (!cand->s_acct.valid() && !cand->h_acct.valid()) {
            return abort_bootstrap(make_unsent_error("session.open", -32001,
                                                     "live accounts missing signed=true or ambiguous multiple accounts",
                                                     "AuthError"));
        }
        const std::string pid =
            !person_id.empty() ? person_id : (!cand->s_acct.person_id.empty() ? cand->s_acct.person_id : cand->h_acct.person_id);
        if (pid.empty()) {
            return abort_bootstrap(
                make_unsent_error("session.open", -32013, "live session missing person_id for CA verification", "CaActivationError"));
        }
        const auto ca_r = native_json_rpc(boot_fence, clock_, "session.open", "GET",
                                          "/api/v1/auth/ca_expiretime?person_id=" + url_encode(pid), std::nullopt, false,
                                          boot_on_inst);
        if (!ca_r || !ca_r->is_object()) {
            return abort_bootstrap(make_unsent_error("session.open", -32013, "無法驗證實盤 CA 憑證效期", "CaActivationError"));
        }
        const std::string ret_pid = wire_str(field(*ca_r, "person_id"));
        const std::string exp_s = wire_str(field(*ca_r, "expire_time"));
        const auto exp_ms = core::parse_iso8601_utc_ms(exp_s, core::NaiveTz::Taipei);
        if ((!ret_pid.empty() && ret_pid != pid) || !exp_ms || *exp_ms <= clock_.now_utc_ms()) {
            return abort_bootstrap(
                make_unsent_error("session.open", -32013, "實盤 CA 憑證無效或已過期", "CaExpiredError"));
        }
        cand->ca_expire_utc_ms = *exp_ms;
    }

    if (const auto sub_res = ensure_trade_subscriptions(boot_fence, boot_on_inst); !sub_res) {
        return abort_bootstrap(sub_res.error());
    }
    if (stopping_.load(std::memory_order_acquire)) {
        return abort_bootstrap(make_unsent_error("session.open", -32000, "native transport stopping"));
    }

    start_sse_for(cand);
    // Wait for SSE HTTP 200 readiness so live halt events buffer BEFORE /stream/us_halts snapshot (P0-10, NEW-P0-02).
    bool sse_ready = false;
    for (int i = 0; i < 150; ++i) {
        {
            const std::lock_guard<std::mutex> sl(state_.mu);
            sse_ready = state_.sse_live;
        }
        if (sse_ready || cand->invalidated->load(std::memory_order_acquire) || stopping_.load(std::memory_order_acquire)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!sse_ready || cand->invalidated->load(std::memory_order_acquire) || stopping_.load(std::memory_order_acquire)) {
        return abort_bootstrap(
            make_unsent_error("session.open", -32000, "SSE stream failed to establish or instance changed during bootstrap"));
    }
    if (cand->h_acct.valid()) bootstrap_us_halts(boot_fence, boot_on_inst);

    // Final generation, stream, stopping and invalidation check immediately BEFORE publishing (NEW-P0-02, H2, H5, AG-P2-02)!
    FeedJson out_halts = FeedJson::array();
    bool out_halt_cov = false;
    std::uint64_t out_snap_gen = 0;
    std::uint64_t out_pub_seq = 0;
    std::int64_t out_halt_wm = -1;
    bool published = false;
    {
        const std::lock_guard<std::mutex> sl(state_.mu);
        if (stopping_.load(std::memory_order_acquire) || cand->invalidated->load(std::memory_order_acquire) || !state_.sse_live ||
            generation_.load(std::memory_order_acquire) != open_gen) {
            state_.pending_snap.reset();
        } else {
            state_.active_snap = cand;
            state_.current_lease_epoch = cand->lease_epoch;
            state_.pending_snap.reset();
            state_.last_session_id = sid;
            out_halts = state_.retained_us_halts;
            out_halt_cov = state_.halt_coverage_ok;
            out_snap_gen = state_.halt_snapshot_gen;
            if (state_.halt_publish_seq == 0) ++state_.halt_publish_seq;
            out_pub_seq = state_.halt_publish_seq;
            out_halt_wm = state_.halt_last_seq;
            published = true;
        }
    }
    // H2: abort_bootstrap MUST run strictly OUTSIDE state_.mu (non-recursive std::mutex)!
    if (!published) {
        return abort_bootstrap(
            make_unsent_error("session.open", -32000, "candidate invalidated before session publication"));
    }
    ever_opened_ = true;

    // R6-RT-P1-02: attach authoritative US halt snapshot to evt.session(relogin/opened) so a live shared-session US
    // peer handling on_streams_lost() atomically re-applies the fresh halts instead of wiping halt_book_ empty!
    FeedJson session_ev{
        {"kind", is_relogin ? "relogin" : "opened"},
        {"session_id", sid},
        {"login_id", cand->login_id},
        {"lease_epoch", cand->lease_epoch},
        {"simulation", sim},
        {"stock_account", cand->stock_account},
        {"us_account", cand->us_account},
        {"us_halts", out_halts},
        {"halt_coverage_ok", out_halt_cov},
        {"halt_snapshot_gen", static_cast<std::int64_t>(out_snap_gen)},
        {"publish_seq", static_cast<std::int64_t>(out_pub_seq)},
    };
    if (out_halt_wm >= 0) session_ev["watermark_seq"] = out_halt_wm;
    emit_event("evt.session", std::move(session_ev));

    FeedJson open_res{
        {"session_id", sid},
        {"reused", false},
        {"relogin", is_relogin},
        {"login_id", cand->login_id},
        {"lease_epoch", cand->lease_epoch},
        {"transport_gen", open_gen},
        {"simulation", sim},
        {"accounts", cand->accounts},
        {"stock_account", cand->stock_account},
        {"us_account", cand->us_account},
        {"us_halts", std::move(out_halts)},
        {"halt_coverage_ok", out_halt_cov},
        {"halt_snapshot_gen", static_cast<std::int64_t>(out_snap_gen)},
        {"publish_seq", static_cast<std::int64_t>(out_pub_seq)},
    };
    if (out_halt_wm >= 0) open_res["watermark_seq"] = out_halt_wm;
    return open_res;
}

RpcResult NativeShioajiTransport::handle_session_close(const FeedJson& params) {
    const std::string req_sid = wire_str(field(params, "session_id"));
    if (req_sid.empty()) {
        return tl::unexpected(make_unsent_error("session.close", -32602, "session.close requires session_id", "ValueError"));
    }
    const FeedJson& exp_v = field(params, "expect_login_id");
    std::optional<std::int64_t> expect_login;
    if (!exp_v.is_null()) {
        expect_login = strict_json_int64(exp_v);
        if (!expect_login || *expect_login <= 0) {
            return tl::unexpected(make_unsent_error("session.close", -32602, "malformed expect_login_id", "ValueError"));
        }
    }
    const FeedJson& exp_lease_v = field(params, "expect_lease_epoch");
    std::optional<std::int64_t> expect_lease;
    if (!exp_lease_v.is_null()) {
        expect_lease = strict_json_int64(exp_lease_v);
        if (!expect_lease || *expect_lease <= 0) {
            return tl::unexpected(make_unsent_error("session.close", -32602, "malformed expect_lease_epoch", "ValueError"));
        }
    }
    std::shared_ptr<const SessionSnapshot> closed_snap;
    {
        const std::lock_guard<std::mutex> lock(session_mu_);
        {
            const std::lock_guard<std::mutex> sl(state_.mu);
            if (!state_.active_snap || state_.active_snap->session_id != req_sid) {
                return FeedJson{{"ok", true}, {"session_id", req_sid}, {"skipped", true}};
            }
            if (expect_login && state_.active_snap->login_id != *expect_login) {
                return FeedJson{{"ok", true}, {"session_id", req_sid}, {"skipped", true}};
            }
            if (expect_lease && state_.current_lease_epoch != *expect_lease) {
                return FeedJson{{"ok", true}, {"session_id", req_sid}, {"skipped", true}};
            }
            state_.active_snap->invalidated->store(true, std::memory_order_release);
            closed_snap = std::move(state_.active_snap);
            state_.current_lease_epoch = 0;
            state_.sse_live = false;
            state_.s_baseline = false;
            state_.h_baseline = false;
            state_.s_health_ok = false;
            state_.h_health_ok = false;
            state_.halt_subscribed = false;
            state_.halt_coverage_ok = false;
            state_.halt_overflow = false;
            state_.halt_gap_pending_sse_confirm = false;
            state_.halt_gap_confirm_frame_seq = 0;
            state_.halt_last_seq = -1;
            state_.halt_last_gaps = -1;
            state_.retained_us_halts = FeedJson::array();
            state_.halt_book.clear_all();
            state_.subscriptions.clear();
            state_.alias_by_current.clear();
        }
        sse_.stop();
        stop_proc_on_supervisor();
    }
    if (closed_snap) {
        emit_event("evt.session", FeedJson{
                                      {"kind", "closed"},
                                      {"session_id", closed_snap->session_id},
                                      {"login_id", closed_snap->login_id},
                                      {"simulation", closed_snap->simulation},
                                  });
    }
    return FeedJson{{"ok", true}, {"session_id", req_sid}, {"skipped", false}};
}

}  // namespace gt::broker::native
