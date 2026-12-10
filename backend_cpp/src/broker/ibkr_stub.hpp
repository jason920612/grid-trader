// GridTrader route C - IBKR placeholder broker (backend/brokers/ibkr_stub.py).
//
// Never connected; every order is rejected with the phase-2 notice; quotes / K-bars come from the LIVE market data
// (no overrides, no synthetic bars).  It does NOT apply the SinoPac 06:00-08:00 maintenance silence: an IBKR outage
// in that window is a real outage (maintenance_window stays false, applies_sinopac_maintenance_silence() false).
#pragma once

#include "broker/ibroker.hpp"

namespace gt::broker {

class IbkrStubBroker final : public IBroker {
public:
    explicit IbkrStubBroker(feeds::MarketDataProvider& live_market_data) : md_(live_market_data) {}

    [[nodiscard]] core::BrokerType broker_type() const noexcept override { return core::BrokerType::Ibkr; }
    BrokerConnectionStatus connect() override { return get_status(); }
    void disconnect() override {}
    BrokerConnectionStatus get_status() override;
    bool is_healthy() override { return false; }
    bool check_session_health() override { return false; }
    bool ensure_connected() override { return false; }

    feeds::Quote get_quote(const std::string& symbol) override { return md_.get_quote(symbol); }
    feeds::KbarsResult get_kbars_with_source(const std::string& symbol, int days, bool /*allow_synthetic*/,
                                             bool /*apply_override*/, const std::string& check_date) override {
        return md_.get_kbars_with_source(symbol, days, false, false, check_date);
    }
    BrokerOrderResult place_order(const BrokerOrderRequest& request) override;

private:
    feeds::MarketDataProvider& md_;
};

}  // namespace gt::broker
