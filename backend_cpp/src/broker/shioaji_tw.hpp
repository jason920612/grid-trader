// GridTrader route C - SinoPac Taiwan stocks over the sidecar (backend/brokers/shioaji_tw.py ShioajiTWBroker).
//
//   orders      quantity is SHARES on every interface: Common needs a multiple of 1,000 and is sent as qty / 1000
//               LOTS (<= 499), IntradayOdd sends 1..999 SHARES; DAY -> ROD, ATC refused, odd lots LMT + ROD only;
//               limits snapped to the tick ladder (BUY down / SELL up) and clamped into today's band from a FRESH
//               contract.  Inactive -> unknown ("inactive_pending"); timeouts / lost links -> OrderOutcome::Unknown.
//               ATC in either spelling (tif ATC or OrderType::Atc) is refused before anything else (normalized_atc).
//   quotes      evt.tick / evt.bidask -> QuoteBoard (simtrade true OR missing rejected); the IntradayOdd book has
//               its own slot and its own cache: odd-lot prints never move the common price.  Snapshots
//               (quote.snapshots, ts already true UTC) with single-flight + quiet hold (ShioajiQuota).
//   subscribe   150 streams (shared with the US broker of the same session): common Tick = 1, an odd-lot symbol
//               = 2 more (odd Tick + odd BidAsk); odd streams outrank the rest but rank below priority ticks;
//               heartbeat 2330 when room is left.
//   disposition v2 StockInfo (contract.info): a found row is cached for the Taipei day only from 08:00 on, an empty
//               answer for 60 s; SDK without v2 -> the v1 contract fields.
//   positions   unit Share; yd_quantity nullopt in simulation; a Unit.Share answer whose yd still looks like LOTS is
//               cross-checked against unit Common and distrusted (untrusted_yd_symbols).
//   balance     nullopt in simulation and for Unfetch / Fetching / errmsg; T+0 settlements ignored after 10:00.
#pragma once

#include "broker/quote_safety.hpp"
#include "broker/shioaji_common.hpp"
#include "market/fees_tw.hpp"

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace gt::broker {

struct TwContract {
    std::string code;
    std::string exchange;
    std::optional<core::Px> reference;
    std::optional<core::Px> limit_up;
    std::optional<core::Px> limit_down;
    std::string update_date;  // YYYY-MM-DD (normalized)
    bool trading_suspended{false};

    [[nodiscard]] bool tw_price_band_valid() const noexcept {
        return reference && reference->is_positive() && limit_down && limit_down->is_positive() &&
               limit_up && limit_up->is_positive();
    }
};

struct YdRow {
    std::string symbol;
    core::Shares quantity;
    std::optional<core::Shares> yd;
};
// _untrusted_yd_symbols core: nullopt = every yd unknown (lots bug proven); else the distrusted symbols.
std::optional<std::set<std::string>> untrusted_yd_symbols(const std::vector<YdRow>& share_rows,
                                                          const std::optional<std::vector<YdRow>>& common_rows);
// get_account_balance core (pure; the caller handles simulation / connection).
std::optional<BrokerAccountBalance> parse_tw_balance(const FeedJson& balance, const std::optional<FeedJson>& settlements,
                                                     std::int64_t now_utc_ms, std::string_view settlement_rpc_error = {});
// ReserveStockResponse -> (ok, message).
std::pair<bool, std::string> parse_reserve_response(const FeedJson& response);
ReserveStockOutcome parse_reserve_response_checked(const FeedJson& response, const std::string& expected_code = {},
                                                   core::Shares expected_shares = {},
                                                   const std::string& expected_account_id = {},
                                                   const std::string& expected_broker_id = {},
                                                   std::string_view expected_exchange = {});
DispositionInfo disposition_from(const FeedJson& stock_info);

class ShioajiTWBroker final : public ShioajiBrokerBase {
public:
    ShioajiTWBroker(ShioajiDeps deps, ShioajiCredentials creds, market::TwFeeParams fees = {});
    ~ShioajiTWBroker() override;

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
    std::optional<OddLotQuote> get_odd_lot_quote(const std::string& symbol) override;
    std::optional<BestBidAsk> get_best_bid_ask(const std::string& symbol) override;
    bool set_book_focus(const std::string& symbol, bool intraday_odd = false) override;
    std::optional<LiveBookEvent> snapshot_book_hint(const std::string& symbol) override;
    std::optional<feeds::Quote> verify_live_snapshot_quote(const std::string& symbol) override;
    std::optional<QuoteLiveness> quote_liveness(const std::string& symbol) override;
    std::optional<core::Px> get_reference_price(const std::string& symbol) override;
    std::pair<std::optional<core::Px>, std::optional<core::Px>> get_price_limits(const std::string& symbol) override;
    std::optional<MarketOpenEvidence> market_open_evidence() override;
    std::optional<bool> probe_market_activity_today() override;

    BrokerOrderResult place_order(const BrokerOrderRequest& request) override;
    std::optional<std::vector<BrokerPosition>> list_positions() override;
    std::optional<BrokerAccountBalance> get_account_balance() override;
    std::optional<DispositionInfo> get_disposition_info(const std::string& symbol) override;
    std::pair<bool, std::string> reserve_stock(const std::string& symbol, core::Shares shares) override;
    ReserveStockOutcome reserve_stock_checked(const std::string& symbol, core::Shares shares) override;
    std::optional<std::map<std::string, core::Shares>> list_reserved_stocks() override;
    std::optional<std::vector<ReserveStockDetailItem>> list_reserve_details() override;

    static std::string normalize_code(const std::string& symbol);
    [[nodiscard]] std::set<std::string> subscribed_common() const;
    [[nodiscard]] std::set<std::string> subscribed_odd() const;

protected:
    [[nodiscard]] std::string account_kind() const override { return "stock"; }
    [[nodiscard]] std::string label() const override { return "永豐台股"; }
    void on_event(const std::string& method, const FeedJson& params) override;
    void on_connected(const FeedJson& open_result) override;
    std::optional<BrokerTradeStatus> parse_trade(const FeedJson& wire) override;
    void on_trades_batch_validated(const std::vector<FeedJson>& ours,
                                   const std::map<std::string, std::vector<BrokerTradeStatus>>& by_id,
                                   const std::set<std::string>& amb_ids) override;
    void on_disconnected() override;
    void on_streams_lost(const FeedJson& session_ev) override;
    bool verify_peer_relogin_account(const FeedJson& session_ev) const override;
    void on_resync_completed() override;

private:
    struct Guard;
    struct ContractLookup {
        enum class Status : std::uint8_t { Found, RefreshInflight, NotFound, TransientError };
        Status status{Status::TransientError};
        std::optional<TwContract> contract;
        std::optional<RpcError> error;
    };
    ContractLookup lookup_contract(const std::string& code);
    std::optional<TwContract> contract(const std::string& code);
    void reset_stream_state();
    [[nodiscard]] bool contract_fresh(const TwContract& c) const;
    [[nodiscard]] bool contract_refresh_inflight_locked() const noexcept {
        return refetch_inflight_ && refetch_inflight_gen_ == gen_.load();
    }
    void maybe_refresh_daily_contracts(bool allow_post08_retry = false);
    void stop_async_contract_refresh();
    std::optional<feeds::Quote> parse_snapshot(const std::string& code, const FeedJson& snap,
                                               std::optional<LiveBookEvent>* out_book = nullptr);
    std::optional<feeds::Quote> on_tick(const FeedJson& params, std::optional<LiveTradeEvent>* out_trade = nullptr);
    std::optional<LiveBookEvent> on_bidask(const FeedJson& params);
    [[nodiscard]] bool tw_tick_spike_passes(const std::string& code, core::Px eff, core::Px tick_open,
                                            const feeds::Quote* prev_q, std::int64_t mono, std::int64_t ts_utc_ms);
    [[nodiscard]] std::int64_t tw_focus_extra_count_locked() const noexcept;
    [[nodiscard]] std::int64_t tw_stream_count_locked() const noexcept;
    std::int64_t effective_snap_ttl_ms(const std::string& code);
    std::optional<feeds::Quote> fresh_cached(const std::string& code);
    [[nodiscard]] std::string today_tw() const;
    void store_quote(const std::string& code, feeds::Quote& q, std::optional<LiveBookEvent> book_hint = std::nullopt);

    bool observe_tw_halt_locked(const std::string& code, const std::string& today, std::int64_t ts,
                                std::optional<bool> suspend, bool valid_time) {
        if (suspend && valid_time) {
            auto& state = tick_halt_[code];
            const auto prior_ts = state.ts_utc_ms;
            if (state.update(ts, *suspend)) {
                if (!*suspend && core::to_iso(core::to_taipei(prior_ts).local.date) == today)
                    tw_resume_after_ts_[code] = ts;
                tw_spike_candidate_.erase(code);
                common_book_.erase(code);
                invalidate_cached_quote(snap_cache_, code, tw_halted(contracts_, tick_halt_, code, today));
            }
        }
        return suspend.value_or(false) || tw_halted(contracts_, tick_halt_, code, today);
    }

    void overlay_tw_cached_locked(const std::string& code, feeds::Quote& q) const {
        const auto today = today_tw();
        const std::int64_t now = deps_.clock.now_utc_ms();
        overlay_quote_halt(q, tw_halted(contracts_, tick_halt_, code, today));
        if (!same_quote_day(q.ts_utc_ms, now, true)) q.tw_rth_open_observed = false;
        if (const auto it = tw_resume_after_ts_.find(code);
            it != tw_resume_after_ts_.end() && q.ts_utc_ms < it->second &&
            core::to_iso(core::to_taipei(it->second).local.date) == today) {
            q.tw_rth_open_observed = false;
        }
        if (!tw_snapshot_time_valid(q.ts_utc_ms, now, today)) {
            q.is_stale = true;
            q.rth_session_ready = false;
        }
    }

    void overlay_tw_fallback_locked(const std::string& code, feeds::Quote& q) const {
        const auto today = today_tw();
        overlay_quote_halt(q, tw_halted(contracts_, tick_halt_, code, today));
        // Only the broker's explicit resume print can qualify at the boundary.
        const auto it = tw_resume_after_ts_.find(code);
        if (it != tw_resume_after_ts_.end() && q.ts_utc_ms <= it->second &&
            core::to_iso(core::to_taipei(it->second).local.date) == today) {
            q.is_stale = true;
            q.rth_session_ready = false;
            q.tw_rth_open_observed = false;
        }
    }

    static core::Px locked_book_price(feeds::Quote& q, const TwContract& contract, const FeedJson& snap, core::Px close) {
        const auto sell = wire_px(field(snap, "sell_price")), buy = wire_px(field(snap, "buy_price"));
        if (contract.limit_down && sell && sell->is_positive() && *sell == *contract.limit_down &&
            (!buy || !buy->is_positive())) {
            q.tw_limit_down_locked = true;
            return *contract.limit_down;
        }
        if (contract.limit_up && buy && buy->is_positive() && *buy == *contract.limit_up &&
            (!sell || !sell->is_positive())) {
            q.tw_limit_up_locked = true;
            return *contract.limit_up;
        }
        return close;
    }

    market::TwFeeParams fees_;
    std::shared_ptr<Guard> guard_;
    std::string handler_key_;
    std::map<std::string, TwContract> contracts_;
    std::string contracts_day_;
    std::string refetch_done_day_;
    std::string refetch_post08_day_;
    std::string refetch_attempt_day_;  // D05-P1-4: tracks failed attempts too so 08:00 failure backs off instead of 0ms spin
    bool refetch_inflight_{false};     // D05-P1-3: single-flight guard while async contract.fetch runs off-strand
    std::int64_t refetch_inflight_gen_{0};
    std::int64_t refetch_last_mono_{0};
    int refetch_attempts_{0};
    std::mutex refetch_mu_;
    std::thread refetch_thread_;
    bool refetch_stopped_{false};
    std::map<std::string, std::tuple<std::string, std::optional<FeedJson>, std::int64_t>> stock_info_cache_;
    std::map<std::string, std::pair<std::int64_t, feeds::Quote>> snap_cache_;
    std::map<std::string, std::pair<std::int64_t, core::Px>> odd_tick_;
    std::map<std::string, OddLotQuote> odd_book_;
    std::map<std::string, std::string> odd_book_day_;
    std::map<std::string, BestBidAsk> common_book_;
    std::map<std::string, std::string> common_book_day_;
    std::map<std::string, QuoteHalt> tick_halt_;
    std::map<std::string, std::int64_t> tw_resume_after_ts_;  // One Taipei-dated resume per code.
    std::map<std::string, SpikeCandidate> tw_spike_candidate_;
    // M5-Fix P2-7: this adapter's OWN last stream time per code {tick Common, tick IntradayOdd, book Common, book
    // IntradayOdd} - the ordering guard of its own caches.  The QuoteBoard is shared with the other tier's adapter: its
    // "older" verdict only gates the board and the board listeners.
    std::map<std::string, std::array<std::int64_t, 4>> own_stream_ts_;
    std::set<std::string> subscribed_;
    std::set<std::string> odd_subscribed_;
    std::vector<std::string> desired_;
    std::map<std::string, LiveBookEvent> snap_book_;
    std::string focus_sym_;
    bool focus_odd_{false};
    std::string focus_active_sym_;
    bool focus_active_odd_{false};
    bool focus_tick_extra_{false};
    bool focus_odd_extra_{false};
    std::mutex sub_rpc_mu_;  // P2-01: serializes sync_subscriptions & set_book_focus RPCs strictly outside mutex_
    struct TwLotHint {
        std::int64_t mult{0};
        std::string symbol;
        core::Action action{core::Action::Buy};
    };
    void remember_lot_mult_locked(const std::string& oid, const std::string& day, const TwLotHint& hint);
    std::map<std::pair<std::string, std::string>, TwLotHint> lot_mult_;  // R11-15 + R12-10: staged & bounded FIFO
    std::vector<std::pair<std::string, std::string>> lot_mult_order_;
    std::string real_tick_after_open_day_;
    std::string contract_update_seen_day_;
    std::int64_t probe_last_mono_{-1'000'000'000};
    bool quote_fallback_{false};
};

}  // namespace gt::broker
