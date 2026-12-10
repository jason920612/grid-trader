"""Phase 2 placeholder adapter for Interactive Brokers (ib_async + Cash-Secured Put)."""

from __future__ import annotations

from ..models import BrokerType, KBar, Quote
from .base import (
    BrokerAdapter,
    BrokerConnectionStatus,
    BrokerOrderRequest,
    BrokerOrderResult,
)
from .paper import MarketDataProvider


class IBKRStubBroker(BrokerAdapter):
    broker_type: BrokerType = "ibkr"

    def __init__(self, market_data: MarketDataProvider) -> None:
        self.market_data = market_data

    def connect(self) -> BrokerConnectionStatus:
        return self.get_status()

    def disconnect(self) -> None:
        return None

    def get_status(self) -> BrokerConnectionStatus:
        return BrokerConnectionStatus(
            broker_type="ibkr",
            connected=False,
            account_id="IBKR-PHASE2",
            mode_label="IBKR 盈透證券（預留介面）",
            shioaji_installed=False,
            supports_us_subbrokerage=True,
            message="已預留 ib_async 與 Cash-Secured Put 介面，待 IBKR 簡訊驗證開通後啟用",
        )

    def get_quote(self, symbol: str) -> Quote:
        return self.market_data.get_quote(symbol)

    def get_kbars(self, symbol: str, days: int = 120) -> list[KBar]:
        bars, _ = self.get_kbars_with_source(symbol, days=days, allow_synthetic_fallback=False)
        return bars

    def get_kbars_with_source(
        self,
        symbol: str,
        days: int = 120,
        *,
        allow_synthetic_fallback: bool = False,
        apply_override: bool = False,
        check_et_date: str = "",
    ) -> tuple[list[KBar], str]:
        return self.market_data.get_kbars_with_source(
            symbol,
            days=days,
            allow_synthetic_fallback=False,
            apply_override=False,
            check_et_date=check_et_date,
        )

    def place_order(self, req: BrokerOrderRequest) -> BrokerOrderResult:
        return BrokerOrderResult(
            broker_order_id="",
            status="rejected",
            fill_price=None,
            notional_usd=0.0,
            fee_usd=0.0,
            message="IBKR 實盤模組將於第二階段（完成開戶與 IB Key 綁定後）啟用",
        )
