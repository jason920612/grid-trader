// GridTrader route C - IBKR placeholder (see ibkr_stub.hpp).
#include "broker/ibkr_stub.hpp"

namespace gt::broker {

BrokerConnectionStatus IbkrStubBroker::get_status() {
    BrokerConnectionStatus st;
    st.broker_type = core::BrokerType::Ibkr;
    st.connected = false;
    st.account_id = "IBKR-PHASE2";
    st.mode_label = "IBKR 盈透證券（預留介面）";
    st.shioaji_installed = false;
    st.supports_us_subbrokerage = true;
    st.message = "已預留 ib_async 與 Cash-Secured Put 介面，待 IBKR 簡訊驗證開通後啟用";
    st.market = core::Market::US;
    st.currency = "USD";
    st.maintenance_window = false;  // never the SinoPac window
    return st;
}

BrokerOrderResult IbkrStubBroker::place_order(const BrokerOrderRequest& /*request*/) {
    BrokerOrderResult r;
    r.status = OrderOutcome::Rejected;
    r.message = "IBKR 實盤模組將於第二階段（完成開戶與 IB Key 綁定後）啟用";
    return r;
}

}  // namespace gt::broker
