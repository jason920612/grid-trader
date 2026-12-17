"""SinoPac Securities Shioaji v1.8+ Taiwan Stock (TWSE / TPEx, S Account) adapter.

Design principles:
- Share-first UX: ALL callers (`StrategyEngine`, ledger, UI) operate strictly in **shares (股)**, hiding "張" completely.
  - `1..999` shares -> transparently routed to `StockOrderLot.IntradayOdd` (`LMT` + `ROD`)
  - Exact multiples of `1,000` shares -> transparently routed to `StockOrderLot.Common` (`quantity = qty // 1000`)
  - Broker order/deal updates & `list_positions(..., unit=Unit.Share)` always normalize back to exact shares (股).
- Streaming-first traffic optimization (0 daily quota bytes for subscribed ticks!):
  - Registers `set_on_tick_stk_v1_callback` + `subscribe(contract, quote_type=QuoteType.Tick, version=QuoteVersion.v1)`
    capped at 150 symbols, with seed-once batched `snapshots()` and long fallback TTLs.
  - Skips `simtrade=True` pre-open / closing simulated matching ticks so synthetic prints never trigger live orders.
  - Callback-driven order sync throttling (`update_status()` skipped when callback is active and no event arrived).
  - Cached 5-minute `api.usage()` quota telemetry exposed on `BrokerConnectionStatus`.
"""

from __future__ import annotations

import logging
import math
import threading
import time
from datetime import datetime, time as dtime, timezone
from decimal import Decimal, InvalidOperation
from typing import Any, Callable, Literal, Optional

logger = logging.getLogger(__name__)

from ..engine.calculator import (
    compute_tw_order_fees,
    is_valid_tw_order_qty,
    round_tw_price,
)
from ..engine.market_hours import TW_TZ, is_sinopac_maintenance_window, is_twse_trading_day
from ..engine.tw_settlement import civil_date
from ..models import AppSettings, BrokerType, KBar, Quote
from .base import (
    OddLotQuote,
    QuoteLiveness,
    BrokerAccountBalance,
    BrokerSettlement,
    BrokerAdapter,
    BrokerConnectionStatus,
    BrokerOrderRequest,
    BrokerOrderResult,
    BrokerOrderUpdate,
    BrokerPosition,
    DispositionInfo,
    is_quote_valuation_stale,
    quote_market_epoch,
)
from .paper import MarketDataProvider
from .shioaji_common import (
    ERROR_CODE_FOR_KIND,
    SYSTEM_MAINTENANCE_BLOCK_SEC,
    balance_fetch_ok,
    ca_status_fields,
    classify_place_order_exception,
    inspect_cancel_response,
    parse_execution,
    stage_snapshots,
    account_identity,
    owns_account, account_error, session_account_ok, overlay_halt,
    cancel_target_matches,
    _trade_day,
    map_shioaji_status,
    read_ca_expiry,
)
from .shioaji_quota import QUIET_HOLD_TTL_SEC, ShioajiQuotaMixin

# Liquid heartbeat contract: always ticks within seconds of 09:00 on a real trading day (stream liveness + open facts)
TW_HEARTBEAT_SYMBOLS: tuple[str, ...] = ("2330",)
STREAM_ALIVE_MAX_AGE_SEC = 90.0


def _settlement_row(raw: Any) -> BrokerSettlement:
    """Keep dated rows (including zero placeholders) separate from the pending balance totals."""
    amount = float(getattr(raw, "amount", None))
    code = getattr(raw, "currency", None)
    currency = str(getattr(code, "value", code) or "TWD").strip().upper()
    if not math.isfinite(amount) or currency not in ("TWD", "NTD"):
        raise ValueError("無效的台股交割金額或幣別")
    token = str(getattr(raw, "T", "")).strip()
    offset = int(token) if token in ("0", "1", "2", "3", "4", "5") else None
    day = civil_date(getattr(raw, "date", ""))
    if amount and day is None and offset is None:
        raise ValueError("台股交割明細缺少有效日期及交割天數")
    return BrokerSettlement(date=day.isoformat() if day else "", amount=amount,
                            t_day=offset, currency=currency)


class ShioajiTWBroker(ShioajiQuotaMixin, BrokerAdapter):
    """BrokerAdapter wrapping SinoPac Shioaji SDK == 1.8.0 for Taiwan stocks (S account)."""

    def __init__(
        self,
        settings: AppSettings,
        market_data: MarketDataProvider,
        *, ledger=None,
    ) -> None:
        self._ledger = ledger
        self.settings = settings
        self.market_data = market_data
        self.broker_type: BrokerType = (
            "shioaji_tw_sim" if settings.shioaji_simulation else "shioaji_tw_live"
        )
        self._api: Any = None
        self._tw_account: Any = None
        self._pinned_account_identity: tuple[str, str, str] | None = None
        self._connected: bool = False
        self._degraded: bool = False
        self._quote_fallback_active: bool = False
        self._consecutive_sync_errors: int = 0
        self._balance_error_count: int = 0
        self._consecutive_quote_errors: int = 0
        self._quote_error_symbols: set[str] = set()
        self._session_gen: int = 0
        self._connected_at_mono: float = 0.0
        self._reconnect_attempts: int = 0
        self._next_reconnect_mono: float = 0.0
        self._last_broker_ok_mono: float = 0.0
        self._last_health_probe_mono: float = 0.0
        self._health_probe_interval_sec: float = 300.0
        self._last_error: str = ""
        self._account_id: str = "未連線"
        self._active_trades: dict[str, Any] = {}
        self._order_lot_mult_by_id: dict[tuple[str, str], int] = {}
        self._contract_cache: dict[str, Any] = {}
        self._contract_cache_tw_date: str = ""
        self._contract_refetch_tw_date: str = ""
        self._contract_refetch_post08_tw_date: str = ""
        self._contract_refetch_done_tw_date: str = ""
        self._contract_refetch_last_mono: float = 0.0
        self._contract_refetch_attempts_today: int = 0
        self._tick_halt_tw_date: dict[str, tuple[str, bool, float]] = {}
        self._snap_cache: dict[str, tuple[float, Quote]] = {}
        self._snap_ttl_sec: float = 15.0
        self._subscribed_snap_ttl_sec: float = 60.0
        self._offhours_subscribed_snap_ttl_sec: float = 180.0
        self._order_callback: Optional[Callable[[BrokerOrderUpdate], None]] = None
        self._sync_trigger: Optional[Callable[[], None]] = None
        self._sync_timer_lock = threading.Lock()
        self._sync_pending: bool = False
        # Streaming subscriptions & API traffic optimization (0 quota bytes!)
        self._sub_lock = threading.RLock()
        self._subscription_limit: int = 150
        self._subscribed_symbols: dict[str, Any] = {}
        self._desired_symbols: list[str] = []
        self._last_stream_mono: float = 0.0
        self._stream_tick_count: int = 0
        self._order_callback_registered: bool = False
        self._trades_dirty: bool = True
        self._last_trade_poll_mono: float = 0.0
        self._trade_poll_min_interval_sec: float = 25.0
        self._cached_trade_updates: dict[str, BrokerOrderUpdate] = {}
        self._dated_trade_updates: dict[str, dict[str, BrokerOrderUpdate]] = {}
        # Cached api.usage() telemetry (5-minute TTL, zero network I/O on get_status())
        self._usage_cache: Optional[dict] = None
        self._usage_fetched_mono: float = 0.0
        self._usage_ttl_sec: float = 300.0
        self.market = "TW"
        # P0-6: intraday odd-lot (IntradayOdd) streams kept strictly apart from the common-lot book
        self._odd_subscribed: dict[str, Any] = {}
        self._desired_odd_symbols: list[str] = []
        self._odd_tick_cache: dict[str, tuple[Optional[float], float]] = {}  # code -> (source mono, last odd price)
        self._odd_bidask_cache: dict[str, tuple[float, dict[str, Any]]] = {}
        self._bidask_cache: dict[str, tuple[float, dict[str, Any]]] = {}
        # Open facts (typhoon / unscheduled closure detection)
        self._real_tick_after_open_tw_date: str = ""
        self._contract_update_date_seen: str = ""
        # Phase 19 red-team P0-3: throttled "is today's contract out yet?" probe from `market_open_evidence()`
        self._contract_probe_last_mono: float = -1e9
        # Phase 19 red-team P1-3: Shioaji 1.8.0 v2 `StockInfo` (disposition_* fields) cached per Taipei day
        self._stock_info_cache: dict[str, tuple[Any, ...]] = {}
        self._stock_info_warn_day: dict[str, str] = {}
        # Phase 19 red-team P1-6: one Unit.Share vs Unit.Common `yd_quantity` cross-check per login / day
        self._yd_unit_verdict: tuple[str, int, str] = ("", -1, "")
        # P0-3 / P0-4: maintenance short-circuit, CA expiry
        self._maintenance_block_until_mono: float = 0.0
        self._ca_expire_at: Optional[datetime] = None
        self._ca_expired_flag: bool = False
        self._ca_checked_mono: float = 0.0
        self._init_quota_state()

    @staticmethod
    def _import_shioaji() -> Optional[Any]:
        try:
            import shioaji as sj  # type: ignore
            return sj
        except Exception:
            return None

    def connect(self) -> BrokerConnectionStatus:
        sj = self._import_shioaji()
        if sj is None:
            self._connected = False
            self._last_error = (
                '尚未安裝 shioaji 套件。請於後端虛擬環境執行：pip install "shioaji==1.8.0"。'
            )
            return self.get_status()

        if not self.settings.shioaji_api_key or not self.settings.shioaji_secret_key:
            self._connected = False
            self._last_error = "尚未填入永豐 API Key / Secret Key，請先至設定頁完成設定（或一鍵從永豐美股帶入）。"
            return self.get_status()

        if not self.settings.shioaji_simulation and (
            not self.settings.shioaji_ca_path or not self.settings.shioaji_ca_password
        ):
            self._connected = False
            self._last_error = "永豐台股實盤必須設定 CA 憑證路徑 (.pfx) 與密碼，否則禁止連線下單。"
            return self.get_status()

        api: Any = None
        logged_in = False
        try:
            api = sj.Shioaji(simulation=self.settings.shioaji_simulation)
            accounts = api.login(
                api_key=self.settings.shioaji_api_key,
                secret_key=self.settings.shioaji_secret_key,
            )
            logged_in = True

            if self.settings.shioaji_ca_path and self.settings.shioaji_ca_password:
                ca_res = api.activate_ca(
                    ca_path=self.settings.shioaji_ca_path,
                    ca_passwd=self.settings.shioaji_ca_password,
                    person_id=self.settings.shioaji_person_id or None,
                )
                if ca_res is False:
                    self._safe_logout(api)
                    self._api = None
                    self._tw_account = None
                    self._connected = False
                    self._last_error = "永豐 CA 憑證啟用失敗（activate_ca 回傳 False），請確認 .pfx 路徑、密碼與身分證字號"
                    return self.get_status()

            # Locate Taiwan Stock S account (`api.stock_account`, AccountType.S)
            tw_acc = getattr(api, "stock_account", None)
            if tw_acc is None:
                for acc in accounts or []:
                    cls_name = type(acc).__name__.upper()
                    raw_type = getattr(acc, "account_type", "")
                    acc_val = str(getattr(raw_type, "value", raw_type) or "").upper()
                    if (
                        ("STOCK" in cls_name and "INTL" not in cls_name)
                        or acc_val == "S"
                        or str(raw_type).upper().endswith(".S")
                    ):
                        tw_acc = acc
                        break

            if tw_acc is None:
                self._safe_logout(api)
                self._api = None
                self._tw_account = None
                self._connected = False
                self._account_id = "未偵測到 S 台股證券帳戶"
                self._last_error = (
                    "已登入永豐 API，但未偵測到台股證券 S 帳戶，請確認已完成永豐台股開戶與 API 啟用。"
                )
                return self.get_status()

            error = account_error(self, tw_acc, "S")
            if error:
                self._safe_logout(api)
                self._api = None
                self._tw_account = None
                self._connected = False
                self._last_error = error
                return self.get_status()
            self._pinned_account_identity = account_identity(tw_acc)

            self._api = api
            self._tw_account = tw_acc
            self._session_gen += 1
            session_gen = self._session_gen
            now_mono = time.monotonic()
            self._connected = True
            self._degraded = False
            self._consecutive_sync_errors = 0
            self._consecutive_quote_errors = 0
            self._quote_error_symbols.clear()
            self._connected_at_mono = now_mono
            self._last_broker_ok_mono = now_mono
            self._last_health_probe_mono = now_mono
            self._active_trades.clear()
            self._order_lot_mult_by_id.clear()
            now_tw_conn = datetime.now(TW_TZ)
            conn_tw_date = now_tw_conn.date().isoformat()
            self._contract_cache.clear()
            self._contract_cache_tw_date = conn_tw_date
            self._contract_refetch_tw_date = conn_tw_date if now_tw_conn.hour >= 8 else ""
            self._contract_refetch_post08_tw_date = conn_tw_date if now_tw_conn.hour >= 8 else ""
            self._contract_refetch_done_tw_date = ""
            self._contract_refetch_last_mono = now_mono
            self._contract_refetch_attempts_today = 0
            self._contract_probe_last_mono = -1e9
            self._stock_info_cache.clear()
            self._cached_trade_updates.clear()
            self._dated_trade_updates.clear()
            self._trades_dirty = True
            self._order_callback_registered = False
            with self._sub_lock:
                self._subscribed_symbols.clear()
                self._odd_subscribed.clear()
            self._odd_tick_cache.clear()
            self._odd_bidask_cache.clear()
            self._bidask_cache.clear()
            self._maintenance_block_until_mono = 0.0
            self._ca_expired_flag = False
            self._refresh_ca_expiry(api, tw_acc, force=True)

            try:
                api.set_order_callback(
                    lambda stat, msg, _g=session_gen: self._on_shioaji_callback(
                        stat, msg, expected_gen=_g
                    )
                )
                self._order_callback_registered = True
            except Exception:
                logger.warning("Shioaji TW set_order_callback registration failed; falling back to polling")

            # Real-time TW Stock Tick streaming (0 daily quota bytes!)
            try:
                if hasattr(api, "set_on_tick_stk_v1_callback"):
                    api.set_on_tick_stk_v1_callback(
                        lambda tick, _g=session_gen: self._on_tw_tick(tick, expected_gen=_g)
                    )
            except Exception:
                logger.warning("Shioaji TW set_on_tick_stk_v1_callback registration failed; using snapshots")

            # P0-6: BidAsk stream (common + intraday odd-lot books arrive on the same v1 callback)
            try:
                if hasattr(api, "set_on_bidask_stk_v1_callback"):
                    api.set_on_bidask_stk_v1_callback(
                        lambda ba, _g=session_gen: self._on_tw_bidask(ba, expected_gen=_g)
                    )
            except Exception:
                logger.warning("Shioaji TW set_on_bidask_stk_v1_callback registration failed")

            try:
                ev_target = api if hasattr(api, "set_event_callback") else getattr(api, "quote", None)
                if ev_target is not None and hasattr(ev_target, "set_event_callback"):
                    ev_target.set_event_callback(
                        lambda rc, ec, info, ev, _g=session_gen: self._on_shioaji_event(
                            rc, ec, info, ev, expected_gen=_g
                        )
                    )
            except Exception:
                logger.warning("Shioaji TW set_event_callback registration failed")

            try:
                if hasattr(api, "set_session_down_callback"):
                    api.set_session_down_callback(
                        lambda _g=session_gen: self._on_shioaji_session_down(expected_gen=_g)
                    )
            except Exception:
                logger.warning("Shioaji TW set_session_down_callback registration failed")

            self._account_id = f"S-{getattr(tw_acc, 'account_id', 'CONNECTED')}"
            self._last_error = ""

            if self._desired_symbols:
                try:
                    self.sync_subscriptions(list(self._desired_symbols))
                except Exception:
                    logger.debug("Deferred TW re-subscription on connect")

            self._usage_fetched_mono = 0.0
            try:
                self.get_api_usage(force=False)
            except Exception:
                pass
        except Exception as exc:
            if logged_in and api is not None:
                self._safe_logout(api)
            self._api = None
            self._tw_account = None
            self._connected = False
            self._last_error = f"永豐台股 Shioaji 連線失敗：{exc}"
        return self.get_status()

    @staticmethod
    def _safe_logout(api: Any) -> None:
        try:
            api.logout()
        except Exception:
            pass

    def disconnect(self) -> None:
        self._session_gen += 1
        api = self._api
        with self._sub_lock:
            subs_copy = list(self._subscribed_symbols.values())
            self._subscribed_symbols.clear()
            odd_copy = list(self._odd_subscribed.values())
            self._odd_subscribed.clear()
        if api is not None:
            sj = self._import_shioaji()
            for c in odd_copy:
                self._unsubscribe_odd(api, sj, c)
            if subs_copy and hasattr(api, "unsubscribe"):
                qt = getattr(getattr(sj, "QuoteType", None), "Tick", "tick") if sj else "tick"
                qv = getattr(getattr(sj, "QuoteVersion", None), "v1", None) if sj else None
                for c in subs_copy:
                    try:
                        if qv is not None:
                            api.unsubscribe(c, quote_type=qt, version=qv)
                        else:
                            api.unsubscribe(c, quote_type=qt)
                    except Exception:
                        pass
            self._safe_logout(api)
        self._api = None
        self._tw_account = None
        self._connected = False
        self._degraded = False
        self._order_callback_registered = False
        self._trades_dirty = True
        self._connected_at_mono = 0.0
        self._quote_error_symbols.clear()
        self._contract_cache.clear()
        self._contract_cache_tw_date = ""
        self._contract_refetch_tw_date = ""
        self._contract_refetch_post08_tw_date = ""
        self._contract_refetch_done_tw_date = ""
        self._contract_refetch_last_mono = 0.0
        self._contract_refetch_attempts_today = 0
        self._contract_probe_last_mono = -1e9
        self._stock_info_cache.clear()
        self._snap_cache.clear()
        self._active_trades.clear()
        self._order_lot_mult_by_id.clear()
        self._cached_trade_updates.clear()
        self._dated_trade_updates.clear()
        self._odd_tick_cache.clear()
        self._odd_bidask_cache.clear()
        self._bidask_cache.clear()

    # ---------- P0-4: CA expiry & maintenance window ----------

    def _refresh_ca_expiry(self, api: Any = None, account: Any = None, *, force: bool = False) -> None:
        now = time.monotonic()
        if not force and self._ca_checked_mono > 0 and (now - self._ca_checked_mono) < 12 * 3600:
            return
        self._ca_checked_mono = now
        api = api if api is not None else self._api
        if api is None:
            return
        acc = account if account is not None else self._tw_account
        pids = [str(self.settings.shioaji_person_id or ""), str(getattr(acc, "person_id", "") or "")]
        try:
            exp = read_ca_expiry(api, pids)
        except Exception:
            exp = None
        if exp is not None:
            self._ca_expire_at = exp

    def _mark_broker_healthy_ok(self) -> None:
        now = time.monotonic()
        self._consecutive_sync_errors = 0
        self._degraded = False
        self._last_broker_ok_mono = now
        if self._connected_at_mono > 0 and (now - self._connected_at_mono) >= 120.0:
            self._reconnect_attempts = 0
            self._next_reconnect_mono = 0.0

    def _session_account_ok(self):
        return session_account_ok(self, getattr(self, "_tw_account", None), "S", "stock_account")

    def order_account_identity(self):
        if not self._session_account_ok():
            return None
        return account_identity(self._tw_account)

    def is_healthy(self) -> bool:
        return bool(
            self._session_account_ok()
            and not self._degraded
            and self._api is not None
            and self._tw_account is not None
        )

    def supports_live_balance_check(self) -> bool:
        """Real SinoPac Live S-account supports authoritative TWD balance + T+2 settlement verification."""
        return not bool(self.settings.shioaji_simulation)

    def check_session_health(self) -> bool:
        if not self._session_account_ok() or self._api is None:
            return False
        if self._degraded:
            return False
        now = time.monotonic()
        # Price-frozen window with no tracked live orders -> stretch `usage()` polling to 30 min. The tiny
        # `update_status()` liveness probe keeps its 5-min cadence so silent overnight drops still self-heal.
        quiet_idle = self._is_quiet_idle()
        usage_ttl = max(self._usage_ttl_sec, self._quiet_usage_ttl_sec) if quiet_idle else self._usage_ttl_sec
        if (now - self._usage_fetched_mono) >= usage_ttl:
            self.get_api_usage(force=False)
        self._refresh_ca_expiry()
        last_activity = max(self._last_broker_ok_mono, self._last_health_probe_mono, self._last_stream_mono)
        if last_activity > 0 and (now - last_activity) < self._health_probe_interval_sec:
            return True
        self._last_health_probe_mono = now
        ok, _ = self._refresh_broker_trades()
        return ok and self.is_healthy()

    def ensure_connected(self) -> bool:
        if self._connected and not self._session_account_ok():
            return False
        if self.is_healthy():
            return True
        now = time.monotonic()
        if now < self._next_reconnect_mono:
            return False
        self._reconnect_attempts += 1
        exp = min(max(self._reconnect_attempts - 1, 0), 10)
        backoff = min(30.0 * (2 ** exp), 300.0)
        in_maint = is_sinopac_maintenance_window()
        if in_maint:
            backoff = 300.0  # P0-4: 06:00-08:00 daily maintenance -> quiet fixed backoff
        self._next_reconnect_mono = now + backoff
        (logger.debug if in_maint else logger.info)(
            "Attempting Shioaji TW reconnect #%d (next retry in %.0fs if failed)",
            self._reconnect_attempts,
            backoff,
        )
        self.disconnect()
        st = self.connect()
        return bool(st.connected and not st.degraded)

    def get_status(self) -> BrokerConnectionStatus:
        if self._connected:
            self._session_account_ok()
        installed = self._import_shioaji() is not None
        mode_text = (
            "永豐 Shioaji 台股模擬 (S帳戶)"
            if self.settings.shioaji_simulation
            else "永豐 Shioaji 台股實盤 (S帳戶)"
        )
        if self._degraded:
            msg = f"連線降級（連續同步異常 {self._consecutive_sync_errors} 次，已暫停新單）：{self._last_error}"
        elif self._last_error:
            msg = self._last_error
        elif self._connected:
            msg = f"已連線至 {self._account_id}" + (
                "（⚠️ 快照暫退回 Yahoo 台股報價）" if self._quote_fallback_active else ""
            )
        else:
            msg = "等待連線"
        usage = self._usage_cache or {}
        with self._sub_lock:
            sub_cnt = len(self._subscribed_symbols) + 2 * len(self._odd_subscribed)
        return BrokerConnectionStatus(
            broker_type=self.broker_type,
            connected=self._connected,
            account_id=self._account_id,
            mode_label=mode_text,
            shioaji_installed=installed,
            supports_us_subbrokerage=True,
            degraded=self._degraded,
            quote_fallback_active=self._quote_fallback_active,
            message=msg,
            market="TW",
            currency="TWD",
            subscribed_count=sub_cnt,
            subscription_limit=self._subscription_limit,
            usage_bytes=usage.get("bytes"),
            usage_limit_bytes=usage.get("limit_bytes"),
            usage_remaining_bytes=usage.get("remaining_bytes"),
            usage_connections=usage.get("connections"),
            maintenance_window=is_sinopac_maintenance_window(),
            **ca_status_fields(self._ca_expire_at, self._ca_expired_flag),
            **self.quota_status_fields(),
        )

    def get_api_usage(self, force: bool = False) -> Optional[dict]:
        """Query Shioaji `api.usage()` with a 5-minute TTL so quota checks never waste rate limits."""
        if not self._connected or self._api is None or not hasattr(self._api, "usage"):
            return self._usage_cache
        now = time.monotonic()
        if not force and self._usage_cache is not None and (now - self._usage_fetched_mono) < self._usage_ttl_sec:
            return self._usage_cache
        try:
            u = self._api.usage()
            if u is not None:
                parsed = {
                    "connections": int(getattr(u, "connections", 0) or 0),
                    "bytes": int(getattr(u, "bytes", 0) or 0),
                    "limit_bytes": int(getattr(u, "limit_bytes", 0) or 0),
                    "remaining_bytes": int(getattr(u, "remaining_bytes", 0) or 0),
                }
                self._usage_cache = parsed
                self._usage_fetched_mono = now
                return parsed
        except Exception as exc:
            logger.debug("Shioaji TW api.usage() unavailable: %s", exc)
            self._usage_fetched_mono = now - max(self._usage_ttl_sec - 60.0, 0.0)
        return self._usage_cache

    @staticmethod
    def _normalize_tw_code(symbol: str) -> str:
        s = str(symbol or "").upper().strip()
        if s.endswith(".TWO"):
            s = s[:-4]
        elif s.endswith(".TW"):
            s = s[:-3]
        return s

    @staticmethod
    def _today_tw_date_str() -> str:
        return datetime.fromtimestamp(time.time(), TW_TZ).date().isoformat()

    def _contract_limits_fresh_today(self, contract: Any) -> bool:
        """Round 4 P2-1: Return True iff contract limits belong to today's Taipei trading day.
        - If `update_date` is present, it MUST match today's Taipei date.
        - If `update_date` is absent (Optional in SDK), on a trading day it is accepted ONLY after
          a post-08:00 TW contract fetch/login today (never treating midnight/yesterday data as fresh!).
        """
        today_tw = self._today_tw_date_str()
        raw_ud = getattr(contract, "update_date", None)
        if raw_ud:
            norm = str(raw_ud).strip().replace("/", "-")[:10]
            if len(norm) == 10 and norm[4] == "-" and norm[7] == "-":
                return norm == today_tw
        try:
            today_date = datetime.strptime(today_tw, "%Y-%m-%d").date()
        except Exception:
            today_date = datetime.now(TW_TZ).date()
        if not is_twse_trading_day(today_date):
            return True
        return self._contract_refetch_post08_tw_date == today_tw

    def _reset_daily_contract_state_if_rolled(self, today_tw: str) -> None:
        if self._contract_cache_tw_date != today_tw:
            self._contract_cache.clear()
            self._contract_cache_tw_date = today_tw
            self._contract_refetch_attempts_today = 0

    def _maybe_refresh_daily_contracts(self) -> None:
        """P1-C, P2-7 & Round 4 P2-1: Refresh daily contracts OUTSIDE `_sub_lock` on Taipei trading days ONLY,
        starting at 08:00 TW (NEVER burning attempts at midnight!), retrying every 3 min until 09:15 TW
        and every 15 min from 09:15 to 13:30 TW until fresh today contracts arrive!
        """
        if self._api is None:
            return
        today_tw = self._today_tw_date_str()
        self._reset_daily_contract_state_if_rolled(today_tw)
        if self._contract_refetch_done_tw_date == today_tw:
            return
        if not hasattr(self._api, "fetch_contracts"):
            return
        try:
            today_date = datetime.strptime(today_tw, "%Y-%m-%d").date()
        except Exception:
            today_date = datetime.now(TW_TZ).date()
        # Never loop contract downloads on weekends or TWSE holidays
        if not is_twse_trading_day(today_date):
            self._contract_refetch_done_tw_date = today_tw
            return
        now_tw = datetime.now(TW_TZ)
        # Round 4 P2-1: Do NOT fetch before 08:00 TW (SinoPac publishes new daily bands in the morning!)
        if now_tw.hour < 8:
            return
        # Stop after 13:30 TW market close
        if (now_tw.hour, now_tw.minute) > (13, 30):
            self._contract_refetch_done_tw_date = today_tw
            return
        # Generous daily safety cap covering 08:00–09:15 (every 3m) + 09:15–13:30 (every 15m)
        if self._contract_refetch_attempts_today >= 45:
            self._contract_refetch_done_tw_date = today_tw
            return
        now_m = time.monotonic()
        retry_interval = 180.0 if (now_tw.hour, now_tw.minute) <= (9, 15) else 900.0
        first_post08_attempt = self._contract_refetch_tw_date != today_tw
        if not first_post08_attempt and (now_m - self._contract_refetch_last_mono) < retry_interval:
            return
        self._contract_refetch_tw_date = today_tw
        self._contract_refetch_last_mono = now_m
        self._contract_refetch_attempts_today += 1
        fetch_ok = False
        try:
            self._api.fetch_contracts(contract_download=True)
            fetch_ok = True
        except TypeError:
            try:
                self._api.fetch_contracts()
                fetch_ok = True
            except Exception:
                logger.warning("Shioaji TW daily fetch_contracts() failed; will retry on next window")
        except Exception:
            logger.warning("Shioaji TW daily fetch_contracts() failed; will retry on next window")
        if fetch_ok:
            self._contract_cache.clear()
            self._contract_refetch_post08_tw_date = today_tw

    def _contract_namespaces(self) -> list[Any]:
        """Contract containers in lookup order: `api.contracts` then `api.Contracts` (deduplicated).
        Shioaji 1.8.0: `api.Contracts` = v1 container (`.Stocks` -> `Stock`), `api.contracts` = v2 `ContractsApi`
        (`get()` / `info()` -> `StockInfo`); older SDKs and test fakes expose the v1 container as `api.contracts`."""
        out: list[Any] = []
        for attr in ("contracts", "Contracts"):
            try:
                ns = getattr(self._api, attr, None)
            except Exception:
                ns = None
            if ns is not None and all(ns is not prev for prev in out):
                out.append(ns)
        return out

    @staticmethod
    def _lookup_contract_v2(namespaces: list[Any], code: str) -> Any:
        """v2 fallback: `get(code, region="TW", security_type="STK")` and, when that base lacks the daily band,
        its `info(base)` row (`StockInfo` has reference / limit_up / limit_down / update_date)."""
        for ns in namespaces:
            getter = getattr(ns, "get", None)
            if not callable(getter):
                continue
            base = None
            try:
                base = getter(code, region="TW", security_type="STK")
            except TypeError:
                try:
                    base = getter(code, region="TW")
                except Exception:
                    base = None
            except Exception:
                base = None
            if base is None:
                continue
            info_fn = getattr(ns, "info", None)
            if getattr(base, "limit_up", None) is None and callable(info_fn):
                try:
                    info = info_fn(base)
                    if info is not None:
                        return info
                except Exception:
                    pass
            return base
        return None

    def _get_tw_contract(self, symbol: str, *, allow_refresh: bool = True) -> Any:
        if self._api is None:
            raise RuntimeError("Shioaji 台股尚未連線")
        today_tw = self._today_tw_date_str()
        if allow_refresh:
            self._maybe_refresh_daily_contracts()
        else:
            self._reset_daily_contract_state_if_rolled(today_tw)
        code = self._normalize_tw_code(symbol)
        if code in self._contract_cache:
            cached_c = self._contract_cache[code]
            if (self._normalize_tw_code(getattr(cached_c, "code", "")) == code
                    and self._contract_limits_fresh_today(cached_c)):
                return cached_c
            # Stale cached contract: evict so fresh contract is re-read
            self._contract_cache.pop(code, None)
        namespaces = self._contract_namespaces()
        if not namespaces:
            raise RuntimeError(f"無法取得台股合約 {code}（contracts 尚未載入）。")

        c = None
        # v1 `Stock` first (it carries reference / limit_up / limit_down / update_date). Shioaji 1.8.0 exposes the
        # v1 container as `api.Contracts`; `api.contracts` is the v2 `ContractsApi` there (no `.Stocks`).
        for ns in namespaces:
            try:
                stocks = getattr(ns, "Stocks", None)
            except Exception:
                stocks = None
            if stocks is None:
                continue
            for exch_name in ("TSE", "OTC", "OES"):
                bucket = getattr(stocks, exch_name, None)
                if bucket is not None:
                    try:
                        cand = bucket[code]
                        if cand is not None:
                            c = cand
                            break
                    except Exception:
                        pass
            if c is None:
                try:
                    c = stocks[code]
                except Exception:
                    c = None
            if c is not None:
                break
        if c is None:
            c = self._lookup_contract_v2(namespaces, code)
        if c is None or self._normalize_tw_code(getattr(c, "code", "")) != code:
            raise RuntimeError(f"找不到台股合約 {code}（請確認為正確上市 TSE 或上櫃 OTC 代號）。")
        raw_ud = getattr(c, "update_date", None)
        if raw_ud:
            ud_norm = str(raw_ud).strip().replace("/", "-")[:10]
            if ud_norm == today_tw:
                self._contract_update_date_seen = today_tw
        # P1-C & Round 4 P2-1: Cache contract when fresh today (update_date matches today, OR optional
        # update_date is absent AND a post-08:00 fetch succeeded today) and mark daily refetch done!
        if self._contract_limits_fresh_today(c):
            self._contract_cache[code] = c
            self._contract_refetch_done_tw_date = today_tw
        return c

    def get_price_limits(self, symbol: str) -> tuple[Optional[float], Optional[float]]:
        """Return `(limit_down, limit_up)` from today's fresh Shioaji Taiwan contract when available."""
        try:
            c = self._get_tw_contract(symbol)
            if not self._contract_limits_fresh_today(c):
                logger.warning("Shioaji TW contract %s update_date is stale; ignoring daily price limits", symbol)
                return (None, None)
            ld = float(getattr(c, "limit_down", 0) or 0)
            lu = float(getattr(c, "limit_up", 0) or 0)
            return (ld if ld > 0 else None, lu if lu > 0 else None)
        except Exception:
            return (None, None)

    def get_reference_price(self, symbol: str) -> Optional[float]:
        """Today's contract `reference` (previous close, ex-right / ex-dividend adjusted by the exchange)."""
        try:
            c = self._get_tw_contract(symbol)
            if not self._contract_limits_fresh_today(c):
                return None
            ref = float(getattr(c, "reference", 0) or 0)
            return ref if ref > 0 else None
        except Exception:
            return None

    _V2_UNAVAILABLE = object()

    def _stock_info_v2(self, code: str) -> Any:
        """Shioaji 1.8.0 v2 `StockInfo` for `code` (the ONLY object carrying `disposition_*`: the v1 `Stock` has none),
        cached per Taipei day. `_V2_UNAVAILABLE` when the SDK / fake has no v2 `get()` + `info()`; raises on a real
        v2 call failure so the caller can log it instead of silently reporting "not a disposition stock"."""
        today = self._today_tw_date_str()
        now_m = time.monotonic()
        hit = self._stock_info_cache.get(code)
        if hit is not None and hit[0] == today:
            cached_info = hit[1]
            # Red-team P2-4: a found row lasts the day; "nothing found" is re-checked after 60 s
            if cached_info is not None or (now_m - float(hit[2] if len(hit) > 2 else -1e9)) < 60.0:
                return cached_info
        ns = getattr(self._api, "contracts", None)
        getter = getattr(ns, "get", None) if ns is not None else None
        info_fn = getattr(ns, "info", None) if ns is not None else None
        if not (callable(getter) and callable(info_fn)):
            return self._V2_UNAVAILABLE
        base = getter(code, region="TW", security_type="STK")
        info = info_fn(base) if base is not None else None
        # Before 08:00 Taipei the day's disposition list is not published yet: never pin it for the whole day
        if self._now_tw().hour >= 8 or info is None:
            self._stock_info_cache[code] = (today, info, now_m)
        return info

    @staticmethod
    def _disposition_from(obj: Any) -> DispositionInfo:
        def _num(name: str) -> float:
            try:
                raw = getattr(obj, name, 0)
            except Exception:
                return 0.0
            raw = getattr(raw, "value", raw)
            if raw is None or isinstance(raw, bool):
                return 0.0
            if isinstance(raw, (int, float, Decimal)):
                val = float(raw)
            elif isinstance(raw, str):
                try:
                    val = float(raw.strip() or 0)
                except ValueError:
                    return 0.0
            else:
                return 0.0  # never trust a non-numeric placeholder (e.g. an auto-attribute mock)
            return val if math.isfinite(val) else 0.0

        return DispositionInfo(
            level=int(_num("disposition_level")),
            match_interval_min=int(_num("disposition_match_interval_min")),
            max_lots_single_order=int(_num("disposition_max_lots_single_order")),
            max_lots_total_orders=int(_num("disposition_max_lots_total_orders")),
            prepay_ratio=_num("disposition_prepay_ratio"),
        )

    def get_disposition_info(self, symbol: str) -> Optional[DispositionInfo]:
        """Wave 2 (A4) / red-team P1-3: Shioaji 1.8.0 keeps the disposition fields on the v2 `StockInfo`
        (`api.contracts.info(api.contracts.get(code, region="TW", security_type="STK"))`), NOT on the v1 `Stock`.
        v2 first (cached per day); fall back to the contract object only when v2 is unavailable (older SDK / fake).
        A real v2 failure while connected is logged (never silently treated as "not a disposition stock")."""
        if self._api is None:
            return None
        code = self._normalize_tw_code(symbol)
        src: Any = self._V2_UNAVAILABLE
        try:
            src = self._stock_info_v2(code)
        except Exception as exc:
            today = self._today_tw_date_str()
            if self.is_healthy() and self._stock_info_warn_day.get(code) != today:
                self._stock_info_warn_day[code] = today
                logger.warning("Shioaji TW v2 StockInfo lookup failed for %s (disposition fields unavailable): %s", code, exc)
            src = self._V2_UNAVAILABLE
        if src is self._V2_UNAVAILABLE:
            try:
                src = self._get_tw_contract(code)
            except Exception:
                return None
        if src is None:
            return None
        info = self._disposition_from(src)
        return info if info.active else None

    def reserve_stock(self, symbol: str, shares: int) -> tuple[bool, str]:
        """Wave 2 (A4) / red-team P1-4: reserve (圈券) shares of a disposition stock before its SELL.
        Shioaji 1.8.0: `reserve_stock(contract, share, account=None, ...) -> ReserveStockResponse`
        (`.error`, `.response: ReserveOrderResp(status: bool, info: str)`)."""
        if not self._session_account_ok() or self._api is None or self._tw_account is None:
            return False, "永豐台股尚未連線，無法預收券"
        fn = getattr(self._api, "reserve_stock", None)
        if not callable(fn):
            return False, "目前 Shioaji 版本不支援 reserve_stock（請升級至 1.8.0）"
        try:
            contract = self._get_tw_contract(symbol)
        except Exception as exc:
            return False, f"找不到 {symbol} 合約，無法預收券：{exc}"
        try:
            try:
                resp = fn(contract, int(shares), account=self._tw_account)
            except TypeError:
                resp = fn(contract, int(shares))
        except Exception as exc:
            return False, f"處置股預收券 reserve_stock 失敗：{exc}"
        if resp is None:
            return False, "處置股預收券未回傳結果"
        err = getattr(resp, "error", None)
        if err is not None:
            return False, f"處置股預收券遭拒：{err}"
        inner = getattr(resp, "response", None)
        if inner is not None:
            inner_info = str(getattr(inner, "info", "") or "")
            if getattr(inner, "status", None) is True:
                return True, inner_info or "處置股預收券完成"
            return False, f"處置股預收券遭拒：{inner_info or '券商回報 status=False'}"
        if getattr(resp, "status", None) is False:
            return False, f"處置股預收券遭拒：{getattr(resp, 'info', '') or getattr(resp, 'msg', '') or 'status=False'}"
        if getattr(resp, "success", None) is False:
            return False, f"處置股預收券遭拒：{getattr(resp, 'msg', '') or getattr(resp, 'message', '')}"
        st = getattr(resp, "status", None)
        st_txt = str(getattr(st, "status", None) or getattr(st, "value", None) or st or "").lower()
        msg = str(getattr(resp, "msg", "") or getattr(resp, "message", "") or getattr(st, "msg", "") or "")
        if any(k in st_txt for k in ("fail", "error", "reject", "cancel")) or any(k in msg for k in ("失敗", "不足", "拒絕")):
            return False, f"處置股預收券遭拒：{msg or st_txt}"
        return True, msg or "處置股預收券完成"

    @staticmethod
    def _parse_decimal(raw: Any) -> Decimal:
        if raw is None or raw == "":
            return Decimal("0")
        try:
            d = raw if isinstance(raw, Decimal) else Decimal(str(raw))
            if not d.is_finite():
                return Decimal("0")
            return d
        except (InvalidOperation, ValueError, TypeError):
            return Decimal("0")

    def _effective_snap_ttl(self, sym: str) -> float:
        if self._snap_ttl_sec < 5.0:
            return self._snap_ttl_sec
        cached = self._snap_cache.get(sym)
        # Price-frozen window (weekend / holiday / after 14:35): hold the confirmed close until next session
        if self._quiet_hold_valid(cached):
            self.quiet_hold_hits += 1
            return float(QUIET_HOLD_TTL_SEC)
        with self._sub_lock:
            is_sub = sym in self._subscribed_symbols
        if not is_sub:
            return self._snap_ttl_sec
        if cached is not None and cached[1].is_stale:
            now_tw = datetime.now(TW_TZ)
            # During active TWSE regular session (09:00-13:30), never hold a pre-open stale snapshot for 180s.
            if is_twse_trading_day(now_tw.date()) and dtime(9, 0) <= now_tw.time() < dtime(13, 30):
                return self._snap_ttl_sec
            return max(self._snap_ttl_sec, self._offhours_subscribed_snap_ttl_sec)
        return max(self._snap_ttl_sec, self._subscribed_snap_ttl_sec)

    def _parse_tw_snapshot_ts(self, snap: Any) -> tuple[str, bool]:
        """Parse Taiwan `Snapshot.ts` (Taipei local time encoded as naive epoch ns) into true UTC ISO."""
        raw_dt = getattr(snap, "datetime", None)
        try:
            if isinstance(raw_dt, datetime):
                dt_tw = raw_dt if raw_dt.tzinfo is not None else raw_dt.replace(tzinfo=TW_TZ)
            else:
                stamp = float(getattr(snap, "ts", None))
                if not math.isfinite(stamp) or stamp <= 0:
                    return "", True
                scale = 1e9 if stamp >= 1e18 else 1e6 if stamp >= 1e15 else 1e3 if stamp >= 1e12 else 1
                naive = datetime.fromtimestamp(stamp / scale, tz=timezone.utc).replace(tzinfo=None)
                dt_tw = naive.replace(tzinfo=TW_TZ)
            dt_utc = dt_tw.astimezone(timezone.utc)
            age = time.time() - dt_utc.timestamp()
            return dt_utc.isoformat(), bool(getattr(snap, "stale", False) or not -60 <= age <= 900)
        except (OSError, TypeError, ValueError, OverflowError):
            return "", True

    def _within_daily_limits(self, code, price, contract):
        if contract is None:
            return True
        if self._normalize_tw_code(getattr(contract, "code", "")) != code:
            return False
        if not self._contract_limits_fresh_today(contract):
            return True
        low = float(getattr(contract, "limit_down", 0) or 0)
        high = float(getattr(contract, "limit_up", 0) or 0)
        return not ((low > 0 and price < low) or (high > 0 and price > high))

    def _tw_halted(self, code):
        entry = self._tick_halt_tw_date.get(code)
        contract = self._contract_cache.get(code)
        return bool((entry and entry[0] == self._today_tw_date_str() and entry[1])
                    or (getattr(contract, "trading_suspended", False)
                        and self._contract_limits_fresh_today(contract)))

    def _observe_tw_halt(self, code, suspend, stamp):
        if suspend is None:
            return
        with self._sub_lock:
            today = self._today_tw_date_str()
            prior = self._tick_halt_tw_date.get(code)
            if not stamp and not suspend:
                return
            stamp = stamp or time.time()
            if datetime.fromtimestamp(stamp, TW_TZ).date().isoformat() != today:
                return
            if (prior and prior[0] == today and len(prior) > 2
                    and (prior[2] > stamp or (not suspend and prior[2] == stamp))):
                return
            self._tick_halt_tw_date[code] = (today, bool(suspend), stamp)

    def _store_tw_quote(self, code, received, quote, *, suspend=None):
        # Serialize publication with the stream, without holding the lock over the snapshot RPC.
        with self._sub_lock:
            today = self._today_tw_date_str()
            prior = self._snap_cache.get(code)
            if prior:
                old = prior[1]
                then, stamp = quote_market_epoch(old), quote_market_epoch(quote)
                if (then and old.price > 0 and not old.is_stale
                        and not old.is_override and old.source == "shioaji_tw"
                        and datetime.fromtimestamp(then, TW_TZ).date().isoformat() == today
                        and (stamp is None or then > stamp)):
                    return self._with_halt(code, old)
            if suspend is not None and not quote.is_stale:
                self._observe_tw_halt(code, suspend, quote_market_epoch(quote))
            quote = self._with_halt(code, quote)
            self._snap_cache[code] = (received, quote)
            return quote

    def _parse_snapshot_quote(self, symbol: str, snap: Any) -> Optional[Quote]:
        code = self._normalize_tw_code(symbol)
        if not code or self._normalize_tw_code(getattr(snap, "code", "")) != code:
            return None
        ts_iso, is_stale = self._parse_tw_snapshot_ts(snap)
        snap_suspend = getattr(snap, "suspend", None)
        if snap_suspend:
            self._observe_tw_halt(code, True, datetime.fromisoformat(ts_iso).timestamp() if ts_iso else None)
        elif snap_suspend in (False, 0) and ts_iso and not is_stale:
            self._observe_tw_halt(code, False, datetime.fromisoformat(ts_iso).timestamp())
        raw_close = getattr(snap, "close", 0) or getattr(snap, "last_price", 0) or 0
        close_p = float(raw_close)
        if not math.isfinite(close_p) or close_p <= 0:
            return None

        base = self.market_data.get_cached_raw_quote_no_override(code)
        base_is_live = bool(base.high_52w_is_live and base.source != "snapshot")
        if base_is_live:
            high_52w = max(base.high_52w, close_p)
            low_52w = min(base.low_52w, close_p) if base.low_52w > 0 else close_p
        else:
            high_52w = close_p
            low_52w = close_p
            self.market_data.schedule_background_refresh(code)
        dd = round(((close_p - high_52w) / high_52w) * 100.0, 2) if high_52w > 0 else 0.0
        chg_rate = float(getattr(snap, "change_rate", 0) or 0)
        chg_price = float(getattr(snap, "change_price", 0) or 0)

        # Derive reference / prev_close from contract.reference ONLY when contract is fresh today (P1-C)
        contract_ref = 0.0
        c = self._contract_cache.get(code)
        if c is None and self._api is not None:
            try:
                c = self._get_tw_contract(code, allow_refresh=False)
            except Exception:
                c = None
        if not self._within_daily_limits(code, close_p, c):
            return None
        if c is not None and self._contract_limits_fresh_today(c):
            try:
                contract_ref = float(getattr(c, "reference", 0) or 0)
            except Exception:
                contract_ref = 0.0
        if contract_ref > 0:
            prev_close = round(contract_ref, 2)
        elif (close_p - chg_price) > 0 and chg_price != 0:
            prev_close = round(close_p - chg_price, 2)
        elif base_is_live and base.prev_close > 0:
            prev_close = round(base.prev_close, 2)
        else:
            prev_close = round(close_p, 2)

        raw_open = getattr(snap, "open", None)
        try:
            opening = float(raw_open) if not isinstance(raw_open, bool) else math.nan
        except (TypeError, ValueError, OverflowError):
            opening = math.nan
        open_zero = math.isfinite(opening) and opening <= 0
        rth_session_ready = math.isfinite(opening) and opening > 0
        # Item 5: no trade yet today (open <= 0) while the book is LOCKED at a fresh daily limit (sellers queued at
        # limit-down / buyers at limit-up): the real market price is that limit, not yesterday's close.
        down_locked = up_locked = False
        if c is not None and self._contract_limits_fresh_today(c):
            try:
                ld_c = Decimal(str(getattr(c, "limit_down", 0)))
                lu_c = Decimal(str(getattr(c, "limit_up", 0)))
                ask = Decimal(str(getattr(snap, "sell_price", None)))
                bid = Decimal(str(getattr(snap, "buy_price", None)))
                last = Decimal(str(raw_close))
                down_locked = ld_c.is_finite() and ld_c > 0 and ask == ld_c and bid == 0 and (open_zero or last == ld_c)
                up_locked = lu_c.is_finite() and lu_c > 0 and bid == lu_c and ask == 0 and (open_zero or last == lu_c)
                if down_locked or up_locked:
                    close_p = float(ld_c if down_locked else lu_c)
            except (InvalidOperation, ValueError, TypeError):
                pass
        is_halted = bool(snap_suspend) or self._tw_halted(code)

        return Quote(
            symbol=code,
            price=round(close_p, 2),
            prev_close=prev_close,
            change_pct=round(chg_rate, 2),
            high_52w=round(high_52w, 2),
            low_52w=round(low_52w, 2),
            drawdown_pct=dd,
            timestamp=ts_iso,
            source="shioaji_tw",
            is_override=False,
            is_stale=is_stale,
            high_52w_is_live=base_is_live,
            extended_price=None,
            extended_change_pct=None,
            extended_session=None,
            extended_hours_supported=False,
            rth_session_ready=rth_session_ready and not is_halted,
            tw_limit_down_locked=down_locked,
            tw_limit_up_locked=up_locked,
            is_halted=is_halted,
        )

    def _on_tw_tick(self, tick: Any, expected_gen: Optional[int] = None) -> None:
        """Process real-time pushed `TickSTKv1` into `_snap_cache` (ZERO daily quota bytes!).
        Strictly skips `simtrade=True` simulated matching ticks (08:30–09:00 & 13:25–13:30)
        so pre-open/close test prints NEVER falsely trigger live orders!
        """
        try:
            if expected_gen is not None and expected_gen != self._session_gen:
                return
            if bool(getattr(tick, "simtrade", False)):
                return
            code = self._normalize_tw_code(getattr(tick, "code", ""))
            if not code:
                return

            def _to_f(val: Any) -> float:
                if val is None or isinstance(val, bool) or val == "":
                    return 0.0
                try:
                    f = float(val)
                    return f if math.isfinite(f) else 0.0
                except Exception:
                    return 0.0

            ts_iso, is_stale = self._parse_tw_snapshot_ts(tick)
            suspend = getattr(tick, "suspend", None)
            if suspend:
                self._observe_tw_halt(code, True, datetime.fromisoformat(ts_iso).timestamp() if ts_iso else None)
            close_f = _to_f(getattr(tick, "close", None))
            if close_f <= 0 or not self._within_daily_limits(code, close_f, self._contract_cache.get(code)):
                return
            now_mono = time.monotonic()
            # An earlier real print can prove today's open without renewing the stream.
            source_time = datetime.fromisoformat(ts_iso) if ts_iso else None
            if source_time:
                self._note_real_tick(source_time)
            if bool(getattr(tick, "intraday_odd", False)):
                # P0-6: odd-lot prints NEVER overwrite the common-lot quote
                if not is_stale and source_time:
                    age = max(0.0, time.time() - source_time.timestamp())
                    self._odd_tick_cache[code] = (now_mono - age, close_f)
                    self._last_stream_mono = self._last_broker_ok_mono = now_mono
                elif not source_time:
                    self._odd_tick_cache.setdefault(code, (None, close_f))
                return
            prev_cached = self._snap_cache.get(code)
            prev_q = prev_cached[1] if prev_cached is not None else None

            if is_stale and prev_q is not None:
                return

            base = self.market_data.get_cached_raw_quote_no_override(code)
            base_is_live = bool(base.high_52w_is_live and base.source != "snapshot")
            if base_is_live:
                high_52w = max(base.high_52w, close_f)
                low_52w = min(base.low_52w, close_f) if base.low_52w > 0 else close_f
            elif prev_q is not None and prev_q.high_52w_is_live:
                high_52w = max(prev_q.high_52w, close_f)
                low_52w = min(prev_q.low_52w, close_f) if prev_q.low_52w > 0 else close_f
                base_is_live = True
            else:
                high_52w = close_f
                low_52w = close_f

            price_chg_f = _to_f(getattr(tick, "price_chg", None))
            contract_ref = 0.0
            c = self._contract_cache.get(code)
            if c is not None and self._contract_limits_fresh_today(c):
                try:
                    contract_ref = float(getattr(c, "reference", 0) or 0)
                except Exception:
                    contract_ref = 0.0
            if contract_ref > 0:
                prev_close = round(contract_ref, 2)
            elif prev_q is not None and prev_q.prev_close > 0:
                prev_close = prev_q.prev_close
            elif (close_f - price_chg_f) > 0 and price_chg_f != 0:
                prev_close = round(close_f - price_chg_f, 2)
            elif base_is_live and base.prev_close > 0:
                prev_close = round(base.prev_close, 2)
            else:
                prev_close = round(close_f, 2)

            pct_raw = getattr(tick, "pct_chg", None)
            if pct_raw is not None and pct_raw != "":
                chg_pct = round(_to_f(pct_raw), 2)
            elif prev_close > 0:
                chg_pct = round(((close_f - prev_close) / prev_close) * 100.0, 2)
            else:
                chg_pct = 0.0

            dd = round(((close_f - high_52w) / high_52w) * 100.0, 2) if high_52w > 0 else 0.0
            open_f = _to_f(getattr(tick, "open", None))
            is_halted = bool(suspend)

            q = Quote(
                symbol=code,
                price=round(close_f, 2),
                prev_close=prev_close,
                change_pct=chg_pct,
                high_52w=round(high_52w, 2),
                low_52w=round(low_52w, 2),
                drawdown_pct=dd,
                timestamp=ts_iso,
                source="shioaji_tw",
                is_override=False,
                is_stale=is_stale,
                high_52w_is_live=base_is_live,
                extended_price=None,
                extended_change_pct=None,
                extended_session=None,
                extended_hours_supported=False,
                rth_session_ready=(open_f > 0.0),
                is_halted=is_halted,
            )
            if self._store_tw_quote(code, now_mono, q, suspend=suspend) is not q and not is_halted:
                return
            if is_stale:
                return
            self._last_stream_mono = now_mono
            self._last_broker_ok_mono = now_mono
            self._stream_tick_count += 1
            self._quote_fallback_active = False
            self._consecutive_quote_errors = 0
            self._quote_error_symbols.discard(code)
        except Exception:
            logger.debug("Error parsing Shioaji TW tick", exc_info=True)

    def _note_real_tick(self, raw_dt: Any) -> None:
        """Open fact: a real (non-simtrade) print stamped today at/after 09:00 Taipei."""
        try:
            if isinstance(raw_dt, datetime):
                dt_tw = (raw_dt if raw_dt.tzinfo is not None else raw_dt.replace(tzinfo=TW_TZ)).astimezone(TW_TZ)
            else:
                dt_tw = datetime.now(TW_TZ)
            if dt_tw.date().isoformat() == self._today_tw_date_str() and (dt_tw.hour, dt_tw.minute) >= (9, 0):
                self._real_tick_after_open_tw_date = dt_tw.date().isoformat()
        except Exception:
            pass

    @staticmethod
    def _first_price_vol(prices: Any, vols: Any) -> tuple[Optional[float], int]:
        try:
            plist = list(prices or [])
            vlist = list(vols or [])
        except Exception:
            return None, 0
        for i, p in enumerate(plist):
            try:
                f = float(p)
            except Exception:
                continue
            if math.isfinite(f) and f > 0:
                v = 0
                if i < len(vlist):
                    try:
                        v = int(vlist[i] or 0)
                    except Exception:
                        v = 0
                return f, v
        return None, 0

    def _on_tw_bidask(self, ba: Any, expected_gen: Optional[int] = None) -> None:
        """`BidAskSTKv1` (common or intraday odd-lot book). Simulated-matching books (simtrade) are ignored."""
        try:
            if expected_gen is not None and expected_gen != self._session_gen:
                return
            if bool(getattr(ba, "simtrade", False)):
                return
            code = self._normalize_tw_code(getattr(ba, "code", ""))
            if not code:
                return
            bid1, bid_v = self._first_price_vol(getattr(ba, "bid_price", None), getattr(ba, "bid_volume", None))
            ask1, ask_v = self._first_price_vol(getattr(ba, "ask_price", None), getattr(ba, "ask_volume", None))
            now_mono = time.monotonic()
            book = {"bid1": bid1, "ask1": ask1, "bid1_volume": bid_v, "ask1_volume": ask_v, "tw_date": self._today_tw_date_str()}
            if bool(getattr(ba, "intraday_odd", False)):
                self._odd_bidask_cache[code] = (now_mono, book)
            else:
                self._bidask_cache[code] = (now_mono, book)
            self._last_stream_mono = now_mono
            self._last_broker_ok_mono = now_mono
        except Exception:
            logger.debug("Error parsing Shioaji TW bidask", exc_info=True)

    def get_odd_lot_quote(self, symbol: str) -> Optional[OddLotQuote]:
        code = self._normalize_tw_code(symbol)
        now = time.monotonic()
        today = self._today_tw_date_str()
        book = self._odd_bidask_cache.get(code)
        trade = self._odd_tick_cache.get(code)
        if book is not None and book[1].get("tw_date") != today:
            book = None
        if book is None and trade is None:
            return None
        return OddLotQuote(
            symbol=code,
            ask1=book[1].get("ask1") if book else None,
            bid1=book[1].get("bid1") if book else None,
            last=trade[1] if trade else None,
            ask1_volume=int(book[1].get("ask1_volume") or 0) if book else 0,
            bid1_volume=int(book[1].get("bid1_volume") or 0) if book else 0,
            book_age_sec=max(now - book[0], 0.0) if book else None,
            trade_age_sec=max(now - trade[0], 0.0) if trade and trade[0] is not None else None,
        )

    def get_best_bid_ask(
        self, symbol: str
    ) -> Optional[tuple[Optional[float], Optional[float], Optional[float]]]:
        code = self._normalize_tw_code(symbol)
        book = self._bidask_cache.get(code)
        if book is None or book[1].get("tw_date") != self._today_tw_date_str():
            return None
        age = max(time.monotonic() - book[0], 0.0)
        return book[1].get("bid1"), book[1].get("ask1"), age

    def quote_liveness(self, symbol: str) -> Optional[QuoteLiveness]:
        """Item 5: stream heartbeat (any subscribed symbol / book ticking) vs this symbol's own last print."""
        code = self._normalize_tw_code(symbol)
        now = time.monotonic()
        age = (now - self._last_stream_mono) if self._last_stream_mono > 0 else None
        alive = bool(self.is_healthy() and age is not None and age <= STREAM_ALIVE_MAX_AGE_SEC)
        session_today = False
        try:
            c = self._contract_cache.get(code)
            if c is None and self._api is not None:
                c = self._get_tw_contract(code, allow_refresh=False)
            session_today = bool(c is not None and self._contract_limits_fresh_today(c))
        except Exception:
            session_today = False
        return QuoteLiveness(stream_alive=alive, stream_age_sec=age, symbol_session_today=session_today)

    def last_order_poll_ok_mono(self) -> Optional[float]:
        return self._last_trade_poll_mono or None

    # ---------- Item 6: open facts beat the static calendar ----------

    @staticmethod
    def _now_tw() -> datetime:
        return datetime.now(TW_TZ)

    def _maybe_probe_today_contract(self, today: str) -> None:
        """Red-team P0-3: an account with ZERO bots (only queued manual reservations, e.g. `shioaji_tw_sim`) never
        reads a contract by itself, so today's contract freshness was never observed and its 08:30 reservations
        waited forever. From 08:00, while healthy, re-check the heartbeat contract at most once every 60 s."""
        if self._contract_update_date_seen == today or self._api is None or not self.is_healthy():
            return
        if self._now_tw().hour < 8:
            return
        now_m = time.monotonic()
        if now_m - self._contract_probe_last_mono < 60.0:
            return
        self._contract_probe_last_mono = now_m
        try:
            self._get_tw_contract(TW_HEARTBEAT_SYMBOLS[0])
        except Exception as exc:
            logger.debug("Heartbeat contract freshness probe failed: %s", exc)

    def market_open_evidence(self) -> dict[str, Any]:
        today = self._today_tw_date_str()
        self._maybe_probe_today_contract(today)
        return {
            "tw_date": today,
            "contract_fresh_today": self._contract_update_date_seen == today,
            "real_tick_after_open": self._real_tick_after_open_tw_date == today,
        }

    def probe_market_activity_today(self) -> Optional[bool]:
        """One snapshot of the heartbeat contract: True = traded today, False = still showing a prior day, None = n/a."""
        if not self.is_healthy() or self._api is None:
            return None
        try:
            c = self._get_tw_contract(TW_HEARTBEAT_SYMBOLS[0], allow_refresh=False)
            self._record_snapshot_call(1)
            snaps = self._api.snapshots([c]) or []
        except Exception:
            return None
        if not snaps or self._normalize_tw_code(getattr(snaps[0], "code", "")) != TW_HEARTBEAT_SYMBOLS[0]:
            return None
        ts_iso, _ = self._parse_tw_snapshot_ts(snaps[0])
        try:
            dt_tw = datetime.fromisoformat(ts_iso).astimezone(TW_TZ)
        except Exception:
            return None
        vol = float(getattr(snaps[0], "total_volume", 0) or 0)
        if dt_tw.date().isoformat() == self._today_tw_date_str() and (dt_tw.hour, dt_tw.minute) >= (9, 0) and vol > 0:
            self._real_tick_after_open_tw_date = self._today_tw_date_str()
            return True
        return False

    def mark_market_closed_today(self) -> None:
        """Observed closure (typhoon): stop today's daily contract re-fetch loop immediately."""
        self._contract_refetch_done_tw_date = self._today_tw_date_str()

    def clear_market_closed_today(self) -> None:
        """Red-team P0-1: a closure observed by mistake was reverted -> resume today's contract re-fetch loop."""
        today = self._today_tw_date_str()
        if self._contract_refetch_done_tw_date == today and self._contract_update_date_seen != today:
            self._contract_refetch_done_tw_date = ""
            self._contract_refetch_attempts_today = 0

    def _odd_subscribe_args(self, sj: Any) -> tuple[Any, Any, Any]:
        qt_ns = getattr(sj, "QuoteType", None) if sj else None
        tick = getattr(qt_ns, "Tick", "tick") if qt_ns else "tick"
        bidask = getattr(qt_ns, "BidAsk", "bidask") if qt_ns else "bidask"
        qv = getattr(getattr(sj, "QuoteVersion", None), "v1", None) if sj else None
        return tick, bidask, qv

    def _subscribe_odd(self, api: Any, sj: Any, contract: Any) -> None:
        tick, bidask, qv = self._odd_subscribe_args(sj)
        for qt in (tick, bidask):
            if qv is not None:
                api.subscribe(contract, quote_type=qt, intraday_odd=True, version=qv)
            else:
                api.subscribe(contract, quote_type=qt, intraday_odd=True)

    def _unsubscribe_odd(self, api: Any, sj: Any, contract: Any) -> None:
        if not hasattr(api, "unsubscribe"):
            return
        tick, bidask, qv = self._odd_subscribe_args(sj)
        for qt in (tick, bidask):
            try:
                if qv is not None:
                    api.unsubscribe(contract, quote_type=qt, intraday_odd=True, version=qv)
                else:
                    api.unsubscribe(contract, quote_type=qt, intraday_odd=True)
            except Exception:
                pass

    def sync_subscriptions(
        self,
        symbols: list[str],
        *,
        priority_symbols: Optional[list[str]] = None,
        odd_lot_symbols: Optional[list[str]] = None,
    ) -> int:
        """Maintain passive real-time TW subscriptions within ONE 150-slot budget:
        common Tick = 1 slot; an odd-lot symbol costs 2 more (odd Tick + odd BidAsk).
        Priority: common ticks of odd-needed + priority symbols, then their odd streams, then the rest,
        then a liquid heartbeat contract if a slot is still free."""
        budget = self._subscription_limit
        prio: list[str] = []
        seen: set[str] = set()
        odd_order: list[str] = []
        for raw in list(odd_lot_symbols or []):
            s = self._normalize_tw_code(raw)
            if s and s not in odd_order:
                odd_order.append(s)
        for raw in odd_order + list(priority_symbols or []):
            s = self._normalize_tw_code(raw)
            if s and s not in seen:
                seen.add(s)
                prio.append(s)
        rest: list[str] = []
        for raw in list(symbols or []):
            s = self._normalize_tw_code(raw)
            if s and s not in seen:
                seen.add(s)
                rest.append(s)
        ordered: list[str] = prio[:budget]
        used = len(ordered)
        odd_wanted: list[str] = []
        for s in odd_order:
            if s in ordered and used + 2 <= budget:
                odd_wanted.append(s)
                used += 2
        for s in rest:
            if used >= budget:
                break
            ordered.append(s)
            used += 1
        for hb in TW_HEARTBEAT_SYMBOLS:
            if hb not in ordered and used < budget:
                ordered.append(hb)
                used += 1

        # P2-7: Run any daily contract refresh OUTSIDE `_sub_lock` so slow `fetch_contracts()` never stalls `get_status()`!
        if self.is_healthy() and self._api is not None:
            self._maybe_refresh_daily_contracts()

        with self._sub_lock:
            self._desired_symbols = list(ordered)
            self._desired_odd_symbols = list(odd_wanted)
            if not self.is_healthy() or self._api is None or not hasattr(self._api, "subscribe"):
                return len(self._subscribed_symbols)

            sj = self._import_shioaji()
            qt = getattr(getattr(sj, "QuoteType", None), "Tick", "tick") if sj else "tick"
            qv = getattr(getattr(sj, "QuoteVersion", None), "v1", None) if sj else None

            desired_set = set(ordered)
            to_remove = [s for s in list(self._subscribed_symbols.keys()) if s not in desired_set]
            for s in to_remove:
                c = self._subscribed_symbols.pop(s, None)
                if c is not None and hasattr(self._api, "unsubscribe"):
                    try:
                        if qv is not None:
                            self._api.unsubscribe(c, quote_type=qt, version=qv)
                        else:
                            self._api.unsubscribe(c, quote_type=qt)
                    except Exception:
                        pass

            newly_added_unseeded: list[tuple[str, Any]] = []
            for s in ordered:
                if s in self._subscribed_symbols:
                    continue
                try:
                    c = self._get_tw_contract(s, allow_refresh=False)
                    if qv is not None:
                        self._api.subscribe(c, quote_type=qt, version=qv)
                    else:
                        self._api.subscribe(c, quote_type=qt)
                    self._subscribed_symbols[s] = c
                    if s not in self._snap_cache:
                        newly_added_unseeded.append((s, c))
                except Exception as exc:
                    logger.debug("Shioaji TW subscribe skipped for %s: %s", s, exc)

            odd_set = set(odd_wanted)
            for s in [x for x in list(self._odd_subscribed.keys()) if x not in odd_set]:
                c_old = self._odd_subscribed.pop(s, None)
                if c_old is not None:
                    self._unsubscribe_odd(self._api, sj, c_old)
            for s in odd_wanted:
                if s in self._odd_subscribed:
                    continue
                c_odd = self._subscribed_symbols.get(s)
                if c_odd is None:
                    continue
                try:
                    self._subscribe_odd(self._api, sj, c_odd)
                    self._odd_subscribed[s] = c_odd
                except Exception as exc:
                    logger.debug("Shioaji TW odd-lot subscribe skipped for %s: %s", s, exc)

            sub_count = len(self._subscribed_symbols)

        if newly_added_unseeded and self.is_healthy() and self._api is not None:
            now = time.monotonic()
            contracts = [c for _, c in newly_added_unseeded]
            wanted = {s for s, _ in newly_added_unseeded}
            try:
                self._record_snapshot_call(len(contracts))
                snaps = self._api.snapshots(contracts) or []
                for snap in snaps:
                    code = self._normalize_tw_code(getattr(snap, "code", ""))
                    if not code or code not in wanted:
                        continue
                    q = self._parse_snapshot_quote(code, snap)
                    if q is not None:
                        self._store_tw_quote(code, now, q)
                        self._quote_fallback_active = False
                        self._consecutive_quote_errors = 0
                        self._quote_error_symbols.discard(code)
                        self._last_broker_ok_mono = now
            except Exception as exc:
                logger.debug("Shioaji TW initial snapshot seed failed (%d syms): %s", len(contracts), exc)
        return sub_count

    def prefetch_quotes(self, symbols: list[str]) -> None:
        """Batch-fetch TW snapshots ONLY for symbols whose stream/cache TTL has expired."""
        if not self.is_healthy() or not symbols:
            return
        now = time.monotonic()
        need: list[str] = []
        for s in symbols:
            sym = self._normalize_tw_code(s)
            if not sym:
                continue
            cached = self._snap_cache.get(sym)
            ttl = self._effective_snap_ttl(sym)
            if not cached or (now - cached[0]) >= ttl:
                if sym not in need:
                    need.append(sym)
        if not need:
            return
        try:
            contracts = []
            sym_order = []
            for sym in need:
                try:
                    contracts.append(self._get_tw_contract(sym))
                    sym_order.append(sym)
                except Exception:
                    continue
            if not contracts:
                return
            self._record_snapshot_call(len(contracts))
            snaps = self._api.snapshots(contracts) or []
            wanted_syms = set(sym_order)
            for snap in snaps:
                code = self._normalize_tw_code(getattr(snap, "code", ""))
                if not code or code not in wanted_syms:
                    continue
                q = self._parse_snapshot_quote(code, snap)
                if q is not None:
                    self._store_tw_quote(code, now, q)
                    self._quote_fallback_active = False
                    self._consecutive_quote_errors = 0
                    self._quote_error_symbols.discard(code)
                    self._last_broker_ok_mono = now
        except Exception as exc:
            self._quote_fallback_active = True
            self._consecutive_quote_errors += 1
            for s_err in sym_order:
                self._quote_error_symbols.add(s_err)
            logger.warning(
                "Shioaji TW batch snapshots failed (#%d, syms=%d, %s); falling back to Yahoo",
                self._consecutive_quote_errors,
                len(self._quote_error_symbols),
                exc,
            )
            if len(self._quote_error_symbols) >= 2:
                self._quote_error_symbols.clear()
                self._refresh_broker_trades()

    def _with_halt(self, sym, quote):
        with self._sub_lock:
            return overlay_halt(quote, self._tw_halted(sym) or getattr(quote, "is_halted", False))

    def _fallback_quote(self, sym):
        return self._with_halt(sym, self.market_data.get_raw_quote_no_override(sym))

    def get_cached_quote_with_age(self, symbol: str) -> tuple[Optional[Quote], Optional[float]]:
        sym = self._normalize_tw_code(symbol)
        snap_q: Optional[Quote] = None
        snap_age: Optional[float] = None
        cached = self._snap_cache.get(sym)
        if cached is not None and cached[1].price > 0 and not cached[1].is_override:
            snap_age = max(time.monotonic() - float(cached[0]), 0.0)
            snap_q = self._with_halt(sym, cached[1])
            if is_quote_valuation_stale(snap_q, snap_age) and not snap_q.is_stale:
                snap_q = snap_q.model_copy(update={"is_stale": True})

        raw_q, raw_age = self.market_data.get_cached_raw_quote_with_age_no_override(sym)
        raw_q = self._with_halt(sym, raw_q)
        if raw_q is not None and is_quote_valuation_stale(raw_q, raw_age) and not raw_q.is_stale:
            raw_q = raw_q.model_copy(update={"is_stale": True})

        if snap_q is not None and raw_q is not None:
            assert snap_age is not None and raw_age is not None
            snap_stale = is_quote_valuation_stale(snap_q, snap_age)
            raw_stale = is_quote_valuation_stale(raw_q, raw_age)
            if snap_stale != raw_stale:
                return (snap_q, snap_age) if not snap_stale else (raw_q, raw_age)
            snap_mkt_ts = quote_market_epoch(snap_q)
            raw_mkt_ts = quote_market_epoch(raw_q)
            if snap_mkt_ts is not None and raw_mkt_ts is not None:
                if raw_mkt_ts > snap_mkt_ts + 60.0:
                    return raw_q, raw_age
                if snap_mkt_ts > raw_mkt_ts + 60.0:
                    return snap_q, snap_age
            if snap_age <= 900.0:
                return snap_q, snap_age
            if snap_age <= raw_age:
                return snap_q, snap_age
            return raw_q, raw_age
        if snap_q is not None:
            return snap_q, snap_age
        if raw_q is not None:
            return raw_q, raw_age
        return None, None

    def get_cached_quote(self, symbol: str) -> Optional[Quote]:
        return self.get_cached_quote_with_age(symbol)[0]

    def _normalize_symbol(self, symbol: str) -> str:
        return self._normalize_tw_code(symbol)

    def get_quote(self, symbol: str) -> Quote:
        """Authoritative trading quote: fresh streaming/cached quote first, else ONE single-flight broker snapshot."""
        sym = self._normalize_tw_code(symbol)
        now = time.monotonic()
        cached = self._snap_cache.get(sym)
        if cached and (now - cached[0]) < self._effective_snap_ttl(sym):
            return self._with_halt(sym, cached[1])
        if not (self._connected and self._api is not None):
            return self._fallback_quote(sym)
        # Single-flight: concurrent callers for the same symbol share ONE snapshots() request
        with self._single_flight_lock(sym):
            now = time.monotonic()
            cached = self._snap_cache.get(sym)
            if cached and (now - cached[0]) < self._effective_snap_ttl(sym):
                return self._with_halt(sym, cached[1])
            return self._get_quote_snapshot_locked(sym, now)

    def _get_quote_snapshot_locked(self, sym: str, now: float) -> Quote:
        if self._connected and self._api is not None:
            try:
                contract = self._get_tw_contract(sym)
                if self._normalize_tw_code(getattr(contract, "code", "")) != sym:
                    return self._fallback_quote(sym)
            except Exception as c_exc:
                logger.debug("Shioaji TW contract lookup missed for %s (%s); using Yahoo quote", sym, c_exc)
                return self._fallback_quote(sym)
            try:
                self._record_snapshot_call(1)
                snaps = self._api.snapshots([contract])
                if snaps:
                    q = self._parse_snapshot_quote(sym, snaps[0])
                    if q is not None:
                        q = self._store_tw_quote(sym, now, q)
                        self._quote_fallback_active = False
                        self._consecutive_quote_errors = 0
                        self._quote_error_symbols.discard(sym)
                        self._last_broker_ok_mono = now
                        return q
            except Exception as exc:
                self._quote_fallback_active = True
                self._consecutive_quote_errors += 1
                self._quote_error_symbols.add(sym)
                logger.warning(
                    "Shioaji TW snapshot failed for %s (#%d, distinct_syms=%d, %s); falling back to Yahoo",
                    sym,
                    self._consecutive_quote_errors,
                    len(self._quote_error_symbols),
                    exc,
                )
                if len(self._quote_error_symbols) >= 2:
                    self._quote_error_symbols.clear()
                    self._refresh_broker_trades()
        return self._fallback_quote(sym)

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
            self._normalize_tw_code(symbol),
            days=days,
            allow_synthetic_fallback=False,
            apply_override=False,
            check_et_date=check_et_date,
        )

    def _build_shioaji_tw_order(
        self, sj: Any, req: BrokerOrderRequest, contract: Any
    ) -> tuple[Any, float, str, str]:
        """Build canonical Shioaji v1.8.0 `StockOrder` translating shares (股) transparently to
        `IntradayOdd` (1–999 股) or `Common` (exact 1,000-share multiples).
        Returns `(order_obj, effective_price, tw_tif, lot_label_zh)`.
        """
        action = "Buy" if req.action == "BUY" else "Sell"
        tw_tif = "ROD" if req.tif == "DAY" else req.tif
        is_odd = req.quantity < 1000

        lot_enum = getattr(sj, "StockOrderLot", None)
        cond_enum = getattr(sj, "StockOrderCond", None)
        if is_odd:
            order_lot = getattr(lot_enum, "IntradayOdd", "IntradayOdd") if lot_enum else "IntradayOdd"
            order_qty = int(req.quantity)
            lot_label = "盤中零股"
        else:
            order_lot = getattr(lot_enum, "Common", "Common") if lot_enum else "Common"
            order_qty = int(req.quantity // 1000)
            lot_label = "整股"

        order_cond = getattr(cond_enum, "Cash", "Cash") if cond_enum else "Cash"

        if req.order_type == "MKT":
            order_price = 0.0
        else:
            fresh_limits = self._contract_limits_fresh_today(contract)
            ld_raw = float(getattr(contract, "limit_down", 0) or 0) if fresh_limits else 0.0
            lu_raw = float(getattr(contract, "limit_up", 0) or 0) if fresh_limits else 0.0
            order_price = round_tw_price(
                req.limit_price,
                self._normalize_tw_code(req.symbol),
                direction="down" if req.action == "BUY" else "up",
                limit_down=ld_raw if ld_raw > 0 else None,
                limit_up=lu_raw if lu_raw > 0 else None,
                clamp_action=req.action,
            )

        order_cls = getattr(sj, "StockOrder", None) or sj.Order
        order = order_cls(
            action=action,
            price=order_price,
            quantity=order_qty,
            price_type=req.order_type,  # "LMT" or "MKT"
            time_in_force=tw_tif,       # "ROD", "IOC", "FOK"
            order_lot=order_lot,
            order_cond=order_cond,
            account=self._tw_account,
        )
        return order, order_price, tw_tif, lot_label

    def place_order(self, req: BrokerOrderRequest) -> BrokerOrderResult:
        # Strict pre-flight rejections (order has NOT left our process -> safe to return "rejected")
        if req.quantity <= 0:
            return BrokerOrderResult(
                broker_order_id="",
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message="台股委託股數必須為大於 0 的整數",
            )
        if not is_valid_tw_order_qty(req.quantity):
            whole_part = (req.quantity // 1000) * 1000
            odd_part = req.quantity % 1000
            return BrokerOrderResult(
                broker_order_id="",
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message=(
                    f"台股單筆委託支援 1~999 股（盤中零股）或 1,000 股整數倍；目前 {req.quantity:,} 股"
                    f"請分兩筆送出（先 {whole_part:,} 股，再 {odd_part:,} 股）"
                ),
            )
        if req.tif == "ATC":
            return BrokerOrderResult(
                broker_order_id="",
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message="台股不支援收盤價委託 (ATC)，請改用 ROD / IOC / FOK",
            )
        tw_tif = "ROD" if req.tif == "DAY" else req.tif
        if req.quantity < 1000:
            if req.order_type == "MKT":
                return BrokerOrderResult(
                    broker_order_id="",
                    status="rejected",
                    fill_price=None,
                    notional_usd=0.0,
                    fee_usd=0.0,
                    message="台股盤中零股（1~999 股）僅支援限價單 LMT，請改用限價單",
                )
            if tw_tif != "ROD":
                return BrokerOrderResult(
                    broker_order_id="",
                    status="rejected",
                    fill_price=None,
                    notional_usd=0.0,
                    fee_usd=0.0,
                    message="台股盤中零股（1~999 股）僅支援當日有效 ROD",
                )
        if req.order_type == "LMT" and (not req.limit_price or req.limit_price <= 0):
            return BrokerOrderResult(
                broker_order_id="",
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message="限價單必須指定大於 0 的限價",
            )

        if not self._session_account_ok() or self._api is None or self._tw_account is None:
            return BrokerOrderResult(
                broker_order_id="",
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message=self._last_error or "永豐台股 Shioaji S 帳戶尚未完成連線，無法送出委託。",
            )
        if self._degraded:
            return BrokerOrderResult(
                broker_order_id="",
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message="永豐台股 API 同步降級中，已暫停送出新單，待連線與對帳恢復後再試。",
            )

        sj = self._import_shioaji()
        if sj is None:
            return BrokerOrderResult(
                broker_order_id="",
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message="未安裝 shioaji 套件",
            )
        if self._ca_expired_flag:
            return BrokerOrderResult(
                broker_order_id="", status="rejected", fill_price=None, notional_usd=0.0, fee_usd=0.0,
                message="永豐 CA 憑證已過期（未送出），請更新憑證後重新連線", error_code="ca_expired",
            )
        if time.monotonic() < self._maintenance_block_until_mono:
            return BrokerOrderResult(
                broker_order_id="", status="rejected", fill_price=None, notional_usd=0.0, fee_usd=0.0,
                message="永豐系統維護中（未送達交易所，稍後自動重試）", error_code="system_maintenance",
            )

        try:
            contract = self._get_tw_contract(req.symbol)
            order, eff_price, eff_tif, lot_label = self._build_shioaji_tw_order(sj, req, contract)
        except Exception as exc:
            return BrokerOrderResult(
                broker_order_id="",
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message=f"永豐台股委託物件建立失敗（未送出）：{exc}",
            )

        definite_reject_types = tuple(
            cls
            for cls in (
                getattr(sj, "ShioajiValueError", None),
                getattr(sj, "ShioajiTypeError", None),
                getattr(sj, "AccountNotProvideError", None),
                getattr(sj, "CaError", None),
                getattr(sj, "AccountNotSignError", None),
                getattr(sj, "AuthError", None),
                getattr(sj, "TokenError", None),
                getattr(sj, "BadRequestError", None),
                getattr(sj, "ValidationError", None),
            )
            if isinstance(cls, type) and issubclass(cls, BaseException)
        )
        auth_error_types = tuple(
            cls
            for cls in (
                getattr(sj, "AuthError", None),
                getattr(sj, "TokenError", None),
            )
            if isinstance(cls, type) and issubclass(cls, BaseException)
        )
        try:
            if not self._session_account_ok():
                return BrokerOrderResult("", "rejected", None, 0, 0, message=self._last_error)
            trade = self._api.place_order(contract, order)
        except Exception as exc:
            kind = classify_place_order_exception(sj, exc)
            if kind in ("system_maintenance", "ca_expired", "rate_limited"):
                # P0-3: definitely NOT sent to the exchange -> clean, retryable rejection (never lock the leg unknown)
                if kind == "system_maintenance":
                    self._maintenance_block_until_mono = time.monotonic() + SYSTEM_MAINTENANCE_BLOCK_SEC
                    msg = f"永豐系統維護中（SystemMaintenance，未送達交易所，可安全重試）：{exc}"
                elif kind == "ca_expired":
                    self._ca_expired_flag = True
                    self._last_error = "永豐 CA 憑證已過期，所有委託無法送出，請至永豐更新憑證後重新連線"
                    msg = f"永豐 CA 憑證已過期（CaExpiredError，未送出）：{exc}"
                else:
                    msg = f"永豐流量／頻率限制（未送出，稍後重試）：{exc}"
                return BrokerOrderResult(
                    broker_order_id="", status="rejected", fill_price=None, notional_usd=0.0, fee_usd=0.0,
                    message=msg, error_code=ERROR_CODE_FOR_KIND[kind],
                )
            if kind == "outcome_unknown":
                return BrokerOrderResult(
                    broker_order_id="", status="unknown", fill_price=None,
                    notional_usd=round((eff_price or req.limit_price) * req.quantity, 2), fee_usd=0.0,
                    message=f"永豐台股回報委託結果不明（OrderOutcomeUnknownError，可能已送達，禁止重送，待對帳）：{exc}",
                    error_code=ERROR_CODE_FOR_KIND[kind],
                )
            if definite_reject_types and isinstance(exc, definite_reject_types):
                if auth_error_types and isinstance(exc, auth_error_types):
                    self._degraded = True
                    self._connected = False
                    self._last_error = f"永豐台股連線驗證失效（{type(exc).__name__}），已排程自動重連：{exc}"
                return BrokerOrderResult(
                    broker_order_id="",
                    status="rejected",
                    fill_price=None,
                    notional_usd=0.0,
                    fee_usd=0.0,
                    message=f"永豐台股下單前置／驗證拒單（{type(exc).__name__}，未送進撮合）：{exc}",
                )
            logger.error(
                "Shioaji TW place_order raised ambiguous error for %s %s: %s",
                req.action,
                req.symbol,
                exc,
            )
            return BrokerOrderResult(
                broker_order_id="",
                status="unknown",
                fill_price=None,
                notional_usd=round((eff_price or req.limit_price) * req.quantity, 2),
                fee_usd=0.0,
                message=f"永豐台股下單逾時或連線異常（委託可能已送達，已鎖定待對帳）：{exc}",
            )

        order_obj = getattr(trade, "order", None)
        status_obj = getattr(trade, "status", None)
        order_id = str(
            getattr(order_obj, "id", None) or getattr(status_obj, "id", None) or ""
        ).strip()
        if not order_id:
            logger.error("Shioaji TW place_order returned empty order_id for %s %s", req.action, req.symbol)
            return BrokerOrderResult(
                broker_order_id="",
                status="unknown",
                fill_price=None,
                notional_usd=round((eff_price or req.limit_price) * req.quantity, 2),
                fee_usd=0.0,
                initial_update=self._parse_trade_to_update(trade, placement=True),
                message="永豐台股未回傳委託單號，已鎖定該批次並交由 list_trades 對帳確認",
            )

        # P2-3: Record exact placed lot multiplier (1 for IntradayOdd, 1000 for Common) BEFORE parsing or refresh
        # so a later lot-less trade update from `list_trades()` can NEVER erase our known lot type!
        placed_mult = 1 if req.quantity < 1000 else 1000
        day, conflict = _trade_day(status_obj, False, order_obj)
        if not conflict and self.owns_trade_account(account_identity(getattr(order_obj, "account", None))):
            self._order_lot_mult_by_id[order_id, day] = placed_mult
        if len(self._order_lot_mult_by_id) > 500:
            for old_oid in list(self._order_lot_mult_by_id.keys())[:-400]:
                self._order_lot_mult_by_id.pop(old_oid, None)

        parsed_init = self._parse_trade_to_update(trade)
        if parsed_init is not None and (parsed_init.status == "unknown" or parsed_init.unproven_working):
            self._active_trades[order_id] = trade
            self._trades_dirty = True
            return BrokerOrderResult(
                broker_order_id=order_id, status="unknown", fill_price=None, notional_usd=0,
                fee_usd=0, message=parsed_init.message, initial_update=parsed_init,
            )
        if parsed_init is not None and parsed_init.status == "rejected" and not parsed_init.filled_qty:
            return BrokerOrderResult(
                broker_order_id=order_id,
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message=f"永豐台股立即拒單：{parsed_init.message}",
            )

        self._active_trades[order_id] = trade
        self._trades_dirty = True
        ref_px = eff_price if eff_price > 0 else req.limit_price
        fb = compute_tw_order_fees(
            action=req.action,
            quantity=req.quantity,
            unit_price=ref_px,
            symbol=self._normalize_tw_code(req.symbol),
            tw_fee_discount=self.settings.tw_fee_discount,
            tw_odd_lot_min_fee_twd=self.settings.tw_odd_lot_min_fee_twd,
            tw_common_lot_min_fee_twd=self.settings.tw_common_lot_min_fee_twd,
            tw_stock_tax_rate_pct=self.settings.tw_stock_tax_rate_pct,
            tw_etf_tax_rate_pct=self.settings.tw_etf_tax_rate_pct,
            order_type=req.order_type,
            tif=eff_tif,
            actual_order_lot="IntradayOdd" if req.quantity < 1000 else "Common",
        )
        return BrokerOrderResult(
            broker_order_id=order_id,
            status="submitted",
            initial_update=parsed_init,
            fill_price=None,
            notional_usd=fb.gross_order_value_usd,
            fee_usd=fb.total_fees_usd,
            message=(
                f"已送出永豐台股 {req.action} {req.quantity:,} 股 {self._normalize_tw_code(req.symbol)} "
                f"@ NT${ref_px:,.2f} ({req.order_type}/{eff_tif} · {lot_label})"
            ),
        )

    def set_order_callback(
        self, callback: Optional[Callable[[BrokerOrderUpdate], None]]
    ) -> None:
        self._order_callback = callback

    def set_sync_trigger(self, trigger: Optional[Callable[[], None]]) -> None:
        self._sync_trigger = trigger

    def _schedule_async_sync(self) -> None:
        trigger = self._sync_trigger
        if trigger is None:
            return
        with self._sync_timer_lock:
            if self._sync_pending:
                return
            self._sync_pending = True

        def _worker() -> None:
            try:
                trigger()
            except Exception:
                logger.exception("Async Shioaji TW order sync failed")
            finally:
                with self._sync_timer_lock:
                    self._sync_pending = False

        threading.Thread(target=_worker, daemon=True, name="shioaji-tw-order-sync").start()

    def _on_shioaji_callback(
        self, stat: Any, msg: Any, expected_gen: Optional[int] = None
    ) -> None:
        try:
            if expected_gen is not None and expected_gen != self._session_gen:
                return
            logger.info("Shioaji TW order callback received: stat=%s", stat)
            self._trades_dirty = True
            self._last_broker_ok_mono = time.monotonic()
            self._schedule_async_sync()
        except Exception:
            logger.exception("Error handling Shioaji TW order callback")

    def _on_shioaji_session_down(self, expected_gen: Optional[int] = None) -> None:
        if expected_gen is not None and expected_gen != self._session_gen:
            return
        logger.warning("Shioaji TW session_down callback fired; scheduling automatic self-recovery")
        self._degraded = True
        self._connected = False
        self._last_error = "永豐台股連線中斷（session_down），已排程自動重連"

    def _on_shioaji_event(
        self,
        resp_code: Any,
        event_code: Any,
        info: Any,
        event: Any,
        expected_gen: Optional[int] = None,
    ) -> None:
        try:
            if expected_gen is not None and expected_gen != self._session_gen:
                return
            ev_int = int(event_code) if event_code is not None and str(event_code).lstrip("-").isdigit() else None
            rc_int = int(resp_code) if resp_code is not None and str(resp_code).lstrip("-").isdigit() else 0
            rc_ok = rc_int in (0, 200)
            txt = f"{info or ''} {event or ''}".lower()

            if ev_int in (0, 13) and rc_ok:
                if self._degraded and self._connected:
                    cur_gen = self._session_gen

                    def _verify_and_sync() -> None:
                        try:
                            if self._session_gen == cur_gen and self._connected:
                                self._trades_dirty = True
                                self._refresh_broker_trades()
                            self._schedule_async_sync()
                        except Exception:
                            logger.exception("Shioaji TW reconnect verification probe failed")

                    threading.Thread(
                        target=_verify_and_sync, daemon=True, name="shioaji-tw-reconnect-verify"
                    ).start()
                return

            if ev_int in (16, 18) and rc_ok:
                return

            is_disconnect = (
                ev_int in (1, 2, 12)
                or any(tok in txt for tok in ("disconnect", "downerror", "broken", "kick", "reconnecting"))
                or ((not rc_ok) and any(tok in txt for tok in ("session", "socket", "timeout", "closed")))
            )
            if is_disconnect:
                self._degraded = True
                self._last_error = f"永豐台股連線中斷事件 (code={event_code}): {str(info or event)[:140]}"
                if ev_int in (1, 2) or "kick" in txt:
                    self._connected = False
        except Exception:
            logger.exception("Error handling Shioaji TW session event callback")

    @staticmethod
    def _map_status(raw_status: str, filled_qty: Decimal | int, order_qty: Decimal | int) -> str:
        # P0-1: `Inactive` -> "unknown" (NEVER "cancelled": no reservation release, no duplicate order)
        return map_shioaji_status(raw_status, filled_qty, order_qty)

    @staticmethod
    def _lot_share_multiplier(order_obj: Any) -> Optional[int]:
        """Convert Taiwan `Common` lot orders (1 lot = 1,000 shares) to exact shares; keep `Odd`/`IntradayOdd` at 1.
        Returns `None` if `order_lot` is missing/unrecognized so caller NEVER silently multiplies an odd lot by 1,000!
        """
        raw_lot = getattr(order_obj, "order_lot", None)
        if raw_lot is None:
            return None
        lot_str = str(getattr(raw_lot, "value", raw_lot) or "").strip().lower()
        if not lot_str:
            return None
        if "odd" in lot_str:
            return 1
        if any(tok in lot_str for tok in ("common", "fixing", "block")):
            return 1000
        return None

    def owns_trade_account(self, identity):
        account = getattr(self, "_tw_account", None)
        pinned = getattr(self, "_pinned_account_identity", None)
        return ((pinned is None or identity == pinned)
                and ((pinned is None and not self._require_branch()) or self._session_account_ok())
                and owns_account(account, identity, "S", self._require_branch()))

    def _require_branch(self):
        return not getattr(getattr(self, "settings", None), "shioaji_simulation", True)

    def _parse_trade_to_update(self, trade: Any, *, placement: bool = False) -> Optional[BrokerOrderUpdate]:
        order_obj = getattr(trade, "order", None)
        status_obj = getattr(trade, "status", None)
        contract_obj = getattr(trade, "contract", None)
        if order_obj is None:
            return None

        order_id = str(getattr(order_obj, "id", "") or getattr(status_obj, "id", "") or "").strip()
        if not order_id and not placement:
            return None
        sym = self._normalize_tw_code(getattr(contract_obj, "code", ""))
        raw_action = getattr(order_obj, "action", None)
        if raw_action is None:
            return None
        act_val = str(getattr(raw_action, "value", raw_action) or "").strip().upper()
        if act_val in ("BUY", "B") or act_val.endswith(".BUY"):
            act: Literal["BUY", "SELL"] = "BUY"
        elif act_val in ("SELL", "S") or act_val.endswith(".SELL"):
            act = "SELL"
        else:
            return None

        mult_int = self._lot_share_multiplier(order_obj)
        day, conflict = _trade_day(status_obj, False, order_obj)
        lot_key = (order_id, day)
        identity = account_identity(getattr(order_obj, "account", None))
        if order_id and not conflict and self.owns_trade_account(identity):
            if mult_int is not None:
                self._order_lot_mult_by_id[lot_key] = mult_int
            else:
                mult_int = self._order_lot_mult_by_id.get(lot_key)
        if mult_int is None:
            logger.error(
                "Shioaji TW trade %s (%s) missing recognizable order_lot; refusing 1000x guess -> unknown",
                order_id,
                sym,
            )
            order_price = float(self._parse_decimal(getattr(order_obj, "price", 0)))
            return BrokerOrderUpdate(
                broker_order_id=order_id,
                symbol=sym,
                action=act,
                status="unknown",
                order_qty=int(self._parse_decimal(getattr(order_obj, "quantity", 0))),
                filled_qty=0,
                avg_fill_price=None,
                limit_price=round(order_price, 4) if order_price > 0 else None,
                deals_qty=0,
                price_is_tentative=True,
                has_fractional_fill=False,
                exact_filled_qty=None,
                identity_conflict=True, sdk_report=True,
                account_identity=identity, trade_date_ymd=day,
                message="永豐台股回報無法辨認整股或零股，仍保留圈存。請核對券商委託股數。"
            )

        mult = Decimal(mult_int)
        raw_quantity = getattr(order_obj, "quantity", None)
        order_qty_dec = self._parse_decimal(raw_quantity) * mult if raw_quantity is not None else None
        order_price = getattr(order_obj, "price", 0) or 0

        return parse_execution(
            status_obj, order_id=order_id, symbol=sym, action=act,
            order=order_obj, account=getattr(self, "_tw_account", None),
            require_branch=self._require_branch(),
            quantity=order_qty_dec, limit=order_price, multiplier=mult,
        )

    def _refresh_broker_trades(self) -> tuple[bool, list[Any]]:
        if not self._session_account_ok() or self._api is None:
            return False, []
        # P1-3: Clear dirty flag BEFORE calling update_status() so any order callback firing concurrently
        # during the RPC re-sets `_trades_dirty = True` and is NEVER dropped!
        self._trades_dirty = False
        try:
            if self._tw_account is not None:
                self._api.update_status(self._tw_account)
            else:
                self._api.update_status()
            live_trades = list(self._api.list_trades() or [])
            # P1-3: ALWAYS rebuild `_cached_trade_updates` right here so callers like `_reconcile_unknown_orders`
            # or `check_session_health` NEVER leave `sync_open_orders(force=False)` reading a stale cache!
            live_trades = stage_snapshots(self, live_trades)
            self._last_trade_poll_mono = time.monotonic()
            self._mark_broker_healthy_ok()
            return True, live_trades
        except Exception as exc:
            self._trades_dirty = True
            self._consecutive_sync_errors += 1
            self._degraded = True
            self._last_error = f"永豐台股委託同步失敗：{exc}"
            logger.error(
                "Shioaji TW update_status/list_trades failed (#%d): %s",
                self._consecutive_sync_errors,
                exc,
            )
            if self._consecutive_sync_errors >= 3:
                self._connected = False
            return False, []

    def list_all_trades(self) -> list[BrokerOrderUpdate]:
        ok, _ = self._refresh_broker_trades()
        return [u for day in self._dated_trade_updates.values() for u in day.values()] if ok else []

    def sync_open_orders(
        self, order_ids: list[str], *, force: bool = True
    ) -> dict[str, BrokerOrderUpdate]:
        if not self._session_account_ok() or self._api is None or not order_ids:
            return {}
        now_mono = time.monotonic()
        if (
            not force
            and self._order_callback_registered
            and not self._trades_dirty
            and (now_mono - self._last_trade_poll_mono) < self._trade_poll_min_interval_sec
            and all(
                oid in self._cached_trade_updates and not self._cached_trade_updates[oid].price_is_tentative
                and self._cached_trade_updates[oid].status != "filled"
                and not self._cached_trade_updates[oid].deal_conflict
                and not self._cached_trade_updates[oid].price_conflict
                for oid in order_ids
            )
        ):
            return {oid: self._cached_trade_updates[oid] for oid in order_ids}

        ok, _ = self._refresh_broker_trades()
        # The refresh already staged this batch. A second parse would lose poll provenance.
        updates = {oid: self._cached_trade_updates[oid] for oid in order_ids
                   if ok and oid in self._cached_trade_updates}
        return updates

    def get_order_status(self, broker_order_id: str) -> Optional[BrokerOrderUpdate]:
        res = self.sync_open_orders([broker_order_id], force=True)
        return res.get(broker_order_id)

    def list_positions(self) -> Optional[list[BrokerPosition]]:
        """Query Taiwan stock positions strictly in **shares (Unit.Share)** so odd-lot & common-lot merge cleanly."""
        if not self._session_account_ok() or self._api is None or self._tw_account is None:
            return None
        try:
            sj = self._import_shioaji()
            unit_share = getattr(getattr(sj, "Unit", None), "Share", "Share") if sj else "Share"
            raw_pos = self._api.list_positions(self._tw_account, unit=unit_share) or []
            # Aggregate by symbol (e.g. if separate rows appear) keeping only Cash long positions
            agg: dict[str, dict[str, float]] = {}
            for p in raw_pos:
                raw_dir = getattr(p, "direction", None)
                dir_val = str(getattr(raw_dir, "value", raw_dir) or "Buy").strip().upper()
                if dir_val in ("SELL", "S") or dir_val.endswith(".SELL"):
                    continue
                # P3-5: Filter out MarginTrading / ShortSelling positions when `cond` is reported (Cash only!)
                raw_cond = getattr(p, "cond", None)
                if raw_cond is not None:
                    cond_val = str(getattr(raw_cond, "value", raw_cond) or "").strip().lower()
                    if cond_val and "cash" not in cond_val:
                        continue
                sym = self._normalize_tw_code(getattr(p, "code", "") or getattr(p, "symbol", ""))
                if not sym:
                    continue
                qty = int(self._parse_decimal(getattr(p, "quantity", 0)))
                if qty <= 0:
                    continue
                avg_p = float(getattr(p, "price", 0) or getattr(p, "avg_price", 0) or 0)
                last_p = float(getattr(p, "last_price", 0) or getattr(p, "market_price", 0) or 0)
                raw_yd = getattr(p, "yd_quantity", None)
                if sym not in agg:
                    agg[sym] = {"qty": 0.0, "cost_val": 0.0, "last_price": last_p, "yd": None}
                agg[sym]["qty"] += qty
                agg[sym]["cost_val"] += qty * avg_p
                if raw_yd is not None:
                    agg[sym]["yd"] = (agg[sym]["yd"] or 0) + int(self._parse_decimal(raw_yd))
                if last_p > 0:
                    agg[sym]["last_price"] = last_p

            untrusted_yd = self._untrusted_yd_symbols(agg, sj)
            positions: list[BrokerPosition] = []
            for sym, rec in agg.items():
                q_int = int(rec["qty"])
                avg_p = (rec["cost_val"] / q_int) if q_int > 0 else 0.0
                yd_val = int(rec["yd"]) if rec.get("yd") is not None else None
                if yd_val is not None and (untrusted_yd is None or sym in untrusted_yd):
                    yd_val = None  # unknown -> the engine's exact local T+0 lock decides (never a 1/1000 sell cap)
                positions.append(
                    BrokerPosition(
                        symbol=sym,
                        quantity=q_int,
                        avg_price=round(avg_p, 4),
                        last_price=round(float(rec["last_price"]), 4),
                        fractional_quantity=0.0,
                        yd_quantity=yd_val,
                    )
                )
            self._mark_broker_healthy_ok()
            return positions
        except Exception as exc:
            self._consecutive_sync_errors += 1
            logger.warning("Shioaji TW list_positions failed (#%d): %s", self._consecutive_sync_errors, exc)
            if self._consecutive_sync_errors >= 3:
                self._degraded = True
                self._connected = False
                self._last_error = f"永豐台股庫存查詢連續異常 {self._consecutive_sync_errors} 次，已觸發自動重連：{exc}"
            return None

    def _untrusted_yd_symbols(self, agg: dict[str, dict[str, Any]], sj: Any) -> Optional[set[str]]:
        """Red-team P1-6: which `yd_quantity` values must NOT be used as a sell cap (None = all of them).

        - Simulation: the sim server has no real "held since yesterday" semantics -> all unknown.
        - Live: `Unit.Share` must report shares. A yd that still looks like LOTS (qty >= 1000 and 0 < yd <= qty // 1000)
          is cross-checked ONCE per login / day against `Unit.Common`. yd identical in both units while qty scales
          -> yd is in lots (SDK unit bug) -> every yd is unknown for this login/day (warning logged). yd scales like
          qty -> trusted. Undecidable (query failed / units ignored) -> only the suspicious symbols are unknown.
        Unknown never means 0: the engine then relies on its exact local T+0 lock."""
        if self.settings.shioaji_simulation:
            return None
        suspicious = {
            s for s, r in agg.items()
            if r.get("yd") is not None and int(r["qty"]) >= 1000 and 0 < int(r["yd"]) <= int(r["qty"]) // 1000
        }
        today = self._today_tw_date_str()
        v_day, v_gen, verdict = self._yd_unit_verdict
        if v_day == today and v_gen == self._session_gen:
            if verdict == "lots":
                return None
            return set() if verdict == "shares" else suspicious
        if not suspicious:
            return set()
        unit_common = getattr(getattr(sj, "Unit", None), "Common", "Common") if sj else "Common"
        try:
            raw_common = self._api.list_positions(self._tw_account, unit=unit_common) or []
        except Exception as exc:
            logger.warning("Shioaji TW yd_quantity unit cross-check (Unit.Common) failed: %s", exc)
            self._yd_unit_verdict = (today, self._session_gen, "unknown")
            return suspicious
        common: dict[str, tuple[int, Optional[int]]] = {}
        for p in raw_common:
            raw_dir = getattr(p, "direction", None)
            dir_val = str(getattr(raw_dir, "value", raw_dir) or "Buy").strip().upper()
            if dir_val in ("SELL", "S") or dir_val.endswith(".SELL"):
                continue
            sym_c = self._normalize_tw_code(getattr(p, "code", "") or getattr(p, "symbol", ""))
            if not sym_c:
                continue
            q_c = int(self._parse_decimal(getattr(p, "quantity", 0)))
            raw_yd_c = getattr(p, "yd_quantity", None)
            prev_q, prev_yd = common.get(sym_c, (0, None))
            yd_c = None if raw_yd_c is None else int(self._parse_decimal(raw_yd_c)) + int(prev_yd or 0)
            common[sym_c] = (prev_q + q_c, yd_c if yd_c is not None else prev_yd)
        lots_bug = scales = False
        for s in suspicious:
            c = common.get(s)
            if c is None or c[1] is None:
                continue
            s_qty, s_yd = int(agg[s]["qty"]), int(agg[s]["yd"])
            c_qty, c_yd = c
            if s_qty > c_qty and c_yd == s_yd:
                lots_bug = True
            elif s_qty > c_qty and c_yd != s_yd:
                scales = True
        if lots_bug:
            logger.warning(
                "Shioaji TW list_positions(unit=Share) returned yd_quantity in LOTS (identical under Unit.Common); "
                "ignoring yd_quantity for this login/day and relying on the exact local T+0 lock"
            )
            self._yd_unit_verdict = (today, self._session_gen, "lots")
            return None
        self._yd_unit_verdict = (today, self._session_gen, "shares" if scales else "unknown")
        return set() if scales else suspicious

    def get_account_balance(self) -> Optional[BrokerAccountBalance]:
        """Query SinoPac Taiwan S-account bank settlement balance (TWD) + T+2 settlements.
        - In simulation mode, Shioaji returns a zero default placeholder, so return None (not authoritative).
        - Balance endpoint errors use an isolated counter and NEVER degrade SELL / take-profit exits!
        """
        if not self._session_account_ok() or self._api is None or self._tw_account is None:
            return None
        if self.settings.shioaji_simulation:
            return None

        try:
            raw_bal = self._api.account_balance(self._tw_account)
            self._balance_error_count = 0
            self._last_broker_ok_mono = time.monotonic()
        except Exception as exc:
            self._balance_error_count += 1
            logger.warning(
                "Shioaji TW account_balance unavailable (isolated #%d; broker stays connected for SELL): %s",
                self._balance_error_count,
                exc,
            )
            return None

        if raw_bal is None:
            return None

        # P0-2: `FetchStatus.Unfetch` / `Fetching` carry a placeholder 0 — NEVER treat it as a real NT$0 balance
        fetch_ok, raw_status = balance_fetch_ok(raw_bal)
        if not fetch_ok:
            logger.warning("Shioaji TW account_balance not fetched (status=%s); treating balance as unavailable", raw_status)
            return None

        raw_acc_bal = getattr(raw_bal, "acc_balance", None)
        if raw_acc_bal is None:
            return None
        try:
            bal_val = float(raw_acc_bal)
        except Exception:
            return None
        if not math.isfinite(bal_val):
            return None

        errmsg = str(getattr(raw_bal, "errmsg", "") or "").strip()
        if errmsg:
            logger.warning("Shioaji TW account_balance returned errmsg=%r (balance=%s); rejecting", errmsg, bal_val)
            return None

        settlement_rows = []
        pending_payable = 0.0
        pending_receivable = 0.0
        settlement_verified = True
        try:
            settlements_raw = self._api.settlements(self._tw_account)
            if settlements_raw is None:
                settlement_verified = False
                logger.warning("Shioaji TW settlements() returned None; marking settlement_verified=False")
            else:
                now_tw = datetime.now(TW_TZ)
                past_t0_bank_cutoff = now_tw.hour >= 10
                for s in settlements_raw:
                    try:
                        row = _settlement_row(s)
                    except (ValueError, TypeError, OverflowError):
                        settlement_verified = False
                        continue
                    settlement_rows.append(row)
                    if row.t_day == 0 and past_t0_bank_cutoff:
                        continue
                    if row.amount < 0:
                        pending_payable -= row.amount
                    else:
                        pending_receivable += row.amount
        except Exception as exc:
            settlement_verified = False
            logger.warning("Shioaji TW settlements() failed; marking settlement_verified=False: %s", exc)

        pending_net = round(pending_receivable - pending_payable, 2)
        return BrokerAccountBalance(
            currency="TWD",
            available_cash_usd=round(bal_val, 2),
            total_cash_usd=round(bal_val, 2),
            pending_settlement_usd=pending_net,
            pending_payable_usd=round(pending_payable, 2),
            pending_receivable_usd=round(pending_receivable, 2),
            settlement_verified=settlement_verified,
            settlement_rows=tuple(settlement_rows),
            raw_status=raw_status,
            message=errmsg or "已取得永豐台股交割帳戶餘額 (TWD)",
        )

    def cancel_order(self, broker_order_id: str, *, verify=None) -> tuple[bool, str]:
        if not self._session_account_ok() or self._api is None:
            return False, "永豐台股 Shioaji 尚未連線，無法撤單"
        cur = self.get_order_status(broker_order_id)
        if (cur is None or cur.identity_conflict or cur.unverified_cancel
                or not cur.cancel_conserved() or not self.owns_trade_account(cur.account_identity) or (verify and not verify(cur))):
            return False, "撤單前無法確認委託歸屬"
        if cur.status == "filled":
            return False, f"委託 {broker_order_id} 已全部成交，無法撤單"
        if cur is not None and cur.status in ("cancelled", "rejected"):
            self._active_trades.pop(broker_order_id, None)
            return True, f"永豐台股委託 {broker_order_id} 已處於撤單／拒單終態"

        trade = self._active_trades.get(broker_order_id)
        if not cancel_target_matches(self, trade, cur, verify):
            return False, "撤單前無法確認委託歸屬"
        try:
            self._trades_dirty = True
            resp = self._api.cancel_order(trade)
        except Exception as exc:
            return False, f"永豐台股撤單失敗：{exc}"
        # P0-5: inspect the returned Trade — a Failed cancel must never be reported as success
        resp_ok, resp_msg = inspect_cancel_response(resp)
        after = self.get_order_status(broker_order_id)
        if after is not None and after.status == "filled":
            return False, f"撤單瞬間委託 {broker_order_id} 已成交，將改以成交入帳"
        if after is not None and after.status in ("cancelled", "rejected"):
            self._active_trades.pop(broker_order_id, None)
            return True, f"永豐台股已確認撤銷委託單 {broker_order_id}"
        if resp_ok is False:
            return False, f"永豐台股撤單遭拒：{resp_msg or '券商回報撤單失敗'}"
        return True, f"已向永豐台股送出撤單請求 {broker_order_id}（等待交易所確認撤銷）"
