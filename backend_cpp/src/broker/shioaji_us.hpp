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

#include "broker/shioaji_common.hpp"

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
    std::int64_t ts_utc_ms{0};  // now when ts is missing / unparseable
    bool ts_valid{false};
    bool is_stale{true};
    bool non_realtime{false};
    bool extended{false};
    bool rth_session_ready{false};
    bool is_halted{false};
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

protected:
    [[nodiscard]] std::string account_kind() const override { return "us"; }
    [[nodiscard]] std::string label() const override { return "永豐"; }
    void on_event(const std::string& method, const FeedJson& params) override;
    void on_connected(const FeedJson& open_result) override;
    std::optional<BrokerTradeStatus> parse_trade(const FeedJson& wire) override;
    void on_disconnected() override;
    void on_streams_lost() override;
    void on_resync_completed() override;

private:
    struct Guard;
    struct SpikeCandidate {
        std::int64_t mono_ms{0};
        core::Px price;
        std::int8_t side{0};
    };
    static std::string norm(const std::string& s);
    std::optional<feeds::Quote> parse_snapshot(const std::string& sym, const FeedJson& snap,
                                               std::optional<LiveBookEvent>* out_book = nullptr);
    std::optional<feeds::Quote> on_tick(const FeedJson& params, std::optional<LiveTradeEvent>* out_trade = nullptr);
    std::optional<LiveBookEvent> on_bidask(const FeedJson& params);
    [[nodiscard]] bool us_tick_spike_passes(const std::string& sym, core::Px eff, core::Px tick_open,
                                            const feeds::Quote* prev_q, std::int64_t mono);  // mutex_ held
    [[nodiscard]] std::int64_t us_focus_extra_count_locked() const noexcept;
    [[nodiscard]] std::int64_t us_stream_count_locked() const noexcept;
    std::int64_t effective_snap_ttl_ms(const std::string& sym);         // mutex_ held
    std::optional<feeds::Quote> fresh_cached(const std::string& sym);  // mutex_ held
    void store_snapshot(const std::string& sym, feeds::Quote& q,
                        std::optional<LiveBookEvent> book_hint = std::nullopt);  // mutex_ held (+ evt.halt overlay)

    core::Ratio fee_rate_pct_;
    std::shared_ptr<Guard> guard_;
    std::string handler_key_;
    std::map<std::string, std::pair<std::int64_t, feeds::Quote>> snap_cache_;
    // M5-Fix P2-7: this adapter's OWN last regular-session stream tick time per symbol - the ordering guard of its own
    // cache (the QuoteBoard is shared with the other tier's adapter: its "older" verdict gates the board / listeners only)
    std::map<std::string, std::int64_t> own_tick_ts_;
    std::set<std::string> subscribed_;
    std::set<std::string> halted_;
    bool market_halted_{false};
    std::vector<std::string> desired_;
    std::map<std::string, LiveBookEvent> snap_book_;
    std::map<std::string, std::int64_t> own_book_ts_;
    std::map<std::string, BestBidAsk> last_book_;
    std::map<std::string, SpikeCandidate> spike_candidate_;
    std::string focus_sym_;
    std::string focus_active_sym_;
    bool focus_tick_extra_{false};
    std::int64_t last_quote_rpc_mono_{0};  // CRO-V-P1-01: updated only on real-time quote.snapshots responses
    std::mutex sub_rpc_mu_;  // P2-01: serializes sync_subscriptions & set_book_focus RPCs strictly outside mutex_
};

}  // namespace gt::broker
