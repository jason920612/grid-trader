// GridTrader route C - Shioaji v1.8.1 HTTP protocol adapter (contracts, quotes, portfolio, orders, cancel verifier).
//
// Hardened per bank-grade audit:
//   - Immutable SessionSnapshot + RequestFence (P0-03, P1-04, P1-07): queued RPCs never execute against a replaced
//     account/login or outlive a single absolute monotonic deadline.
//   - Composite TradeKey (account_type, broker_id, account_id, id) prevents cross-account S/H collisions (P0-07).
//   - Mandatory terminal cancellation & placement identity validators (P0-05, P0-08, P1-01, P1-13).
//   - Strict lexical integer parsing & exact field-specific timestamps (P1-14, P1-17).
#pragma once

#include "broker/native/native_http_client.hpp"
#include "broker/native/native_sse.hpp"
#include "broker/shioaji_common.hpp"
#include "broker/shioaji_identity.hpp"
#include "broker/us_halt_book.hpp"
#include "core/clock.hpp"
#include "core/crypto.hpp"
#include "core/fixed.hpp"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace gt::broker::native {

inline std::optional<bool> parse_strict_account_us(const FeedJson& params) {
    const FeedJson& value = field(params, "account");
    if (value.is_null()) return false;
    if (!value.is_string()) return std::nullopt;
    const std::string kind = canonical_account_type(wire_str(value));
    if (kind == "S") return false;
    if (kind == "H") return true;
    return std::nullopt;
}

struct AccountSelector {
    std::string account_type;  // "S" or "H"
    std::string broker_id;
    std::string account_id;
    std::string person_id;
    bool signed_flag{false};

    [[nodiscard]] bool valid() const {
        const std::string kind = canonical_account_type(account_type);
        return (kind == "S" || kind == "H") && !core::text::py_strip(broker_id).empty() && !core::text::py_strip(account_id).empty();
    }
    [[nodiscard]] FeedJson to_json() const {
        return FeedJson{{"account_type", canonical_account_type(account_type)}, {"broker_id", broker_id}, {"account_id", account_id}};
    }
};

struct TradeKey {
    std::string account_type;
    std::string broker_id;
    std::string account_id;
    std::string id;
    friend auto operator<=>(const TradeKey&, const TradeKey&) = default;
};

// Immutable per-login session snapshot published ONLY after full bootstrap succeeds (P0-03, P1-07).
struct SessionSnapshot {
    std::string session_id;
    std::int64_t login_id{0};
    std::int64_t lease_epoch{0};
    int daemon_gen{0};
    bool simulation{true};
    bool agent_harness_enabled{false};
    std::int64_t ca_expire_utc_ms{0};
    NativeEndpoint endpoint;
    std::string instance_id;
    std::string server_version;
    FeedJson accounts = FeedJson::array();
    FeedJson stock_account;
    FeedJson us_account;
    AccountSelector s_acct;
    AccountSelector h_acct;
    std::shared_ptr<std::atomic<bool>> invalidated = std::make_shared<std::atomic<bool>>(false);

    ~SessionSnapshot() { core::crypto::secure_zero(endpoint.auth_header); }
};

struct RequestFence {
    std::shared_ptr<const SessionSnapshot> snap;
    std::int64_t deadline_mono_ms{0};
    const std::atomic<bool>* cancel_flag{nullptr};
    std::atomic<std::uint8_t>* dispatch_state{nullptr};  // 0=Queued, 1=Claimed, 2=TimedOut, 3=Completed
    const std::atomic<bool>* kill_flag{nullptr};         // P1-01: pre-dispatch abort ONLY (never hides sent order_id)

    [[nodiscard]] int remaining_ms(const core::IClock& clock) const noexcept {
        const std::int64_t rem = deadline_mono_ms - clock.now_mono_ms();
        return rem > 0 ? static_cast<int>(std::min<std::int64_t>(rem, 300'000)) : 0;
    }
    [[nodiscard]] bool kill_aborted() const noexcept {
        return kill_flag != nullptr && kill_flag->load(std::memory_order_acquire);
    }
    [[nodiscard]] bool aborted() const noexcept {
        if (!snap || snap->invalidated->load(std::memory_order_acquire)) return true;
        if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_acquire)) return true;
        return dispatch_state != nullptr && dispatch_state->load(std::memory_order_acquire) == 2U;
    }
    // Atomically claims mutation dispatch immediately prior to HTTP transfer (P1-04).
    [[nodiscard]] bool claim_dispatch() const noexcept {
        if (dispatch_state == nullptr) return true;
        std::uint8_t cur = dispatch_state->load(std::memory_order_acquire);
        if (cur == 1U) return true;  // already claimed by an earlier step in this task
        if (cur != 0U) return false;
        return dispatch_state->compare_exchange_strong(cur, 1U, std::memory_order_acq_rel, std::memory_order_acquire);
    }
};

struct CachedContract {
    std::string region;
    std::string code;
    std::string exchange;
    std::string security_type{"STK"};
    std::string cached_taipei_day;
    FeedJson raw;
};

struct TrackedTrade {
    TradeKey original_key;
    std::string current_trade_id;
    std::string code;
    std::string action;
    std::string seqno;
    std::string ordno;
    std::string trading_day;
    bool trading_day_proven{false};  // R12-04: true ONLY when backed by broker-proven exchange day (never inferred!)
    std::string last_status;
    core::Ratio order_qty;
    core::Ratio deal_qty;
    core::Ratio cancel_qty;
    std::int64_t lot_mult{0};  // R11-06: 1=US/odd, 1000=TW common, 0=unknown
    bool conflicted{false};    // R11-06: invalidated by same-day dup/conflict -> never fast-cancel
    int daemon_gen{0};
};

struct BufferedHalt {
    std::optional<std::int64_t> seq;
    FeedJson params;
    bool malformed{false};  // H10
};

struct NativeSessionState {
    static constexpr std::size_t kMaxHaltBuffer = 4'096;

    mutable std::mutex mu;
    std::mutex halt_boot_mu;  // serializes bootstrap_us_halts (NEW-P0-03, P1-10)
    std::shared_ptr<const SessionSnapshot> active_snap;   // null when no active session
    std::shared_ptr<const SessionSnapshot> pending_snap;  // unpublished candidate during session.open (NEW-P0-02)
    std::int64_t next_login_id{0};
    std::int64_t next_lease_epoch{0};
    std::int64_t current_lease_epoch{0};  // H6: monotonically bumped on EVERY session.open (including reuse!)
    int next_daemon_gen{0};
    std::string last_session_id;
    bool sse_live{false};
    bool s_baseline{false};
    bool h_baseline{false};
    std::string s_baseline_day;  // P1-03: invalidated at 06:00 Taipei rollover
    std::string h_baseline_day;
    bool s_health_ok{false};
    bool h_health_ok{false};
    bool halt_subscribed{false};
    bool halt_coverage_ok{false};
    bool halt_buffering{false};
    bool halt_overflow{false};
    std::uint64_t halt_overflow_gen{0};        // R9-08: bumped on SSE frame overflow so stale GET cannot clear it
    bool halt_resync_queued{false};            // R9-14: coalesces broker-requested US halt resyncs
    bool halt_resync_pending_after_boot{false};
    std::int64_t halt_last_resync_req_mono{0};
    bool halt_gap_pending_sse_confirm{false};  // H4 + P2-03: stabilized gaps require >= 1 real SSE event/heartbeat frame
    std::uint64_t halt_gap_confirm_frame_seq{0};
    std::uint64_t halt_boot_epoch{0};
    std::uint64_t halt_snapshot_gen{0};        // P1-04: monotonic generation for full halt snapshot replacement
    std::uint64_t halt_publish_seq{0};         // R10-10: unified monotonic publish order across snapshot & coverage events
    std::int64_t halt_last_seq{-1};
    std::int64_t halt_last_gaps{-1};
    std::int64_t halt_retry_after_mono{0};
    int halt_retry_backoff_ms{2'000};
    std::deque<BufferedHalt> halt_buffer;
    FeedJson retained_us_halts = FeedJson::array();
    UsHaltBook halt_book;  // H4: Order-lane authoritative US halt book checked immediately before dispatch!

    std::map<std::pair<std::string, std::string>, CachedContract> contracts;
    std::set<std::string> subscriptions;
    std::map<TradeKey, TrackedTrade> trades_by_alias;
    std::map<std::pair<TradeKey, std::string>, TrackedTrade> archived_trades_by_day;  // R10-06: prior-day terminal archive
    std::map<std::pair<TradeKey, std::string>, std::string> alias_by_current;         // R11-13: day-scoped alias binding
    std::atomic<std::uint64_t> read_seq{0};
};

struct ProtocolTiming {
    int tw_cancel_poll_step_ms{300};
    int tw_cancel_poll_window_ms{3'000};
    int us_cancel_delays_ms[3]{600, 1'000, 1'000};
};

struct CancelQuantities {
    core::Ratio order;
    core::Ratio dealt;
    core::Ratio cancelled;
};

[[nodiscard]] std::optional<CancelQuantities> cancel_quantities(const FeedJson& raw, bool is_tw, core::Ratio original);

enum class CancelVerifyOutcome : std::uint8_t {
    ConfirmedCancelled,
    Filled,
    Unconfirmed,
};

using InstanceLossCallback = std::function<void(int daemon_gen, const std::string& new_instance_id)>;

[[nodiscard]] bool has_trade_account(const FeedJson& raw_trade);
[[nodiscard]] bool retain_poll_deals(FeedJson& row, const FeedJson& previous, bool is_tw, core::Ratio dealt);
[[nodiscard]] bool trade_matches_account(const FeedJson& raw_trade, const AccountSelector& expected);
[[nodiscard]] std::string raw_order_id(const FeedJson& raw_trade);
[[nodiscard]] TradeKey make_trade_key(const AccountSelector& acct, const std::string& id);
[[nodiscard]] std::optional<core::Ratio> strict_nonneg_ratio(const FeedJson& v);
[[nodiscard]] std::optional<std::int64_t> strict_integral_qty(const FeedJson& v);
[[nodiscard]] bool within_qty_sum_safe(core::Ratio d, core::Ratio c, core::Ratio q) noexcept;
[[nodiscard]] bool exact_covers_qty_safe(core::Ratio d, core::Ratio c, core::Ratio q) noexcept;
[[nodiscard]] bool covers_qty_safe(core::Ratio d, core::Ratio c, core::Ratio q) noexcept;
[[nodiscard]] std::string norm_trade_action(std::string_view raw);
[[nodiscard]] std::string extract_trade_exchange_day(const FeedJson& raw_trade, bool is_us, bool* out_conflict = nullptr);
[[nodiscard]] bool raw_trade_matches_cancel_hint(const FeedJson& raw_trade, const FeedJson& params, bool is_us,
                                                 bool& has_hints);
[[nodiscard]] bool has_any_positive_or_malformed_fill(const FeedJson& raw_trade);
[[nodiscard]] std::string resolve_alias_locked(const NativeSessionState& st, const AccountSelector& acct,
                                               const FeedJson& raw_trade, const std::string& cur_id,
                                               const std::string& trading_day, int cur_daemon_gen);
[[nodiscard]] bool remember_trade_locked(NativeSessionState& st, int daemon_gen, const FeedJson& raw_trade,
                                         const AccountSelector& acct, const std::string& trading_day,
                                         const std::string& alias_override = {});

[[nodiscard]] FeedJson normalize_trade_wire(const FeedJson& raw_trade, const std::string& alias_id_override = {},
                                            std::optional<bool> is_us_override = std::nullopt);

[[nodiscard]] CancelVerifyOutcome verify_tw_cancel_evidence(core::Ratio orig_order_qty, core::Ratio prev_deal_qty,
                                                            core::Ratio prev_cancel_qty, const FeedJson& raw_trade,
                                                            const AccountSelector& expected_acct,
                                                            std::string_view expected_trade_id, bool same_daemon_gen);

[[nodiscard]] CancelVerifyOutcome verify_us_cancel_evidence(core::Ratio q_before, core::Ratio d_before,
                                                            core::Ratio c_before, const FeedJson& raw_trade,
                                                            const AccountSelector& expected_acct,
                                                            std::string_view expected_trade_id, bool same_daemon_gen,
                                                            bool require_positive_delta_c = false);

void enforce_cancel_evidence_on_wire(FeedJson& norm, const FeedJson& raw, bool is_us, const AccountSelector& acct,
                                     const TrackedTrade* tracked, bool authoritative_gen);

[[nodiscard]] FeedJson normalize_snapshot_wire(const FeedJson& raw_snap, std::string_view region_hint);

[[nodiscard]] RpcResult native_json_rpc(const RequestFence& fence, const core::IClock& clock,
                                        const std::string& rpc_method, const std::string& http_method,
                                        const std::string& path, const std::optional<FeedJson>& body,
                                        bool is_mutation, InstanceLossCallback on_inst = {});

tl::expected<CachedContract, RpcError> resolve_contract(NativeSessionState& st, const RequestFence& fence,
                                                        const core::IClock& clock, const std::string& rpc_method,
                                                        const std::string& region, const std::string& code,
                                                        InstanceLossCallback on_inst);

RpcResult handle_contract_fetch(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                                const FeedJson& params, InstanceLossCallback on_inst);
RpcResult handle_contract_get(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                              const FeedJson& params, InstanceLossCallback on_inst);
RpcResult handle_contract_info(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                               const FeedJson& params, InstanceLossCallback on_inst);
RpcResult handle_quote_subscribe(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                                 const FeedJson& params, bool subscribe, InstanceLossCallback on_inst);
RpcResult handle_quote_snapshots(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                                 const FeedJson& params, InstanceLossCallback on_inst);
RpcResult handle_account_positions(const RequestFence& fence, const core::IClock& clock, const FeedJson& params,
                                   InstanceLossCallback on_inst);
RpcResult handle_account_balance(const RequestFence& fence, const core::IClock& clock, const FeedJson& params,
                                 InstanceLossCallback on_inst);
RpcResult handle_account_settlements(const RequestFence& fence, const core::IClock& clock, const FeedJson& params,
                                     InstanceLossCallback on_inst);
RpcResult handle_stock_reserve(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                               const FeedJson& params, InstanceLossCallback on_inst);
RpcResult handle_stock_reserve_query(const RequestFence& fence, const core::IClock& clock, bool detail,
                                     InstanceLossCallback on_inst);
RpcResult handle_session_usage(const RequestFence& fence, const core::IClock& clock, InstanceLossCallback on_inst);
RpcResult handle_session_ca_expiry(const RequestFence& fence, const core::IClock& clock, const FeedJson& params,
                                   InstanceLossCallback on_inst);

RpcResult handle_order_place(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                             const FeedJson& params, InstanceLossCallback on_inst);
RpcResult handle_order_sync(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                            const FeedJson& params, bool report_degraded, InstanceLossCallback on_inst,
                            std::optional<ReportWatermark> report_wm = std::nullopt);
RpcResult handle_order_cancel(NativeSessionState& st, const RequestFence& fence, const core::IClock& clock,
                              const FeedJson& params, const ProtocolTiming& timing, bool report_degraded,
                              InstanceLossCallback on_inst);
RpcResult handle_trade_cache_health(const RequestFence& fence, const core::IClock& clock, const FeedJson& params,
                                    InstanceLossCallback on_inst);

}  // namespace gt::broker::native
