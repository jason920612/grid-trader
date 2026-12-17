"""Abstract BrokerAdapter interface enabling seamless switching between Paper, Shioaji US, and IBKR."""

from __future__ import annotations

from abc import ABC, abstractmethod
from dataclasses import dataclass
from decimal import Decimal
from datetime import datetime, timezone
import time
from typing import Callable, Literal, Optional

from ..models import BrokerType, KBar, Quote, TifType


def quote_market_epoch(q: Quote) -> Optional[float]:
    """Parse Quote.timestamp (UTC ISO8601) into epoch seconds, or None if missing/invalid."""
    raw = str(getattr(q, "timestamp", "") or "").strip()
    if not raw:
        return None
    try:
        dt = datetime.fromisoformat(raw.replace("Z", "+00:00"))
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=timezone.utc)
        return dt.timestamp()
    except Exception:
        return None


def fresh_us_source(q: Quote) -> bool:
    stamp = quote_market_epoch(q)
    return stamp is not None and stamp > 0 and abs(time.time() - stamp) <= 60


def fresh_tw_source(q: Quote) -> bool:
    stamp = quote_market_epoch(q)
    return stamp is not None and -60 <= time.time() - stamp <= 900


def is_quote_valuation_stale(
    q: Quote,
    cache_age_sec: Optional[float] = None,
    stale_after_sec: float = 900.0,
) -> bool:
    """P2-3: Unified market-time staleness evaluator for BOTH Shioaji & Yahoo valuation quotes.
    Judges staleness by `q.is_stale`, cache age, AND market quote timestamp (`q.timestamp`) so
    off-hours closing quotes from Shioaji and Yahoo agree 100% across all tabs and endpoints!
    """
    if bool(q.is_stale) or (q.source == "shioaji_us" and not fresh_us_source(q)):
        return True
    if cache_age_sec is not None and cache_age_sec > stale_after_sec:
        return True
    mkt_ts = quote_market_epoch(q)
    if mkt_ts is not None and (time.time() - mkt_ts) > stale_after_sec:
        return True
    return False


@dataclass
class BrokerOrderRequest:
    symbol: str
    action: Literal["BUY", "SELL"]
    quantity: int
    limit_price: float
    order_type: Literal["LMT", "MKT"] = "LMT"
    tif: TifType = "DAY"


# Machine-readable broker error codes carried by `BrokerOrderResult.error_code` (empty = none / legacy adapter).
# `system_maintenance`, `ca_expired`, `rate_limited` and `closing_auction_restricted` are DEFINITELY-NOT-SENT
# rejections (safe to retry later); `outcome_unknown` is the ambiguous "may have reached the exchange" case.
BROKER_ERROR_SYSTEM_MAINTENANCE = "system_maintenance"
BROKER_ERROR_CA_EXPIRED = "ca_expired"
BROKER_ERROR_RATE_LIMITED = "rate_limited"
BROKER_ERROR_OUTCOME_UNKNOWN = "outcome_unknown"
BROKER_ERROR_CLOSING_AUCTION = "closing_auction_restricted"

# `BrokerOrderUpdate.status_detail` for a Shioaji `Inactive` order: non-blocking placement not yet acknowledged.
# It is NOT cancelled (never release reservations / never re-send) and NOT an anomaly (never `needs_review`).
ORDER_DETAIL_INACTIVE_PENDING = "inactive_pending"


@dataclass
class BrokerOrderResult:
    broker_order_id: str
    status: Literal["submitted", "filled", "rejected", "unknown"]
    fill_price: Optional[float]
    notional_usd: float
    fee_usd: float
    message: str = ""
    error_code: str = ""
    initial_update: Optional["BrokerOrderUpdate"] = None


@dataclass(frozen=True)
class BrokerDeal:
    """One execution in shares. Zero denotes a missing price on a tentative TW report."""
    quantity: Decimal
    price: Decimal
    seq: str = ""
    ts_utc_ms: Optional[int] = None
    orig_idx: int = 0


@dataclass
class BrokerOrderUpdate:
    broker_order_id: str
    symbol: str
    action: Literal["BUY", "SELL"]
    status: Literal["submitted", "partially_filled", "filled", "cancelled", "rejected", "unknown"]
    order_qty: int
    filled_qty: int = 0
    avg_fill_price: Optional[float] = None
    limit_price: Optional[float] = None
    deals_qty: int = 0
    price_is_tentative: bool = False
    has_fractional_fill: bool = False
    exact_filled_qty: Optional[float] = None
    message: str = ""
    status_detail: str = ""
    exact_avg_fill_price: Optional[Decimal] = None
    exact_cum_value: Optional[Decimal] = None
    exact_cum_gross: Optional[Decimal] = None
    priced_filled_qty: Decimal = Decimal(0)
    deal_min_price: Optional[Decimal] = None
    deal_max_price: Optional[Decimal] = None
    unpriced_deals_present: bool = False
    avg_price_is_fallback: bool = False
    unproven_working: bool = False
    unverified_cancel: bool = False
    cancel_evidence_conflict: bool = False
    deal_data_anomaly: bool = False
    deal_conflict: bool = False
    price_conflict: bool = False
    identity_conflict: bool = False
    price_corroborated: bool = False
    raw_avg_fill_price: Optional[Decimal] = None
    trade_date_ymd: str = ""
    sdk_report: bool = False
    sdk_deal_avg: Optional[Decimal] = None
    lot_multiplier: Optional[int] = None
    deals: tuple[BrokerDeal, ...] = ()
    # A quarantined average may hide an otherwise definite working status.
    price_conflict_working: bool = False
    deal_market_dates: tuple[str, ...] = ()
    account_identity: tuple[str, str, str] = ("", "", "")
    cancel_quantity: Optional[Decimal] = None
    tw_auto_cancel: bool = False
    wire_order_quantity: Optional[Decimal] = None
    zero_deals_confirmed: bool = False

    def cancel_conserved(self) -> bool:
        """Use exact share quantities. Only the TW IOC/FOK wire exception permits a zero total."""
        if self.status not in ("cancelled", "rejected") and not self.unverified_cancel:
            return True
        try:
            filled = Decimal(str(self.exact_filled_qty if self.exact_filled_qty is not None else self.filled_qty))
            if not filled.is_finite() or filled < 0 or int(filled) != self.filled_qty:
                return False
            if self.status == "rejected":
                return not (filled or self.has_fractional_fill or self.deals_qty or self.priced_filled_qty or self.deals)
            if self.tw_auto_cancel and self.status == "cancelled" and self.lot_multiplier is not None:
                return (self.wire_order_quantity == 0 and self.zero_deals_confirmed
                        and self.cancel_quantity in (None, 0)
                        and not (filled or self.has_fractional_fill or self.deals_qty or self.priced_filled_qty
                                 or self.deals or self.deal_data_anomaly or self.cancel_evidence_conflict))
            if self.order_qty <= 0 or int(self.order_qty) != self.order_qty or self.cancel_quantity is None:
                return False
            cancelled = Decimal(str(self.cancel_quantity))
            return (cancelled.is_finite() and cancelled >= 0 and filled <= self.order_qty
                    and all(v == v.quantize(Decimal("1e-8")) for v in (filled, cancelled))
                    and (self.lot_multiplier is None or (filled % self.lot_multiplier == 0
                                                         and cancelled % self.lot_multiplier == 0))
                    and filled + cancelled == self.order_qty)
        except (ArithmeticError, TypeError, ValueError, OverflowError):
            return False


@dataclass
class OddLotQuote:
    """Taiwan intraday odd-lot (盤中零股) book, kept apart from the common-lot book (never mixed into `Quote`)."""

    symbol: str
    ask1: Optional[float] = None
    bid1: Optional[float] = None
    last: Optional[float] = None
    ask1_volume: int = 0
    bid1_volume: int = 0
    book_age_sec: Optional[float] = None
    trade_age_sec: Optional[float] = None


@dataclass
class QuoteLiveness:
    """Separates "is the broker's market-data stream alive" from "when did THIS symbol last trade".

    TW locked-limit exits also require a recent source timestamp and today's contract.
    """

    stream_alive: bool = False
    stream_age_sec: Optional[float] = None
    symbol_session_today: bool = False
    message: str = ""


@dataclass
class BrokerPosition:
    symbol: str
    quantity: int
    avg_price: float = 0.0
    last_price: float = 0.0
    fractional_quantity: float = 0.0
    # Wave 2 (A3): Taiwan `StockPosition.yd_quantity` (shares held since yesterday = sellable today); None = unknown
    yd_quantity: Optional[int] = None


@dataclass
class DispositionInfo:
    """Wave 2 (A4): Shioaji 1.8.0 contract disposition (處置股) fields. `level == 0` = not a disposition stock."""

    level: int = 0
    match_interval_min: int = 0
    max_lots_single_order: int = 0
    max_lots_total_orders: int = 0
    prepay_ratio: float = 0.0

    @property
    def active(self) -> bool:
        return self.level > 0 or self.prepay_ratio > 0

    def needs_prepay(self, quantity: int) -> bool:
        """Prepayment (預收款券) is required: an explicit prepay ratio, or the order exceeds a lot threshold."""
        if not self.active:
            return False
        if self.prepay_ratio > 0:
            return True
        lots = max(int(quantity), 0) / 1000.0
        if self.max_lots_single_order > 0 and lots > self.max_lots_single_order:
            return True
        if self.max_lots_total_orders > 0 and lots > self.max_lots_total_orders:
            return True
        return False


@dataclass(frozen=True)
class BrokerSettlement:
    date: str = ""
    amount: float = 0.0
    t_day: Optional[int] = None
    currency: str = "TWD"


@dataclass
class BrokerAccountBalance:
    currency: str = "USD"
    available_cash_usd: float = 0.0
    total_cash_usd: Optional[float] = None
    pending_settlement_usd: float = 0.0
    pending_payable_usd: float = 0.0
    pending_receivable_usd: float = 0.0
    settlement_verified: bool = True
    raw_status: str = ""
    message: str = ""
    settlement_rows: tuple[BrokerSettlement, ...] = ()
    buy_settlements_prefunded: bool = False


@dataclass
class BrokerConnectionStatus:
    broker_type: BrokerType
    connected: bool
    account_id: str
    mode_label: str
    shioaji_installed: bool = False
    supports_us_subbrokerage: bool = True
    degraded: bool = False
    quote_fallback_active: bool = False
    message: str = ""
    market: str = "US"
    currency: str = "USD"
    subscribed_count: int = 0
    subscription_limit: int = 150
    usage_bytes: Optional[int] = None
    usage_limit_bytes: Optional[int] = None
    usage_remaining_bytes: Optional[int] = None
    usage_connections: Optional[int] = None
    # Active-request telemetry (push-first quota saver): broker `snapshots()` calls vs free-source reads
    snapshot_requests: int = 0
    snapshot_symbols_requested: int = 0
    free_quote_requests: int = 0
    browse_cache_hits: int = 0
    quiet_hold_hits: int = 0
    quote_quiet_mode: bool = False
    # CA certificate expiry (Shioaji `get_ca_expiretime`): ISO date, whole days left, <=30-day warning, expired flag
    ca_expire_at: Optional[str] = None
    ca_days_left: Optional[int] = None
    ca_expiry_warning: bool = False
    ca_expired: bool = False
    # SinoPac daily maintenance window (06:00-08:00 Asia/Taipei): reconnects back off silently
    maintenance_window: bool = False


class BrokerAdapter(ABC):
    broker_type: BrokerType

    @abstractmethod
    def connect(self) -> BrokerConnectionStatus:
        ...

    @abstractmethod
    def disconnect(self) -> None:
        ...

    @abstractmethod
    def get_status(self) -> BrokerConnectionStatus:
        ...

    @abstractmethod
    def get_quote(self, symbol: str) -> Quote:
        ...

    def get_cached_quote(self, symbol: str) -> Optional[Quote]:
        """Zero-network read-only cached quote lookup for fast cross-account valuation."""
        return None

    def get_cached_quote_with_age(self, symbol: str) -> tuple[Optional[Quote], Optional[float]]:
        """Zero-network cached quote plus approximate cache age in seconds (for freshness comparison)."""
        return self.get_cached_quote(symbol), None

    @abstractmethod
    def get_kbars(self, symbol: str, days: int = 120) -> list[KBar]:
        ...

    def get_kbars_with_source(
        self,
        symbol: str,
        days: int = 120,
        *,
        allow_synthetic_fallback: bool = False,
        apply_override: bool = True,
        check_et_date: str = "",
    ) -> tuple[list[KBar], str]:
        """Return `(bars, source)` where `source` is `'yahoo'`, `'broker'`, `'simulated'`, or `'unavailable'`.
        Live brokers MUST override this to avoid silently returning random-walk synthetic bars!
        """
        bars = self.get_kbars(symbol, days=days)
        return bars, ("broker" if bars else "unavailable")

    @abstractmethod
    def place_order(self, req: BrokerOrderRequest) -> BrokerOrderResult:
        ...

    def cancel_order(self, broker_order_id: str) -> tuple[bool, str]:
        return True, f"已送出撤單請求 {broker_order_id}"

    def get_order_status(self, broker_order_id: str) -> Optional[BrokerOrderUpdate]:
        return None

    def sync_open_orders(
        self, order_ids: list[str], *, force: bool = True
    ) -> dict[str, BrokerOrderUpdate]:
        _ = force
        res: dict[str, BrokerOrderUpdate] = {}
        for oid in order_ids:
            upd = self.get_order_status(oid)
            if upd is not None:
                res[oid] = upd
        return res

    def list_all_trades(self) -> list[BrokerOrderUpdate]:
        """Return all known broker trades for matching unknown/pending_submit orders."""
        return []

    def list_positions(self) -> Optional[list[BrokerPosition]]:
        """Return broker-reported live positions for reconciliation, or None for local Paper mode."""
        return None

    def get_account_balance(self) -> Optional[BrokerAccountBalance]:
        """Return broker-reported USD settlement cash / buying power, or None if unsupported / Paper mode."""
        return None

    def supports_live_balance_check(self) -> bool:
        """True when this broker supports authoritative live USD balance verification (fail-closed BUY gate)."""
        return False

    def is_healthy(self) -> bool:
        st = self.get_status()
        return bool(st.connected and not st.degraded)

    def check_session_health(self) -> bool:
        """Lightweight periodic session liveness check so idle disconnects self-heal proactively."""
        return self.is_healthy()

    def ensure_connected(self) -> bool:
        return self.is_healthy()

    def prefetch_quotes(self, symbols: list[str]) -> None:
        return None

    def get_browse_quote(self, symbol: str) -> Quote:
        """Read-only browsing quote (watchlist / K-line pages). Live brokers override this so browsing NEVER
        spends active broker snapshot quota; the default simply reuses `get_quote()`."""
        return self.get_quote(symbol)

    def prefetch_browse_quotes(self, symbols: list[str]) -> None:
        """Warm browsing quotes; live brokers override with zero-active-request free sources."""
        self.prefetch_quotes(symbols)

    def sync_subscriptions(
        self,
        symbols: list[str],
        *,
        priority_symbols: Optional[list[str]] = None,
        odd_lot_symbols: Optional[list[str]] = None,
    ) -> int:
        """Synchronize passive real-time market-data subscriptions to avoid active polling traffic.
        `odd_lot_symbols` (Taiwan only) additionally need the separate intraday odd-lot tick + bid/ask streams."""
        _ = (symbols, priority_symbols, odd_lot_symbols)
        return 0

    def get_odd_lot_quote(self, symbol: str) -> Optional[OddLotQuote]:
        """Taiwan intraday odd-lot book (best ask/bid + last odd print); None when unsupported or unavailable."""
        _ = symbol
        return None

    def get_best_bid_ask(
        self, symbol: str
    ) -> Optional[tuple[Optional[float], Optional[float], Optional[float]]]:
        """Zero-network L1 best bid/ask snapshot `(bid1, ask1, age_sec)` from streaming book when available."""
        _ = symbol
        return None

    def get_disposition_info(self, symbol: str) -> Optional[DispositionInfo]:
        """Taiwan disposition-stock (處置股) contract fields; None = unsupported / not a disposition stock."""
        _ = symbol
        return None

    def reserve_stock(self, symbol: str, shares: int) -> tuple[bool, str]:
        """Taiwan disposition SELL prepayment: reserve (圈券) `shares` before the sell order is placed."""
        _ = (symbol, shares)
        return False, "此券商不支援處置股預收券（reserve_stock）"

    def get_reference_price(self, symbol: str) -> Optional[float]:
        """Today's exchange reference price (TW contract `reference` = previous close, ex-right adjusted)."""
        _ = symbol
        return None

    def quote_liveness(self, symbol: str) -> Optional[QuoteLiveness]:
        """Stream heartbeat + today's-contract evidence for `symbol`; None = unsupported (callers stay strict)."""
        _ = symbol
        return None

    def last_order_poll_ok_mono(self) -> Optional[float]:
        """Monotonic time of the last SUCCESSFUL full order poll (None = adapter does not track it)."""
        return None

    def get_api_usage(self, force: bool = False) -> Optional[dict]:
        """Return cached broker API traffic quota telemetry when supported."""
        _ = force
        return None

    def set_order_callback(
        self, callback: Optional[Callable[[BrokerOrderUpdate], None]]
    ) -> None:
        return None

    def set_sync_trigger(self, trigger: Optional[Callable[[], None]]) -> None:
        return None
