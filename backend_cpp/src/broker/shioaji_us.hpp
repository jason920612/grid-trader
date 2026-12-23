// GridTrader route C - SinoPac US sub-brokerage (複委託, H account) over the sidecar (backend/brokers/shioaji_us.py).
//
//   account     the session must expose an H (us) account (protocol 1.1 `us_account`); live H accounts must be
//               signed.  Every account-scoped RPC carries account:"us"; order.sync results are FILTERED to the H
//               account id (list_trades also returns the TW stock account's trades).
//   orders      whole shares only (>= 1), BUY market orders refused, ATC only as LMT, LMT > 0; price rounded to
//               4 dp below $1 else 2 dp; DAY / ATC (either ATC spelling is sent as ATC: normalized_atc);
//               Inactive -> unknown (inactive_pending), timeouts -> Unknown.
//   cancel      fresh status first, broker answer, then a SECOND fresh status check (ShioajiBrokerBase).
//   quotes      US ticks (region "US", explicit simtrade:false) -> quote cache with `session` (extended hours ->
//               rth_session_ready false) and `stale`; only regular-session, non-stale ticks reach the QuoteBoard.
//               evt.halt marks halted symbols / the whole market; snapshots (M4-Fix-2 P1-14: `session` honoured, RTH
//               needs open > 0, missing ts / > 60 s old -> stale) by region "US" with the Python quota
//               savers: quiet hold / 15 s / 60 s / 180 s TTL, single flight with an in-lock re-check, and ONE
//               batched snapshot call per prefetch_quotes cycle.
//   positions   USD rows only; whole + fractional shares; yd_quantity always unknown.
//   balance     nullopt in simulation, for Unfetch / Fetching, non-USD, errmsg or a non-finite buying_power /
//               balance; settlements in USD (null settlements -> settlement_verified false).
#pragma once

#include "broker/quote_safety.hpp"
#include "broker/shioaji_common.hpp"
#include "broker/us_halt_book.hpp"

#include <algorithm>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace gt::broker {

std::optional<BrokerAccountBalance> parse_us_balance(const FeedJson& balance, const std::optional<FeedJson>& settlements,
                                                     std::string_view settlement_rpc_error = {},
                                                     std::optional<std::int64_t> now_utc_ms = std::nullopt);

// M4-Fix-2 P1-14: a US snapshot is fresh for at most 60 s (a stale / extended snapshot never triggers a US bot).
inline constexpr std::int64_t kUsSnapshotFreshMs = 60'000;
// `session` (raw SDK enum value or {value, is_extended_hours}) / `is_extended_hours`: pre / after / post / overnight.
[[nodiscard]] bool us_session_is_extended(const FeedJson& obj);
// The trigger-relevant flags of ONE wire snapshot: `ts` (ns / ms / s epoch or an ISO string with zone) - missing,
// unparseable, > 60 s old or > 60 s ahead -> stale; rth_session_ready needs `open` > 0 AND a non-extended session;
// tradable_status 2 / 3 -> halted.
struct UsSnapshotFlags {
    std::int64_t ts_utc_ms{0};  // zero when ts is missing / unparseable
    bool ts_valid{false};
    bool is_stale{true};
    bool non_realtime{false};
    bool extended{false};
    bool premarket{false};
    bool rth_session_ready{false};
    bool is_halted{false};
    bool has_tradable_status{false};     // M06: explicit tradable_status field present
    bool explicitly_tradable{false};     // M06: tradable_status == 1 (normal trading)
};
[[nodiscard]] UsSnapshotFlags us_snapshot_flags(const FeedJson& snap, std::int64_t now_utc_ms);

class ShioajiUSBroker final : public ShioajiBrokerBase {
public:
    ShioajiUSBroker(ShioajiDeps deps, ShioajiCredentials creds, core::Ratio fee_rate_pct = core::Ratio::from_raw(8'000'000));
    ~ShioajiUSBroker() override;

    [[nodiscard]] core::BrokerType broker_type() const noexcept override;
    BrokerConnectionStatus connect() override;  // + re-subscribes the desired symbols
    BrokerConnectionStatus get_status() override;
    feeds::Quote get_quote(const std::string& symbol) override;
    std::pair<std::optional<feeds::Quote>, std::optional<std::int64_t>> get_cached_quote_with_age(
        const std::string& symbol) override;
    void prefetch_quotes(const std::vector<std::string>& symbols) override;
    feeds::KbarsResult get_kbars_with_source(const std::string& symbol, int days, bool allow_synthetic,
                                             bool apply_override, const std::string& check_date) override;
    std::int64_t sync_subscriptions(const std::vector<std::string>& symbols, const std::vector<std::string>& priority,
                                    const std::vector<std::string>& odd_lot) override;
    bool set_book_focus(const std::string& symbol, bool intraday_odd = false) override;
    std::optional<LiveBookEvent> snapshot_book_hint(const std::string& symbol) override;
    std::optional<BestBidAsk> get_best_bid_ask(const std::string& symbol) override;
    std::optional<feeds::Quote> verify_live_snapshot_quote(const std::string& symbol) override;
    std::optional<QuoteLiveness> quote_liveness(const std::string& symbol) override;

    BrokerOrderResult place_order(const BrokerOrderRequest& request) override;
    std::optional<std::vector<BrokerPosition>> list_positions() override;
    std::optional<BrokerAccountBalance> get_account_balance() override;

    [[nodiscard]] bool is_halted(const std::string& symbol) const;
    [[nodiscard]] bool is_halt_coverage_ok() const;

protected:
    [[nodiscard]] std::string account_kind() const override { return "us"; }
    [[nodiscard]] std::string label() const override { return "永豐"; }
    void on_event(const std::string& method, const FeedJson& params) override;
    void on_connected(const FeedJson& open_result) override;
    std::vector<FeedJson> consume_attach_halts_locked(std::int64_t login);
    std::optional<BrokerTradeStatus> parse_trade(const FeedJson& wire) override;
    void on_disconnected() override;
    void on_streams_lost(const FeedJson& session_ev) override;
    bool verify_peer_relogin_account(const FeedJson& session_ev) const override;
    void on_resync_completed() override;

private:
    struct Guard;
    struct UsSpikeAnchor {
        bool bbo_confirmed{false};
        core::Px anchor{};
    };
    static std::string norm(const std::string& s);
    [[nodiscard]] UsSpikeAnchor find_us_price_anchor_locked(const std::string& sym, core::Px eff, core::Px reference,
                                                            const feeds::Quote* prev_q, std::int64_t mono) const;
    [[nodiscard]] std::optional<bool> verify_us_snapshot_price_locked(const std::string& sym, feeds::Quote& q,
                                                                      std::int64_t mono);
    std::optional<feeds::Quote> parse_snapshot(const std::string& sym, const FeedJson& snap,
                                               std::optional<LiveBookEvent>* out_book = nullptr);
    std::optional<feeds::Quote> on_tick(const FeedJson& params, std::optional<LiveTradeEvent>* out_trade = nullptr);
    void check_first_tick_reference(const std::string& sym, const FeedJson& params, SpikeCandidate candidate);
    std::optional<LiveBookEvent> on_bidask(const FeedJson& params);
    [[nodiscard]] bool us_tick_spike_passes(const std::string& sym, core::Px eff, core::Px reference,
                                            const feeds::Quote* prev_q, std::int64_t mono, std::int64_t ts_utc_ms);
    [[nodiscard]] std::int64_t us_focus_extra_count_locked() const noexcept;
    [[nodiscard]] std::int64_t us_stream_count_locked() const noexcept;
    std::int64_t effective_snap_ttl_ms(const std::string& sym);         // mutex_ held
    std::optional<feeds::Quote> fresh_cached(const std::string& sym);  // mutex_ held
    void store_snapshot(const std::string& sym, feeds::Quote& q, const FeedJson& row,
                        std::optional<LiveBookEvent> book_hint = std::nullopt);  // mutex_ held (+ evt.halt overlay)
    void apply_halt_event_locked(const FeedJson& params, std::vector<feeds::Quote>* pushed = nullptr);  // mutex_ held

    core::Ratio fee_rate_pct_;
    std::shared_ptr<Guard> guard_;
    std::string handler_key_;
    std::map<std::string, std::pair<std::int64_t, feeds::Quote>> snap_cache_;
    // M5-Fix P2-7: this adapter's OWN last regular-session stream tick time per symbol - the ordering guard of its own
    // cache (the QuoteBoard is shared with the other tier's adapter: its "older" verdict gates the board / listeners only)
    std::map<std::string, std::int64_t> own_tick_ts_;
    std::set<std::string> subscribed_;
    UsHaltBook halt_book_;
    // Quote timestamps and exchange event sequences are independent. A normal quote
    // can lift a quote halt, but cannot override a symbol, venue or market event.
    struct UsQuoteHalt : QuoteHalt {
        core::Px daily_reference{};  // Only from the independent first-tick reference request.
    };
    std::map<std::string, UsQuoteHalt> quote_halts_;
    std::string last_halt_sid_;
    std::uint64_t halt_snapshot_gen_{0};  // P1-04: full snapshot replacement generation
    std::uint64_t last_halt_publish_seq_{0};  // R10-10: unified publish order across snapshot & coverage events
    std::int64_t halt_watermark_seq_{-1};  // H10: monotonic snapshot watermark within same login_id
    std::deque<FeedJson> recent_live_halts_;  // P1-04: replays faster live SSE seq > snapshot watermark_seq
    bool recent_live_halts_overflowed_{false};  // H10: overflow forces halt_coverage_ok_=false
    std::int64_t overflow_max_seq_{-1};         // R7-23: highest live seq seen during overflow; snapshot must cover it
    std::int64_t last_halt_resync_req_mono_{0}; // R9-14: rate-limits broker->transport halt resync triggers
    std::map<std::string, std::vector<FeedJson>> pending_attach_halts_;  // H4: preserves live halts during attach
    std::map<std::pair<std::string, std::int64_t>, std::int64_t> pending_attach_overflow_;  // R7-23: per-(sid, login_id) overflow
    bool halt_coverage_ok_{true};  // P0-10: native HTTP requires verified halt coverage before new US risk
    std::vector<std::string> desired_;
    std::map<std::string, LiveBookEvent> snap_book_;
    std::map<std::string, std::int64_t> own_book_ts_;
    // Polled hints can support price checks but never corroborate their own tradability status.
    struct UsBook : BestBidAsk {
        std::int64_t live_login{0};
        std::int64_t source_utc_ms{0};
    };
    std::map<std::string, UsBook> last_book_;
    void clear_quote_clocks_locked() {
        last_stream_mono_ = last_quote_rpc_mono_ = 0;
        last_book_.clear();
        snap_book_.clear();
        own_book_ts_.clear();
        own_tick_ts_.clear();
        spike_candidate_.clear();
    }
    bool fresh_symbol_book_locked(const std::string& sym, std::int64_t now, std::int64_t mono) const {
        const auto it = last_book_.find(sym);
        if (it == last_book_.end() || login_id_ <= 0) return false;
        const auto& b = it->second;
        return b.live_login == login_id_ && b.source_utc_ms > 0 && b.source_utc_ms <= now &&
               now - b.source_utc_ms <= kUsSnapshotFreshMs && b.book_age_ms && *b.book_age_ms <= mono &&
               mono - *b.book_age_ms <= kUsSnapshotFreshMs && trading_mid(b.bid1, b.ask1).is_positive();
    }
    bool valid_book_identity(const std::string& sym, const FeedJson& params, const FeedJson& ba) const {
        const auto& status = field(ba, "tradable_status");
        const auto& code = field(ba, "code");
        return ba.is_object() && !sym.empty() &&
               (!params.contains("session_id") || wire_str(field(params, "session_id")) == session_id_) &&
               (!params.contains("login_id") || wire_int(field(params, "login_id")) == login_id_) &&
               (code.is_null() || (code.is_string() && norm(wire_str(code)) == sym)) &&
               field(params, "simtrade") == false && (!ba.contains("simtrade") || field(ba, "simtrade") == false) &&
               (status.is_null() || wire_int(status) == 1);
    }
    void store_live_book_locked(const std::string& sym, const FeedJson& params, const FeedJson& ba,
                                const BestBidAsk& book, std::int64_t ts, std::int64_t now) {
        // Prices alone never certify a trading status, even on a healthy stream.
        const bool confirmed = !session_id_.empty() && wire_str(field(params, "session_id")) == session_id_ &&
                               wire_int(field(params, "login_id")) == login_id_ && ts <= now &&
                               wire_int(field(ba, "tradable_status")) == 1;
        last_book_[sym] = UsBook{book, confirmed ? login_id_ : 0, ts};
    }
    std::map<std::string, SpikeCandidate> spike_candidate_;
    std::map<std::string, std::int64_t> resume_after_ms_;
    std::map<std::string, std::int64_t> exchange_resume_after_ms_;
    std::int64_t market_resume_after_ms_{0};

    bool halted_locked(const std::string& sym) const {
        const auto it = quote_halts_.find(sym);
        return (it != quote_halts_.end() && it->second.halted) || halt_book_.is_halted(sym);
    }

    void overlay_us_fallback_locked(const std::string& sym, feeds::Quote& q) const {
        overlay_quote_halt(q, halted_locked(sym));
        if (predates_resume(sym, q.ts_utc_ms)) q = rejected_refresh(q, false);
    }

    // A halt can arrive on a reference lookup or without a printable close.
    void observe_snapshot_halt_locked(const std::string& sym, const FeedJson& row, const SpikeCandidate* request = nullptr) {
        const auto now = deps_.clock.now_utc_ms();
        const auto flags = us_snapshot_flags(row, now);
        if (!flags.is_halted || predates_resume(sym, flags.ts_utc_ms)) return;
        const auto it = snap_cache_.find(sym);
        const auto* prior = it == snap_cache_.end() ? nullptr : &it->second.second;
        if (newer_same_day_quote(prior, quote_halts_, sym, flags.ts_utc_ms, now, false)) return;
        halt_book_.note_symbol_exchange(sym, wire_str(field(row, "exchange")));
        core::Px reference;
        if (request && flags.ts_utc_ms >= request->ts_utc_ms && deps_.clock.now_mono_ms() - request->mono_ms <= 15'000 &&
            !flags.is_stale && flags.rth_session_ready && !halt_book_.is_halted(sym))
            reference = wire_px(field(row, "reference")).value_or(core::Px{});
        observe_us_status_locked(sym, row, flags.ts_utc_ms, flags.non_realtime, reference);
    }

    core::Px observe_us_status_locked(const std::string& sym, const FeedJson& row, std::int64_t ts, bool non_realtime,
                                      core::Px daily_reference = {}) {
        const auto status = wire_int(field(row, "tradable_status"));
        const auto now = deps_.clock.now_utc_ms();
        if (!status || !same_quote_day(ts, now, false)) return {};
        const bool halt = *status == 2 || *status == 3;
        if (!halt && (*status != 1 || non_realtime)) return {};
        auto& state = quote_halts_[sym];
        const auto prior_ts = state.ts_utc_ms;
        const bool changed = state.update(ts, halt);
        if (halt && ts == state.ts_utc_ms) state.daily_reference = daily_reference;
        if (!changed) return {};
        spike_candidate_.erase(sym);
        last_book_.erase(sym);
        core::Px reference;
        if (!halt) {
            if (now - prior_ts <= kUsSnapshotFreshMs && same_quote_day(prior_ts, now, false) && !predates_resume(sym, prior_ts))
                reference = state.daily_reference;
            // The explicit resume print itself is eligible for normal price validation.
            auto& after = resume_after_ms_[sym];
            after = std::max(after, ts - 1);
        }
        invalidate_cached_quote(snap_cache_, sym, halted_locked(sym));
        return reference;
    }

    bool apply_snapshot_status_locked(const std::string& sym, feeds::Quote& q, const FeedJson& row) {
        halt_book_.note_symbol_exchange(sym, wire_str(field(row, "exchange")));
        if (!predates_resume(sym, q.ts_utc_ms)) observe_us_status_locked(sym, row, q.ts_utc_ms, q.display_only);
        else if (!halted_locked(sym)) return false;
        overlay_quote_halt(q, halted_locked(sym));
        // Only borrow a reference after applying this row's resume floor.
        if (!q.is_halted && !q.prev_close.is_positive()) {
            const auto base = deps_.market_data.cached_raw_quote_no_override(sym);
            if (trusted_us_anchor_source(base) && !predates_resume(sym, base.ts_utc_ms) && base.prev_close.is_positive())
                q.prev_close = base.prev_close;
        }
        return true;
    }

    void resume_quote_halts_locked(const std::string& scope, const std::string& code, const std::string& exchange,
                                   std::int64_t cutoff) {
        const auto resume = [&](const std::string& sym, UsQuoteHalt& state) {
            if (!state.halted) return;
            state.halted = false;
            auto& after = resume_after_ms_[sym];
            after = std::max({after, cutoff, state.ts_utc_ms});
        };
        if (scope == "symbol") {
            if (auto it = quote_halts_.find(code); it != quote_halts_.end()) resume(code, it->second);
            return;
        }
        for (auto& [sym, state] : quote_halts_) {
            if (scope == "exchange" && (exchange.empty() || halt_book_.exchange_for(sym) != norm(exchange))) continue;
            resume(sym, state);
        }
    }

    // Apply only explicit symbol resumes after validating the whole snapshot and replaying newer live events.
    void resume_snapshot_symbols_locked(const FeedJson& rows, const UsHaltBook& next, std::int64_t cutoff) {
        for (const auto& row : rows) {
            const auto& halted = field(row, "is_halted");
            if (!halted.is_boolean() || halted.get<bool>() || norm(wire_str(field(row, "scope"))) != "SYMBOL") continue;
            const auto code = norm(wire_str(field(row, "code")));
            if (code.empty() || next.halted_symbols().contains(code)) continue;
            const auto seq = wire_int(field(row, "seq"));
            if (halt_snapshot_gen_ > 0 && seq && *seq >= 0 && halt_book_.resume_seen("symbol", {}, code, *seq)) continue;
            resume_quote_halts_locked("symbol", code, {}, cutoff);
        }
    }

    // A first print or BBO may precede any entry in snap_cache_. Only unaffected, known venues retain evidence.
    void reset_changed_exchanges_locked(const std::set<std::string>& before, std::int64_t cutoff) {
        const auto& after = halt_book_.halted_exchanges();
        if (before == after) return;
        for (const auto& ex : before) {
            if (after.contains(ex)) continue;
            auto& resumed = exchange_resume_after_ms_[ex];
            resumed = std::max(resumed, cutoff);
        }
        const auto affected = [&](const auto& entry) {
            const auto ex = halt_book_.exchange_for(entry.first);
            return ex.empty() || before.contains(ex) != after.contains(ex);
        };
        std::erase_if(spike_candidate_, affected);
        std::erase_if(last_book_, affected);
    }

    bool predates_resume(const std::string& sym, std::int64_t ts) const {
        if (market_resume_after_ms_ > 0 && ts <= market_resume_after_ms_) return true;
        const auto it = resume_after_ms_.find(sym);
        if (it != resume_after_ms_.end() && ts <= it->second) return true;
        if (exchange_resume_after_ms_.empty()) return false;
        const auto ex = halt_book_.exchange_for(sym);
        for (const auto& [venue, cutoff] : exchange_resume_after_ms_)
            if ((ex.empty() || venue == ex) && ts <= cutoff) return true;
        return false;
    }
    std::string focus_sym_;
    std::string focus_active_sym_;
    bool focus_tick_extra_{false};
    std::int64_t last_quote_rpc_mono_{0};  // CRO-V-P1-01: updated only on real-time quote.snapshots responses
    std::mutex sub_rpc_mu_;  // P2-01: serializes sync_subscriptions & set_book_focus RPCs strictly outside mutex_
};

}  // namespace gt::broker
