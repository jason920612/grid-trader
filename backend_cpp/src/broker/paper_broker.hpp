// GridTrader route C - in-process simulated broker (backend/brokers/paper.py PaperBroker), US `paper` and TW
// `paper_tw`.
//
//   quotes      the paper MarketDataProvider (override-aware: the slider price drives placement AND later fills).
//   place       qty <= 0 rejected; TW: 1..999 or k*1000 (<= 499 lots) only, DAY -> ROD, ATC refused, odd lots LMT +
//               ROD only, limits snapped to the tick ladder (BUY down / SELL up).  MKT fills at the quote (TW tick
//               nearest, US 2 dp).  A marketable LMT fills IMMEDIATELY AT THE QUOTE; otherwise it rests (TW IOC / FOK
//               are cancelled instead) until get_order_status sees the quote touch the limit (fill at min / max of
//               quote and limit).  ATC always rests and is matched only after that day's close.  A resting order
//               expires once the market date moves past its submission date.  All-or-nothing (no partial fills).
//   fees        US: round(round(px * qty, 2) * fee_rate, 2) (default 0.08 %); TW: compute_tw_order_fees with the
//               account's discount / minimums / tax (odd lot below 1,000 shares).
//   ids         "PPR-" / "PTW-" + 10 upper-case hex chars (the engine re-hydrates resting orders by prefix through
//               restore_resting_order).
//   M5 board    with PaperOptions::board set (gridtrader_cpp --eval-mode event), a FRESH accepted stream trade on the
//               shared QuoteBoard (has_trade, <= board_fresh_ms old) prices quotes, marketable checks, fills and
//               resting-order touches in microseconds: the cached market-data quote (never a network call) supplies
//               the 52W / previous-close context.  A paper slider override always wins; without a fresh board trade
//               the market data path is used exactly as before (board = nullptr: unchanged Python parity).
#pragma once

#include "broker/ibroker.hpp"
#include "core/clock.hpp"
#include "market/calendar_twse.hpp"
#include "market/fees_tw.hpp"
#include "market/quote_board.hpp"

#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>

namespace gt::broker {

struct PaperOptions {
    core::Market market{core::Market::US};
    core::Ratio us_fee_rate = core::Ratio::from_raw(80'000);  // 0.0008 multiplier (0.08 %)
    market::TwFeeParams tw_fees;
    const market::QuoteBoard* board{nullptr};  // M5: the shared real-trade tape (nullptr = market data only)
    std::int64_t board_fresh_ms{60'000};       // a board trade older than this is ignored
};

class PaperBroker final : public IBroker {
public:
    PaperBroker(PaperOptions options, feeds::MarketDataProvider& market_data, const core::IClock& clock,
                const market::TwseCalendarRegistry& calendar);

    [[nodiscard]] core::BrokerType broker_type() const noexcept override;
    BrokerConnectionStatus connect() override;
    void disconnect() override;
    BrokerConnectionStatus get_status() override;

    feeds::Quote get_quote(const std::string& symbol) override;
    std::pair<std::optional<feeds::Quote>, std::optional<std::int64_t>> get_cached_quote_with_age(
        const std::string& symbol) override;
    void prefetch_quotes(const std::vector<std::string>& symbols) override;
    feeds::KbarsResult get_kbars_with_source(const std::string& symbol, int days, bool allow_synthetic,
                                             bool apply_override, const std::string& check_date) override;

    BrokerOrderResult place_order(const BrokerOrderRequest& request) override;
    std::optional<BrokerTradeStatus> get_order_status(const std::string& broker_order_id) override;
    std::pair<bool, std::string> cancel_order(const std::string& broker_order_id) override;
    BrokerCancelOutcome cancel_order_checked(const std::string& id, const CancelTargetHint& hint,
                                              bool force_through_price_conflict = false) override;
    // Re-hydrates a resting order after a restart (never overwrites a known one, never a cancelled id).
    void restore_resting_order(const std::string& broker_order_id, const BrokerOrderRequest& request,
                               const std::string& submitted_date = {});
    [[nodiscard]] std::size_t resting_count() const;
    // M4-C2 strategy_engine.reset_paper_sandbox: forget every resting AND cancelled order
    // (`_resting_orders.clear()`, `_cancelled_ids.clear()`).
    void reset_sandbox();

    core::Money calc_fee(core::Action action, core::Shares qty, core::Px unit_price, const std::string& symbol) const;

private:
    struct Resting {
        BrokerOrderRequest req;
        core::Px limit;
        TifType tif{TifType::Day};
        std::string date;
    };
    [[nodiscard]] bool tw() const noexcept { return opt_.market == core::Market::TW; }
    [[nodiscard]] std::string ccy() const { return tw() ? "NT$" : "$"; }
    std::string new_order_id() const;
    core::Px fill_round(core::Px p, const std::string& symbol) const;
    // M5: the fresh board trade of `sym` over the cached quote context (nullopt: no board / no fresh trade).
    [[nodiscard]] std::optional<feeds::Quote> board_quote(const std::string& sym) const;
    // The quote every pricing decision uses: board_quote() first (when configured), else the market data quote.
    feeds::Quote priced_quote(const std::string& sym);

    PaperOptions opt_;
    feeds::MarketDataProvider& md_;
    const core::IClock& clock_;
    const market::TwseCalendarRegistry& calendar_;
    mutable std::mutex mutex_;
    bool connected_{true};
    std::map<std::string, Resting> resting_;
    std::map<std::string, std::optional<Resting>> cancelled_;
};

}  // namespace gt::broker
