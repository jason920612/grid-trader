// GridTrader route C - NativeShioajiTransport trade subscriptions, SSE wiring, and epoch-fenced US halt recovery.
#include "broker/native/native_transport.hpp"

#include "broker/shioaji_common.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"

#include <algorithm>
#include <vector>

namespace gt::broker::native {
namespace {

bool health_is_explicitly_healthy(const FeedJson& h) {
    if (!h.is_object()) return false;
    if (core::text::ascii_lower(wire_str(field(h, "state"))) != "healthy") return false;
    const FeedJson& reasons = field(h, "reasons");
    // P1-09: require explicit empty array for reasons (missing or malformed reasons is NOT healthy).
    return reasons.is_array() && reasons.empty();
}

bool valid_halt_snapshot_row(const FeedJson& h) {
    if (!h.is_object()) return false;
    const std::string scope = core::text::ascii_lower(core::text::py_strip(wire_str(field(h, "scope"))));
    const std::string code = wire_str(field(h, "code"));
    const std::string ex = wire_str(field(h, "exchange"));
    if (!field(h, "tradable_status").is_null()) {
        const auto ts = strict_json_int64(field(h, "tradable_status"));
        if (!ts || *ts < 0 || *ts > 3) return false;
    }
    if (!field(h, "instr_status").is_null()) {
        const auto is = strict_json_int64(field(h, "instr_status"));
        if (!is || *is < 0) return false;
    }
    if (!field(h, "seq").is_null()) {
        const auto s = strict_json_int64(field(h, "seq"));
        if (!s || *s < 0) return false;
    }
    if (scope == "market") return true;
    if (scope == "exchange") return !ex.empty();
    return scope == "symbol" && !code.empty();
}

FeedJson make_halt_event_json(const std::string& sid, const FeedJson& h) {
    const auto ts = strict_json_int64(field(h, "tradable_status"));
    const auto is = strict_json_int64(field(h, "instr_status"));
    const bool halted = (!ts && !is) || (ts && (*ts == 2 || *ts == 3)) || (is && (*is == 20 || *is == 27));
    FeedJson ev = FeedJson::object();
    ev["session_id"] = sid;
    ev["region"] = "US";
    ev["scope"] = wire_str(field(h, "scope"));
    ev["exchange"] = wire_str(field(h, "exchange"));
    ev["code"] = wire_str(field(h, "code"));
    ev["is_halted"] = halted;
    if (ts) ev["tradable_status"] = *ts;
    if (const auto hr = strict_json_int64(field(h, "halt_reason"))) ev["halt_reason"] = *hr;
    if (is) ev["instr_status"] = *is;
    if (const auto seq = strict_json_int64(field(h, "seq"))) ev["seq"] = *seq;
    return ev;
}

}  // namespace

tl::expected<void, RpcError> NativeShioajiTransport::ensure_trade_subscriptions(const RequestFence& fence,
                                                                                InstanceLossCallback on_inst) {
    std::vector<AccountSelector> accts;
    if (fence.snap->s_acct.valid()) accts.push_back(fence.snap->s_acct);
    if (fence.snap->h_acct.valid()) accts.push_back(fence.snap->h_acct);

    // ADR 0003 + P1-09: require explicit state=="Healthy" + empty reasons[] to skip subscribe_trade; verify ownership!
    for (const AccountSelector& acct : accts) {
        const auto h =
            native_json_rpc(fence, clock_, "order.trade_cache_health", "POST", "/api/v1/order/trade_cache_health",
                            acct.to_json(), false, on_inst);
        if (h && health_is_explicitly_healthy(*h)) {
            const std::lock_guard<std::mutex> sl(state_.mu);
            if (canonical_account_type(acct.account_type) == "H") state_.h_health_ok = true;
            else state_.s_health_ok = true;
            continue;
        }
        const auto sub = native_json_rpc(fence, clock_, "session.open", "POST", "/api/v1/auth/subscribe_trade",
                                         acct.to_json(), false, on_inst);
        if (!sub) return tl::unexpected(sub.error());
        if (!sub->is_object() || !field(*sub, "subscribe_trade").is_boolean() ||
            !field(*sub, "subscribe_trade").get<bool>()) {
            return tl::unexpected(make_unsent_error("session.open", -32000,
                                                    "subscribe_trade did not confirm true for " + acct.account_type));
        }
        const std::string ret_at = canonical_account_type(wire_str(field(*sub, "account_type")));
        const std::string ret_bid = wire_str(field(*sub, "broker_id"));
        const std::string ret_aid = wire_str(field(*sub, "account_id"));
        if ((!ret_at.empty() && ret_at != canonical_account_type(acct.account_type)) || (!ret_bid.empty() && ret_bid != acct.broker_id) ||
            (!ret_aid.empty() && ret_aid != acct.account_id)) {
            return tl::unexpected(
                make_unsent_error("session.open", -32000, "subscribe_trade acknowledged mismatched account"));
        }
    }
    return {};
}

void NativeShioajiTransport::bootstrap_us_halts(const RequestFence& fence, InstanceLossCallback on_inst) {
    if (!fence.snap || !fence.snap->h_acct.valid() || fence.aborted()) return;
    // NEW-P0-03 + P1-10: serialize halt bootstrap & fence by monotonic epoch so concurrent callers never erase evidence!
    const std::lock_guard<std::mutex> boot_lk(state_.halt_boot_mu);
    if (fence.aborted()) return;
    std::uint64_t my_epoch = 0;
    std::uint64_t ov_gen0 = 0;
    {
        const std::lock_guard<std::mutex> sl(state_.mu);
        my_epoch = ++state_.halt_boot_epoch;
        ov_gen0 = state_.halt_overflow_gen;
        state_.halt_buffering = true;
        state_.halt_overflow = false;
        state_.halt_resync_queued = false;
        state_.halt_resync_pending_after_boot = false;
        state_.halt_buffer.clear();
        state_.halt_coverage_ok = false;
        state_.retained_us_halts = FeedJson::array();
    }
    const auto sub = native_json_rpc(fence, clock_, "session.open", "POST", "/api/v1/stream/subscribe/halt_stk_us",
                                     FeedJson::object(), false, on_inst);
    const bool sub_ack = sub && sub->is_object() &&
                         ((field(*sub, "success").is_boolean() && field(*sub, "success").get<bool>()) ||
                          (field(*sub, "subscribed").is_boolean() && field(*sub, "subscribed").get<bool>()));
    if (!sub_ack || fence.aborted()) {
        std::uint64_t fail_pub_seq = 0;
        bool should_emit = false;
        {
            const std::lock_guard<std::mutex> sl(state_.mu);
            if (state_.halt_boot_epoch == my_epoch) {
                state_.halt_buffering = false;
                state_.halt_buffer.clear();
                state_.halt_coverage_ok = false;
                state_.halt_retry_after_mono = clock_.now_mono_ms() + state_.halt_retry_backoff_ms;
                state_.halt_retry_backoff_ms = std::min(state_.halt_retry_backoff_ms * 2, 30'000);
                // R11-17 + NEW-R11-P1-2: suppress emission when fenced/aborted; otherwise bump monotonic publish_seq!
                if (!fence.aborted()) {
                    fail_pub_seq = ++state_.halt_publish_seq;
                    should_emit = true;
                }
            }
        }
        if (should_emit) {
            emit_event("evt.halt", FeedJson{{"session_id", fence.snap->session_id}, {"login_id", fence.snap->login_id},
                                            {"region", "US"}, {"scope", "coverage"},
                                            {"publish_seq", static_cast<std::int64_t>(fail_pub_seq)},
                                            {"halt_coverage_ok", false}});
        }
        return;
    }
    const auto book =
        native_json_rpc(fence, clock_, "session.open", "GET", "/api/v1/stream/us_halts", std::nullopt, false, on_inst);
    FeedJson full_snap = FeedJson::array();
    std::uint64_t snap_gen = 0;
    std::int64_t snap_watermark = -1;
    bool replace_snapshot = false;
    bool final_cov = false;
    std::uint64_t pub_seq = 0;
    {
        const std::lock_guard<std::mutex> sl(state_.mu);
        if (fence.aborted() || state_.halt_boot_epoch != my_epoch) {
            state_.halt_buffering = false;
            return;
        }
        state_.halt_subscribed = true;
        std::int64_t watermark = -1;
        bool cov_ok = false;
        UsHaltBook next_book;
        state_.halt_book.copy_exchanges_to(next_book);
        FeedJson next_retained = FeedJson::array();
        std::int64_t next_last_seq = state_.halt_last_seq;
        // R9-08: reject GET snapshot if ANY SSE frame overflow or buffer overflow occurred while GET was in flight!
        const bool pre_commit_overflow = state_.halt_overflow || (state_.halt_overflow_gen != ov_gen0);
        if (book && book->is_object() && !pre_commit_overflow) {
            const bool subbed = field(*book, "subscribed").is_boolean() && field(*book, "subscribed").get<bool>();
            const auto last_seq = strict_json_int64(field(*book, "last_seq"));
            const auto gaps = strict_json_int64(field(*book, "gaps"));
            const auto ignored = strict_json_int64(field(*book, "ignored"));
            const FeedJson& halts = field(*book, "halts");
            // H10 + R7-13: once a positive watermark exists in this login_id, zero/missing/negative or smaller
            // last_seq is a watermark regression and MUST NEVER overwrite the authoritative halt_book!
            const bool seq_regressed =
                state_.halt_last_seq > 0 && (!last_seq || *last_seq <= 0 || *last_seq < state_.halt_last_seq);
            if (subbed && last_seq && *last_seq >= 0 && !seq_regressed && gaps && *gaps >= 0 && ignored && *ignored >= 0 &&
                halts.is_array()) {
                const std::uint64_t sse_frames = sse_.valid_frame_count();
                const bool gap_increased = (state_.halt_last_gaps < 0) ? (*gaps > 0) : (*gaps > state_.halt_last_gaps);
                bool no_new_gap = false;
                if (gap_increased) {
                    state_.halt_gap_pending_sse_confirm = true;
                    state_.halt_gap_confirm_frame_seq = sse_frames;
                    no_new_gap = false;
                } else if (*gaps == 0) {
                    state_.halt_gap_pending_sse_confirm = false;
                    no_new_gap = true;
                } else if (state_.halt_gap_pending_sse_confirm) {
                    if (sse_frames > state_.halt_gap_confirm_frame_seq) {
                        state_.halt_gap_pending_sse_confirm = false;
                        no_new_gap = true;
                    } else {
                        no_new_gap = false;
                    }
                } else {
                    no_new_gap = (*gaps == state_.halt_last_gaps);
                }
                state_.halt_last_gaps = *gaps;
                // R8-09 + P1-08: preserve confirmed last_seq == 0 as 0 when ignored == 0 (dropping seq=1 triggers gap!);
                // when last_seq == 0 && ignored > 0 (global seq advanced by ignored events), keep -1 for baseline!
                watermark = *last_seq;
                next_last_seq = (*last_seq == 0 && *ignored > 0) ? -1 : *last_seq;
                cov_ok = no_new_gap;
                bool rows_valid = true;
                for (const FeedJson& h : halts) {
                    if (!valid_halt_snapshot_row(h) || next_retained.size() >= NativeSessionState::kMaxHaltBuffer) {
                        cov_ok = false;
                        rows_valid = false;
                        break;
                    }
                    FeedJson ev = make_halt_event_json(fence.snap->session_id, h);
                    const bool is_h = !field(ev, "is_halted").is_boolean() || field(ev, "is_halted").get<bool>();
                    (void)next_book.apply_event(wire_str(field(ev, "scope")), wire_str(field(ev, "exchange")),
                                                wire_str(field(ev, "code")), is_h, strict_json_int64(field(ev, "seq")));
                    next_retained.push_back(std::move(ev));
                }
                if (rows_valid) replace_snapshot = true;
            }
        }
        // Apply buffered live halts sorted by ascending seq into target book (atomic swap when replace_snapshot!).
        std::vector<BufferedHalt> buf(state_.halt_buffer.begin(), state_.halt_buffer.end());
        state_.halt_buffer.clear();
        state_.halt_buffering = false;
        std::sort(buf.begin(), buf.end(), [](const BufferedHalt& a, const BufferedHalt& b) {
            return a.seq.value_or(-1) < b.seq.value_or(-1);
        });
        UsHaltBook& tgt_book = replace_snapshot ? next_book : state_.halt_book;
        FeedJson& tgt_retained = replace_snapshot ? next_retained : state_.retained_us_halts;
        std::int64_t& tgt_seq = replace_snapshot ? next_last_seq : state_.halt_last_seq;
        for (const BufferedHalt& bh : buf) {
            if (bh.malformed || !bh.seq) {
                cov_ok = false;
                const bool is_h = !field(bh.params, "is_halted").is_boolean() || field(bh.params, "is_halted").get<bool>();
                (void)tgt_book.apply_event(wire_str(field(bh.params, "scope")), wire_str(field(bh.params, "exchange")),
                                           wire_str(field(bh.params, "code")), is_h, std::nullopt);
                if (tgt_retained.size() < NativeSessionState::kMaxHaltBuffer) tgt_retained.push_back(bh.params);
                continue;
            }
            if (watermark > 0 && *bh.seq <= watermark) continue;
            if (tgt_seq >= 0) {
                if (*bh.seq <= tgt_seq) continue;
                if (*bh.seq != tgt_seq + 1) cov_ok = false;
            }
            tgt_seq = *bh.seq;
            const bool is_h = !field(bh.params, "is_halted").is_boolean() || field(bh.params, "is_halted").get<bool>();
            (void)tgt_book.apply_event(wire_str(field(bh.params, "scope")), wire_str(field(bh.params, "exchange")),
                                       wire_str(field(bh.params, "code")), is_h, bh.seq);
            if (tgt_retained.size() >= NativeSessionState::kMaxHaltBuffer) {
                cov_ok = false;
                state_.halt_overflow = true;
            } else {
                tgt_retained.push_back(bh.params);
            }
        }
        const bool commit_overflow = state_.halt_overflow || (state_.halt_overflow_gen != ov_gen0);
        if (replace_snapshot && !commit_overflow) {
            state_.halt_book = std::move(next_book);
            state_.retained_us_halts = std::move(next_retained);
            state_.halt_last_seq = next_last_seq;
        }
        state_.halt_coverage_ok = cov_ok && state_.sse_live && !commit_overflow;
        final_cov = state_.halt_coverage_ok;
        if (replace_snapshot && !commit_overflow) {
            snap_gen = ++state_.halt_snapshot_gen;
            snap_watermark = state_.halt_last_seq;
            full_snap = state_.retained_us_halts;
        }
        // R10-10: capture unified monotonic publish_seq inside state_.mu so out-of-order emissions are dropped!
        pub_seq = ++state_.halt_publish_seq;
        const bool resync_again = state_.halt_resync_pending_after_boot;
        state_.halt_resync_pending_after_boot = false;
        if (final_cov && !resync_again) {
            state_.halt_retry_backoff_ms = 2'000;
            state_.halt_retry_after_mono = 0;
        } else {
            state_.halt_retry_after_mono = clock_.now_mono_ms() + (resync_again ? 2'000 : state_.halt_retry_backoff_ms);
            if (!resync_again) state_.halt_retry_backoff_ms = std::min(state_.halt_retry_backoff_ms * 2, 30'000);
        }
    }
    // P1-04 + R6-RT-P1-02 + R10-10: emit authoritative full-replacement halt snapshot with publish_seq + watermark_seq!
    if (replace_snapshot && snap_gen > 0) {
        FeedJson ev{{"session_id", fence.snap->session_id},
                    {"login_id", fence.snap->login_id},
                    {"region", "US"},
                    {"scope", "snapshot"},
                    {"snapshot_gen", static_cast<std::int64_t>(snap_gen)},
                    {"publish_seq", static_cast<std::int64_t>(pub_seq)},
                    {"halts", std::move(full_snap)},
                    {"halt_coverage_ok", final_cov}};
        if (snap_watermark >= 0) ev["watermark_seq"] = snap_watermark;
        emit_event("evt.halt", std::move(ev));
    } else {
        emit_event("evt.halt", FeedJson{{"session_id", fence.snap->session_id},
                                        {"login_id", fence.snap->login_id},
                                        {"region", "US"},
                                        {"scope", "coverage"},
                                        {"publish_seq", static_cast<std::int64_t>(pub_seq)},
                                        {"halt_coverage_ok", final_cov}});
    }
}

void NativeShioajiTransport::start_sse_for(const std::shared_ptr<const SessionSnapshot>& snap) {
    NativeSseCallbacks cbs;
    cbs.on_event = [this, snap](const NormalizedSseEvent& ev) {
        if (snap->invalidated->load(std::memory_order_acquire)) return;
        if (ev.is_halt) {
            bool buffered = false;
            bool cov_lost = false;
            bool skip_stale_seq = false;
            std::uint64_t cov_pub_seq = 0;
            {
                const std::lock_guard<std::mutex> sl(state_.mu);
                if (state_.halt_buffering) {
                    if (state_.halt_buffer.size() < NativeSessionState::kMaxHaltBuffer) {
                        state_.halt_buffer.push_back(BufferedHalt{ev.halt_seq, ev.params, ev.halt_malformed});
                    } else {
                        state_.halt_overflow = true;
                        state_.halt_coverage_ok = false;
                        cov_lost = true;
                    }
                    buffered = true;
                } else if (ev.halt_malformed) {
                    // H10: malformed halt frame fails coverage closed without advancing halt_last_seq!
                    state_.halt_coverage_ok = false;
                    cov_lost = true;
                    const bool is_h =
                        !field(ev.params, "is_halted").is_boolean() || field(ev.params, "is_halted").get<bool>();
                    (void)state_.halt_book.apply_event(wire_str(field(ev.params, "scope")),
                                                       wire_str(field(ev.params, "exchange")),
                                                       wire_str(field(ev.params, "code")), is_h, std::nullopt);
                    state_.halt_retry_after_mono = clock_.now_mono_ms() + 1'000;
                } else {
                    if (ev.halt_seq && state_.halt_last_seq >= 0 && *ev.halt_seq <= state_.halt_last_seq) {
                        skip_stale_seq = true;
                    } else {
                        if (!ev.halt_seq || (state_.halt_last_seq >= 0 && *ev.halt_seq > state_.halt_last_seq + 1)) {
                            state_.halt_coverage_ok = false;
                            cov_lost = true;
                        }
                        if (ev.halt_seq) state_.halt_last_seq = *ev.halt_seq;
                        const bool is_h =
                            !field(ev.params, "is_halted").is_boolean() || field(ev.params, "is_halted").get<bool>();
                        (void)state_.halt_book.apply_event(wire_str(field(ev.params, "scope")),
                                                           wire_str(field(ev.params, "exchange")),
                                                           wire_str(field(ev.params, "code")), is_h, ev.halt_seq);
                        if (state_.retained_us_halts.size() < NativeSessionState::kMaxHaltBuffer) {
                            state_.retained_us_halts.push_back(ev.params);
                        } else {
                            state_.halt_overflow = true;
                            state_.halt_coverage_ok = false;
                            cov_lost = true;
                        }
                    }
                    if (cov_lost) state_.halt_retry_after_mono = clock_.now_mono_ms() + 1'000;
                }
                if (cov_lost) cov_pub_seq = ++state_.halt_publish_seq;
            }
            if (skip_stale_seq) return;
            if (!buffered) {
                FeedJson live_ev = ev.params;
                live_ev["login_id"] = snap->login_id;
                emit_event(ev.method, std::move(live_ev));
            }
            if (cov_lost) {
                emit_event("evt.halt", FeedJson{{"session_id", snap->session_id}, {"login_id", snap->login_id},
                                                {"region", "US"}, {"scope", "coverage"},
                                                {"publish_seq", static_cast<std::int64_t>(cov_pub_seq)},
                                                {"halt_coverage_ok", false}});
            }
            return;
        }
        if (ev.untrackable || ev.gap_opened) {
            const std::lock_guard<std::mutex> sl(state_.mu);
            state_.s_health_ok = false;
            state_.h_health_ok = false;
        }
        if (ev.method == "evt.bidask" && wire_str(field(ev.params, "region")) == "US") {
            FeedJson book = ev.params;
            book["login_id"] = snap->login_id;
            emit_event(ev.method, std::move(book));
        } else {
            emit_event(ev.method, ev.params);
        }
    };
    cbs.on_connected = [this, snap](bool is_reconnect) {
        if (snap->invalidated->load(std::memory_order_acquire)) return;
        bool need_halt_boot = false;
        {
            const std::lock_guard<std::mutex> sl(state_.mu);
            if (state_.active_snap && state_.active_snap->daemon_gen != snap->daemon_gen) return;
            state_.sse_live = true;
            // NEW-P0-03 + P1-10: ONLY reconnects schedule async halt recovery; initial open is owned exclusively by
            // handle_session_open() so two bootstraps can NEVER race!
            need_halt_boot = is_reconnect && state_.active_snap && state_.active_snap->daemon_gen == snap->daemon_gen;
        }
        if (need_halt_boot && !stopping_.load(std::memory_order_acquire)) {
            bool queued = false;
            {
                const std::lock_guard<std::mutex> lk(sup_mu_);
                if (sup_accepting_) {
                    sup_tasks_.push_back([this, snap]() {
                        if (snap->invalidated->load(std::memory_order_acquire)) return;
                        const InstanceLossCallback on_inst = [this](int dgen, const std::string& nid) {
                            request_daemon_loss(dgen, "X-Shioaji-Instance changed during reconnect: " + nid);
                        };
                        const RequestFence f{snap, clock_.now_mono_ms() + 10'000, nullptr, nullptr};
                        (void)ensure_trade_subscriptions(f, on_inst);
                        if (snap->h_acct.valid()) bootstrap_us_halts(f, on_inst);
                    });
                    queued = true;
                }
            }
            if (queued) sup_cv_.notify_all();
        }
        if (is_reconnect && !stopping_.load(std::memory_order_acquire)) {
            emit_event("evt.order",
                       FeedJson{{"session_id", snap->session_id}, {"state", "RECONNECT"}, {"event", FeedJson::object()}});
        }
    };
    cbs.on_disconnected = [this, snap](const std::string& reason, bool stale) {
        if (snap->invalidated->load(std::memory_order_acquire)) return;
        std::uint64_t disc_pub_seq = 0;
        {
            const std::lock_guard<std::mutex> sl(state_.mu);
            if (state_.active_snap && state_.active_snap->daemon_gen != snap->daemon_gen) return;
            state_.sse_live = false;
            state_.s_health_ok = false;
            state_.h_health_ok = false;
            state_.halt_coverage_ok = false;
            disc_pub_seq = ++state_.halt_publish_seq;
        }
        if (snap->h_acct.valid()) {
            emit_event("evt.halt", FeedJson{{"session_id", snap->session_id}, {"login_id", snap->login_id},
                                            {"region", "US"}, {"scope", "coverage"},
                                            {"publish_seq", static_cast<std::int64_t>(disc_pub_seq)},
                                            {"halt_coverage_ok", false}});
        }
        if (stale) {
            emit_event("evt.session", FeedJson{
                                          {"kind", "sdk_event"},
                                          {"session_id", snap->session_id},
                                          {"login_id", snap->login_id},
                                          {"event_code", "12"},
                                          {"resp_code", "504"},
                                          {"info", redact_url_diagnostics(reason)},
                                      });
        }
    };
    cbs.on_frame_overflow = [this, snap]() {
        if (snap->invalidated->load(std::memory_order_acquire)) return;
        std::uint64_t ov_pub_seq = 0;
        {
            const std::lock_guard<std::mutex> sl(state_.mu);
            state_.s_health_ok = false;
            state_.h_health_ok = false;
            // R8-08 + R9-08 + R10-10: bump BOTH halt_overflow_gen AND halt_publish_seq so an already-committed
            // pre-overflow snapshot publishing later CANNOT restore halt_coverage_ok on the broker!
            ++state_.halt_overflow_gen;
            if (state_.halt_buffering) state_.halt_overflow = true;
            state_.halt_coverage_ok = false;
            state_.halt_gap_pending_sse_confirm = false;
            state_.halt_retry_after_mono = clock_.now_mono_ms();
            ov_pub_seq = ++state_.halt_publish_seq;
        }
        if (snap->h_acct.valid()) {
            emit_event("evt.halt", FeedJson{{"session_id", snap->session_id}, {"login_id", snap->login_id},
                                            {"region", "US"}, {"scope", "coverage"},
                                            {"publish_seq", static_cast<std::int64_t>(ov_pub_seq)},
                                            {"halt_coverage_ok", false}});
        }
    };
    cbs.on_instance_changed = [this, snap](const std::string& new_id) {
        snap->invalidated->store(true, std::memory_order_release);
        request_daemon_loss(snap->daemon_gen, "X-Shioaji-Instance changed on SSE: " + new_id);
    };
    sse_.start(snap->daemon_gen, snap->endpoint, snap->session_id, snap->instance_id, std::move(cbs));
}

}  // namespace gt::broker::native
