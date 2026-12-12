// GridTrader route C - the broker interface (backend/brokers/base.py BrokerAdapter).
//
// Every broker - PaperBroker (paper / paper_tw), ShioajiTWBroker, ShioajiUSBroker (via the out-of-process sidecar)
// and IbkrStubBroker - implements IBroker.  Defaults mirror the Python base class exactly (e.g. reserve_stock says
// "not supported", cancel_order reports a sent request, list_positions / balances are unknown = nullopt).
// Methods may block on network / sidecar RPCs; they are called from engine worker threads, never the net thread.
#pragma once

#include "broker/broker_types.hpp"
#include "market/feeds/feed_types.hpp"
#include "market/feeds/market_data_provider.hpp"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gt::broker {

class IBroker {
public:
    virtual ~IBroker() = default;

    [[nodiscard]] virtual core::BrokerType broker_type() const noexcept = 0;
    [[nodiscard]] core::Market market() const noexcept { return core::market_of(broker_type()); }

    // ---------------------------------------------------------------------------------------- connection
    virtual BrokerConnectionStatus connect() = 0;
    virtual void disconnect() = 0;
    virtual BrokerConnectionStatus get_status() = 0;
    virtual bool is_healthy() {
        const auto st = get_status();
        return st.connected && !st.degraded;
    }
    virtual bool check_session_health() { return is_healthy(); }
    virtual bool ensure_connected() { return is_healthy(); }
    // Non-blocking reconnect variant for AccountActor strand monitor: triggers background login without freezing the strand.
    virtual bool ensure_connected_nonblocking() { return ensure_connected(); }
    // M4 P1-1: the next connect() really logs in again (reload / manual reconnect) instead of reusing a cached,
    // possibly dead, shared login.  No-op for brokers without a session.
    virtual void request_relogin() {}
    // M4 P1-2: bumped whenever the broker lost its quote streams without the desired symbol set changing (a forced
    // re-login of the shared session, a reconnect): the engine then re-applies its subscription plan.
    [[nodiscard]] virtual std::uint64_t subscription_epoch() const { return 0; }
    [[nodiscard]] virtual bool supports_live_balance_check() const { return false; }
    // The SinoPac 06:00-08:00 maintenance window silences outage alerts ONLY for Shioaji accounts (an IBKR / paper
    // outage in that window is a real outage).
    [[nodiscard]] virtual bool applies_sinopac_maintenance_silence() const noexcept { return false; }
    virtual std::optional<ApiUsage> get_api_usage(bool /*force*/ = false) { return std::nullopt; }
    virtual std::optional<std::int64_t> ca_expire_utc_ms() { return std::nullopt; }

    // ------------------------------------------------------------------------------------------- quotes
    virtual feeds::Quote get_quote(const std::string& symbol) = 0;
    virtual std::optional<feeds::Quote> get_cached_quote(const std::string& symbol) {
        return get_cached_quote_with_age(symbol).first;
    }
    virtual std::pair<std::optional<feeds::Quote>, std::optional<std::int64_t>> get_cached_quote_with_age(
        const std::string& /*symbol*/) {
        return {std::nullopt, std::nullopt};
    }
    virtual feeds::Quote get_browse_quote(const std::string& symbol) { return get_quote(symbol); }
    virtual void prefetch_quotes(const std::vector<std::string>& /*symbols*/) {}
    virtual feeds::KbarsResult get_kbars_with_source(const std::string& symbol, int days = 120,
                                                     bool allow_synthetic = false, bool apply_override = true,
                                                     const std::string& check_date = {}) = 0;
    virtual std::int64_t sync_subscriptions(const std::vector<std::string>& /*symbols*/,
                                            const std::vector<std::string>& /*priority*/ = {},
                                            const std::vector<std::string>& /*odd_lot*/ = {}) {
        return 0;
    }
    virtual std::optional<OddLotQuote> get_odd_lot_quote(const std::string& /*symbol*/) { return std::nullopt; }
    virtual std::optional<BestBidAsk> get_best_bid_ask(const std::string& /*symbol*/) { return std::nullopt; }
    // Focused single-symbol order book subscription (1-3 extra streams max; no-op on non-streaming brokers).
    virtual bool set_book_focus(const std::string& /*symbol*/, bool /*intraday_odd*/ = false) { return false; }
    // Cached L1 bid/ask hint parsed from the latest snapshot (useful off-hours before stream BidAsk arrives).
    virtual std::optional<LiveBookEvent> snapshot_book_hint(const std::string& /*symbol*/) { return std::nullopt; }
    // Independent fresh snapshot cross-check bypassing StreamTick snap_cache_ (REG-P1-01: distinguishes real earnings
    // gaps from single-tick spikes on unfocused symbols without live BBO).
    virtual std::optional<feeds::Quote> verify_live_snapshot_quote(const std::string& /*symbol*/) { return std::nullopt; }
    virtual std::optional<QuoteLiveness> quote_liveness(const std::string& /*symbol*/) { return std::nullopt; }
    virtual std::optional<core::Px> get_reference_price(const std::string& /*symbol*/) { return std::nullopt; }
    virtual std::pair<std::optional<core::Px>, std::optional<core::Px>> get_price_limits(const std::string& /*s*/) {
        return {std::nullopt, std::nullopt};
    }
    virtual std::optional<MarketOpenEvidence> market_open_evidence() { return std::nullopt; }
    virtual std::optional<bool> probe_market_activity_today() { return std::nullopt; }

    // ------------------------------------------------------------------------------------------- orders
    virtual BrokerOrderResult place_order(const BrokerOrderRequest& request) = 0;
    virtual std::pair<bool, std::string> cancel_order(const std::string& broker_order_id) {
        return {true, "已送出撤單請求 " + broker_order_id};
    }
    virtual std::optional<BrokerTradeStatus> get_order_status(const std::string& /*broker_order_id*/) {
        return std::nullopt;
    }
    virtual std::map<std::string, BrokerTradeStatus> sync_open_orders(const std::vector<std::string>& ids,
                                                                       bool /*force*/ = true) {
        std::map<std::string, BrokerTradeStatus> out;
        for (const std::string& id : ids) {
            if (auto st = get_order_status(id)) out.emplace(id, std::move(*st));
        }
        return out;
    }
    virtual std::vector<BrokerTradeStatus> list_all_trades() { return {}; }
    virtual std::optional<std::int64_t> last_order_poll_ok_mono() { return std::nullopt; }
    virtual void set_order_callback(std::function<void(const BrokerTradeStatus&)> /*cb*/) {}
    virtual void set_sync_trigger(std::function<void()> /*trigger*/) {}
    // P1-04 + REG-P1-01: strand-confirmed reconnect resync hand-off (IBroker defaults; ShioajiBrokerBase overrides).
    // session_connected_for_recovery() excludes resync_pending_ so startup recovery can settle SQLite and unlock is_healthy().
    [[nodiscard]] virtual bool session_connected_for_recovery() { return is_healthy(); }
    [[nodiscard]] virtual std::int64_t session_generation() const noexcept { return 0; }
    virtual void complete_strand_resync(std::int64_t /*expected_gen*/) {}

    // ------------------------------------------------------------------------------------------ account
    virtual std::optional<std::vector<BrokerPosition>> list_positions() { return std::nullopt; }
    virtual std::optional<BrokerAccountBalance> get_account_balance() { return std::nullopt; }
    virtual std::optional<DispositionInfo> get_disposition_info(const std::string& /*symbol*/) { return std::nullopt; }
    virtual std::pair<bool, std::string> reserve_stock(const std::string& /*symbol*/, core::Shares /*shares*/) {
        return {false, "此券商不支援處置股預收券（reserve_stock）"};
    }

protected:
    IBroker() = default;
    IBroker(const IBroker&) = default;
    IBroker& operator=(const IBroker&) = default;
};

}  // namespace gt::broker
