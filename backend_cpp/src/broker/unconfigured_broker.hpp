// GridTrader route C - M4-C2 placeholder adapter of a Shioaji account WITHOUT credentials (or a server started with
// --no-sidecars): the state backend/brokers/shioaji_{us,tw}.py report before any login.
//
//   status   connected false, message "等待連線" until connect() is tried, then Python's missing-key message
//            "尚未填入永豐 API Key / Secret Key，請先至設定頁完成設定。"; mode label of the account (US H帳戶 / TW S帳戶,
//            模擬 / 實盤); the SinoPac maintenance-window flag; never healthy -> the engine blocks every order BEFORE
//            the broker (BrokerUnhealthy, never counted as a rejection) and no sidecar process is ever started.
//   quotes   the account market's LIVE market data (Yahoo / TWSE free feeds, never price overrides).
// reload_broker() replaces it with the real BrokerFactory adapter once API keys are saved.
#pragma once

#include "broker/ibroker.hpp"
#include "core/clock.hpp"

#include <mutex>
#include <string>

namespace gt::broker {

class UnconfiguredShioajiBroker final : public IBroker {
public:
    UnconfiguredShioajiBroker(core::BrokerType account, feeds::MarketDataProvider& live_market_data, const core::IClock& clock);

    [[nodiscard]] core::BrokerType broker_type() const noexcept override { return account_; }
    BrokerConnectionStatus connect() override;
    void disconnect() override {}
    BrokerConnectionStatus get_status() override;
    bool is_healthy() override { return false; }
    bool check_session_health() override { return false; }
    bool ensure_connected() override { return false; }
    [[nodiscard]] bool applies_sinopac_maintenance_silence() const noexcept override { return true; }

    feeds::Quote get_quote(const std::string& symbol) override { return md_.get_quote(symbol); }
    feeds::KbarsResult get_kbars_with_source(const std::string& symbol, int days, bool /*allow_synthetic*/,
                                             bool /*apply_override*/, const std::string& check_date) override {
        return md_.get_kbars_with_source(symbol, days, false, false, check_date);
    }
    BrokerOrderResult place_order(const BrokerOrderRequest& request) override;
    std::pair<bool, std::string> cancel_order(const std::string& broker_order_id) override;

private:
    core::BrokerType account_;
    feeds::MarketDataProvider& md_;
    const core::IClock& clock_;
    std::mutex mu_;
    std::string last_error_;
};

}  // namespace gt::broker
