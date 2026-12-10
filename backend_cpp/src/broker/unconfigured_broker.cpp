// GridTrader route C - M4-C2 placeholder Shioaji adapter (see unconfigured_broker.hpp).
#include "broker/unconfigured_broker.hpp"

#include "market/session_tw.hpp"

namespace gt::broker {
namespace {

bool is_sim(core::BrokerType a) { return a == core::BrokerType::ShioajiSim || a == core::BrokerType::ShioajiTwSim; }

}  // namespace

UnconfiguredShioajiBroker::UnconfiguredShioajiBroker(core::BrokerType account, feeds::MarketDataProvider& live_market_data,
                                                     const core::IClock& clock)
    : account_(account), md_(live_market_data), clock_(clock) {}

BrokerConnectionStatus UnconfiguredShioajiBroker::connect() {
    {
        const std::lock_guard<std::mutex> lock(mu_);
        last_error_ = "尚未填入永豐 API Key / Secret Key，請先至設定頁完成設定。";
    }
    return get_status();
}

BrokerConnectionStatus UnconfiguredShioajiBroker::get_status() {
    BrokerConnectionStatus st;
    const bool tw = core::market_of(account_) == core::Market::TW;
    st.broker_type = account_;
    st.connected = false;
    st.account_id = "未連線";  // brokers/shioaji_*.py: _account_id before any login
    if (tw) {
        st.mode_label = is_sim(account_) ? "永豐 Shioaji 台股模擬 (S帳戶)" : "永豐 Shioaji 台股實盤 (S帳戶)";
    } else {
        st.mode_label = is_sim(account_) ? "永豐 Shioaji 美股模擬 (H帳戶)" : "永豐 Shioaji 美股實盤 (H帳戶)";
    }
    st.shioaji_installed = false;
    st.supports_us_subbrokerage = true;
    {
        const std::lock_guard<std::mutex> lock(mu_);
        st.message = last_error_.empty() ? std::string("等待連線") : last_error_;
    }
    st.market = tw ? core::Market::TW : core::Market::US;
    st.currency = tw ? "TWD" : "USD";
    st.maintenance_window = market::is_sinopac_maintenance_window(clock_.now_utc_ms());
    return st;
}

BrokerOrderResult UnconfiguredShioajiBroker::place_order(const BrokerOrderRequest& /*request*/) {
    BrokerOrderResult r;
    r.status = OrderOutcome::Rejected;
    r.message = core::market_of(account_) == core::Market::TW ? "永豐 Shioaji S 帳戶尚未完成連線，無法送出委託。"
                                                              : "永豐 Shioaji H 帳戶尚未完成連線，無法送出委託。";
    return r;
}

std::pair<bool, std::string> UnconfiguredShioajiBroker::cancel_order(const std::string& /*broker_order_id*/) {
    return {false, "永豐 Shioaji 尚未連線，無法撤單"};
}

}  // namespace gt::broker
