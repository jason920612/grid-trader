"""SinoPac Securities Shioaji v1.8+ US Sub-Brokerage (H Account) adapter.

Supports Shioaji v1.8.0+ US stock trading (`region="US"`, H-account whole-share LMT/MKT DAY/ATC).
Safely degrades with clear actionable diagnostics when `shioaji` is not yet installed
or API Key / CA certificate credentials have not been configured.
"""

from __future__ import annotations

import logging
import math
import threading
import time
from datetime import datetime, timezone
from decimal import Decimal, InvalidOperation
from typing import Any, Callable, Literal, Optional

logger = logging.getLogger(__name__)

from ..engine.market_hours import ET_TZ, is_sinopac_maintenance_window
from ..models import AppSettings, BrokerType, KBar, Quote
from .base import (
    BrokerAccountBalance,
    BrokerAdapter,
    BrokerConnectionStatus,
    BrokerOrderRequest,
    BrokerOrderResult,
    BrokerOrderUpdate,
    BrokerPosition,
    is_quote_valuation_stale,
    fresh_us_source,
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
    map_shioaji_status,
    read_ca_expiry,
)
from .shioaji_quota import QUIET_HOLD_TTL_SEC, ShioajiQuotaMixin


class ShioajiUSBroker(ShioajiQuotaMixin, BrokerAdapter):
    """BrokerAdapter wrapping SinoPac Shioaji SDK == 1.8.0 for US sub-brokerage (H account)."""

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
            "shioaji_sim" if settings.shioaji_simulation else "shioaji_live"
        )
        self._api: Any = None
        self._us_account: Any = None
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
        self._snap_cache: dict[str, tuple[float, Quote]] = {}
        self._spike_candidates: dict[str, tuple[float, float, float, int]] = {}
        self._snap_ttl_sec: float = 15.0
        self._subscribed_snap_ttl_sec: float = 60.0
        self._offhours_subscribed_snap_ttl_sec: float = 180.0
        self._order_callback: Optional[Callable[[BrokerOrderUpdate], None]] = None
        self._sync_trigger: Optional[Callable[[], None]] = None
        self._sync_timer_lock = threading.Lock()
        self._sync_pending: bool = False
        # Streaming subscriptions & API traffic optimization (0 quota bytes for subscribed ticks!)
        self._sub_lock = threading.RLock()
        self._subscription_limit: int = 150
        self._subscribed_symbols: dict[str, Any] = {}
        self._desired_symbols: list[str] = []
        self._halted_symbols: set[str] = set()
        self._tradable_stamp: dict[str, float] = {}
        self._resume_after_ts: dict[str, float] = {}
        self._resume_print_ts: dict[str, float] = {}
        self._market_resume_after = 0.0
        self._market_halt_stamp = 0.0
        self._market_wide_halted: bool = False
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
        self.market = "US"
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
                "尚未安裝 shioaji 套件。請於後端虛擬環境執行："
                "pip install \"shioaji==1.8.0\"，並確認已於永豐 API 專區簽署美股複委託約定書。"
            )
            return self.get_status()

        if not self.settings.shioaji_api_key or not self.settings.shioaji_secret_key:
            self._connected = False
            self._last_error = "尚未填入永豐 API Key / Secret Key，請先至設定頁完成設定。"
            return self.get_status()

        # Live mode MUST have CA certificate configured before connecting!
        if not self.settings.shioaji_simulation and (
            not self.settings.shioaji_ca_path or not self.settings.shioaji_ca_password
        ):
            self._connected = False
            self._last_error = "永豐美股實盤必須設定 CA 憑證路徑 (.pfx) 與密碼，否則禁止連線下單。"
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

            # Activate CA certificate when configured (required for live order placement)
            if self.settings.shioaji_ca_path and self.settings.shioaji_ca_password:
                ca_res = api.activate_ca(
                    ca_path=self.settings.shioaji_ca_path,
                    ca_passwd=self.settings.shioaji_ca_password,
                    person_id=self.settings.shioaji_person_id or None,
                )
                # P2-7: Check activate_ca return value (False means CA activation failed!)
                if ca_res is False:
                    self._safe_logout(api)
                    self._api = None
                    self._us_account = None
                    self._connected = False
                    self._last_error = "永豐 CA 憑證啟用失敗（activate_ca 回傳 False），請確認 .pfx 路徑、密碼與身分證字號"
                    return self.get_status()

            # Locate H account (International / Sub-brokerage US account, AccountType.H)
            us_acc = getattr(api, "us_account", None)
            if us_acc is None:
                for acc in accounts or []:
                    cls_name = type(acc).__name__.upper()
                    raw_type = getattr(acc, "account_type", "")
                    acc_val = str(getattr(raw_type, "value", raw_type) or "").upper()
                    if "INTL" in cls_name or acc_val == "H" or str(raw_type).upper().endswith(".H"):
                        us_acc = acc
                        break

            if us_acc is None:
                has_tw_stock = any(
                    str(getattr(getattr(a, "account_type", ""), "value", getattr(a, "account_type", "")) or "").upper()
                    == "S"
                    or "STOCK" in type(a).__name__.upper()
                    for a in (accounts or [])
                )
                self._safe_logout(api)
                self._api = None
                self._us_account = None
                self._connected = False
                self._account_id = "未偵測到 H 複委託帳戶"
                self._last_error = (
                    "已登入永豐 API（偵測到台股 S 帳戶），但此組 API Key 未回傳美股複委託 H 帳戶。"
                    "請至永豐金證券 API 管理後台確認已勾選「複委託」權限並完成複委託 API 簽署（加開後可能需重新產生 API Key）。"
                    if has_tw_stock
                    else "已登入永豐 API，但未偵測到美股複委託 H 帳戶，請確認已完成複委託開戶與 API 約定書簽署。"
                )
                return self.get_status()

            error = account_error(self, us_acc, "H")
            if error:
                self._safe_logout(api)
                self._api = None
                self._us_account = None
                self._connected = False
                self._last_error = error
                return self.get_status()
            self._pinned_account_identity = account_identity(us_acc)

            self._api = api
            self._us_account = us_acc
            self._session_gen += 1
            session_gen = self._session_gen
            now_mono = time.monotonic()
            self._connected = True
            self._degraded = False
            self._consecutive_sync_errors = 0
            self._consecutive_quote_errors = 0
            self._quote_error_symbols.clear()
            self._connected_at_mono = now_mono
            # R1-P1-6 & R2-P2-1: Keep BOTH _reconnect_attempts AND _next_reconnect_mono intact until 120s of stable health!
            self._last_broker_ok_mono = now_mono
            self._last_health_probe_mono = now_mono
            self._active_trades.clear()
            self._cached_trade_updates.clear()
            self._dated_trade_updates.clear()
            self._trades_dirty = True
            self._order_callback_registered = False
            self._maintenance_block_until_mono = 0.0
            self._ca_expired_flag = False
            self._refresh_ca_expiry(api, us_acc, force=True)
            with self._sub_lock:
                self._subscribed_symbols.clear()
            try:
                api.set_order_callback(
                    lambda stat, msg, _g=session_gen: self._on_shioaji_callback(stat, msg, expected_gen=_g)
                )
                self._order_callback_registered = True
            except Exception:
                logger.warning("Shioaji set_order_callback registration failed; falling back to polling")
            # Real-time US tick & halt streaming (0 daily byte quota!)
            try:
                if hasattr(api, "set_on_tick_stk_us_v1_callback"):
                    api.set_on_tick_stk_us_v1_callback(
                        lambda tick, _g=session_gen: self._on_us_tick(tick, expected_gen=_g)
                    )
            except Exception:
                logger.warning("Shioaji set_on_tick_stk_us_v1_callback registration failed; using snapshots")
            try:
                if hasattr(api, "set_on_halt_stk_us_v1_callback"):
                    api.set_on_halt_stk_us_v1_callback(
                        lambda halt, _g=session_gen: self._on_us_halt(halt, expected_gen=_g)
                    )
                if hasattr(api, "subscribe_halt_stk_us"):
                    api.subscribe_halt_stk_us()
            except Exception:
                logger.debug("Shioaji US halt feed subscription unavailable")
            # Shioaji v1.8.0 exposes `set_event_callback` and `set_session_down_callback` directly on `api`
            try:
                ev_target = api if hasattr(api, "set_event_callback") else getattr(api, "quote", None)
                if ev_target is not None and hasattr(ev_target, "set_event_callback"):
                    ev_target.set_event_callback(
                        lambda rc, ec, info, ev, _g=session_gen: self._on_shioaji_event(
                            rc, ec, info, ev, expected_gen=_g
                        )
                    )
            except Exception:
                logger.warning("Shioaji set_event_callback registration failed; relying on periodic probes")
            try:
                if hasattr(api, "set_session_down_callback"):
                    api.set_session_down_callback(
                        lambda _g=session_gen: self._on_shioaji_session_down(expected_gen=_g)
                    )
            except Exception:
                logger.warning("Shioaji set_session_down_callback registration failed; relying on event callback")
            self._account_id = f"H-{getattr(us_acc, 'account_id', 'CONNECTED')}"
            self._last_error = ""
            # Restore desired streaming subscriptions & warm cached API quota asynchronously
            if self._desired_symbols:
                try:
                    self.sync_subscriptions(list(self._desired_symbols))
                except Exception:
                    logger.debug("Deferred US re-subscription on connect")
            self._usage_fetched_mono = 0.0
            try:
                self.get_api_usage(force=False)
            except Exception:
                pass
        except Exception as exc:
            if logged_in and api is not None:
                self._safe_logout(api)
            self._api = None
            self._us_account = None
            self._connected = False
            self._last_error = f"永豐 Shioaji 連線失敗：{exc}"
        return self.get_status()

    @staticmethod
    def _safe_logout(api: Any) -> None:
        try:
            api.logout()
        except Exception:
            pass

    def disconnect(self) -> None:
        # R1-P2-6: Bump generation BEFORE logout so stale disconnect/order callbacks from old session are ignored!
        self._session_gen += 1
        api = self._api
        with self._sub_lock:
            subs_copy = list(self._subscribed_symbols.values())
            self._subscribed_symbols.clear()
        if api is not None:
            sj = self._import_shioaji()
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
            try:
                if hasattr(api, "unsubscribe_halt_stk_us"):
                    api.unsubscribe_halt_stk_us()
            except Exception:
                pass
            self._safe_logout(api)
        self._api = None
        self._us_account = None
        self._connected = False
        self._degraded = False
        self._order_callback_registered = False
        self._trades_dirty = True
        self._connected_at_mono = 0.0
        self._quote_error_symbols.clear()
        self._snap_cache.clear()
        self._spike_candidates.clear()
        self._active_trades.clear()
        self._cached_trade_updates.clear()
        self._dated_trade_updates.clear()

    def _refresh_ca_expiry(self, api: Any = None, account: Any = None, *, force: bool = False) -> None:
        now = time.monotonic()
        if not force and self._ca_checked_mono > 0 and (now - self._ca_checked_mono) < 12 * 3600:
            return
        self._ca_checked_mono = now
        api = api if api is not None else self._api
        if api is None:
            return
        acc = account if account is not None else self._us_account
        pids = [str(self.settings.shioaji_person_id or ""), str(getattr(acc, "person_id", "") or "")]
        try:
            exp = read_ca_expiry(api, pids)
        except Exception:
            exp = None
        if exp is not None:
            self._ca_expire_at = exp

    def _mark_broker_healthy_ok(self) -> None:
        """Record healthy trade-session response; reset reconnect backoff ONLY after 120s of stable session."""
        now = time.monotonic()
        self._consecutive_sync_errors = 0
        self._degraded = False
        self._last_broker_ok_mono = now
        if self._connected_at_mono > 0 and (now - self._connected_at_mono) >= 120.0:
            self._reconnect_attempts = 0
            self._next_reconnect_mono = 0.0

    def _session_account_ok(self):
        return session_account_ok(self, getattr(self, "_us_account", None), "H", "us_account")

    def order_account_identity(self):
        if not self._session_account_ok():
            return None
        return account_identity(self._us_account)

    def is_healthy(self) -> bool:
        return bool(self._session_account_ok() and not self._degraded and self._api is not None and self._us_account is not None)

    def supports_live_balance_check(self) -> bool:
        """Real SinoPac Live H-account supports authoritative USD buying-power verification."""
        return not bool(self.settings.shioaji_simulation)

    def check_session_health(self) -> bool:
        """Proactive session liveness check when idle (0 open orders) so overnight drops self-heal automatically.
        Uses streaming tick activity to avoid unnecessary `update_status()` probes!
        """
        if not self._session_account_ok() or self._api is None:
            return False
        if self._degraded:
            return False
        now = time.monotonic()
        # Price-frozen window with no tracked live orders -> stretch `usage()` polling to 30 min. The tiny
        # `update_status()` liveness probe keeps its 5-min cadence so silent overnight drops still self-heal.
        quiet_idle = self._is_quiet_idle()
        usage_ttl = max(self._usage_ttl_sec, self._quiet_usage_ttl_sec) if quiet_idle else self._usage_ttl_sec
        # Periodically refresh cached API usage quota (at most once per 5 min; 30 min when market is closed)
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
        """Reconnect with bounded exponential backoff (30s..300s) when disconnected or degraded (never overflows)."""
        if self._connected and not self._session_account_ok():
            return False
        if self.is_healthy():
            return True
        now = time.monotonic()
        if now < self._next_reconnect_mono:
            return False
        self._reconnect_attempts += 1
        # Cap exponent so multi-day outages NEVER raise OverflowError in float conversion!
        exp = min(max(self._reconnect_attempts - 1, 0), 10)
        backoff = min(30.0 * (2 ** exp), 300.0)
        in_maint = is_sinopac_maintenance_window()
        if in_maint:
            backoff = 300.0  # P0-4: 06:00-08:00 TW daily maintenance -> quiet fixed backoff
        self._next_reconnect_mono = now + backoff
        (logger.debug if in_maint else logger.info)(
            "Attempting Shioaji reconnect #%d (next retry in %.0fs if failed)",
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
            "永豐 Shioaji 美股模擬 (H帳戶)"
            if self.settings.shioaji_simulation
            else "永豐 Shioaji 美股實盤 (H帳戶)"
        )
        if self._degraded:
            msg = f"連線降級（連續同步異常 {self._consecutive_sync_errors} 次，已暫停新單）：{self._last_error}"
        elif self._last_error:
            msg = self._last_error
        elif self._connected:
            msg = f"已連線至 {self._account_id}" + (
                "（⚠️ 快照暫退回 Yahoo 報價）" if self._quote_fallback_active else ""
            )
        else:
            msg = "等待連線"
        usage = self._usage_cache or {}
        with self._sub_lock:
            sub_cnt = len(self._subscribed_symbols)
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
            market="US",
            currency="USD",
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
            logger.debug("Shioaji US api.usage() unavailable: %s", exc)
            self._usage_fetched_mono = now - max(self._usage_ttl_sec - 60.0, 0.0)
        return self._usage_cache

    def _effective_snap_ttl(self, sym: str) -> float:
        """Subscribed symbols rely on passive 0-quota streaming ticks and only fallback-poll rarely."""
        cached = self._snap_cache.get(sym)
        if cached is not None and not fresh_us_source(cached[1]):
            return 0.0
        if self._snap_ttl_sec < 5.0:
            return self._snap_ttl_sec
        # Price-frozen window (weekend / NYSE holiday): hold the confirmed close until the next session
        if self._quiet_hold_valid(cached):
            self.quiet_hold_hits += 1
            return float(QUIET_HOLD_TTL_SEC)
        with self._sub_lock:
            is_sub = sym in self._subscribed_symbols
        if not is_sub:
            return self._snap_ttl_sec
        if cached is not None and cached[1].is_stale:
            return max(self._snap_ttl_sec, self._offhours_subscribed_snap_ttl_sec)
        return max(self._snap_ttl_sec, self._subscribed_snap_ttl_sec)

    def _on_us_halt(self, halt: Any, expected_gen: Optional[int] = None) -> None:
        try:
            if expected_gen is not None and expected_gen != self._session_gen:
                return
            scope = str(getattr(getattr(halt, "scope", None), "value", getattr(halt, "scope", "")) or "").lower()
            if getattr(halt, "is_halted", None) is None:
                return
            is_halted = bool(halt.is_halted)
            code = str(getattr(halt, "code", "") or "").upper().strip()
            source = (getattr(halt, "exchange_datetime", None) or getattr(halt, "datetime", None)
                      or getattr(halt, "ts", None))
            stamp = self._us_source_time(source, fresh=False)
            if source is not None and stamp is None and not is_halted:
                return
            stamp = stamp or round(time.time(), 6)
            with self._sub_lock:
                if "market" in scope:
                    if stamp < self._market_halt_stamp or (
                            not is_halted and source is not None and stamp == self._market_halt_stamp):
                        return
                    self._market_halt_stamp = stamp
                    self._market_wide_halted = is_halted
                    if not is_halted:
                        self._market_resume_after = max(self._market_resume_after, stamp)
                elif code:
                    prior = self._tradable_stamp.get(code, 0)
                    if stamp < prior or (not is_halted and source is not None and stamp == prior):
                        return
                    self._tradable_stamp[code] = stamp
                    if is_halted:
                        self._halted_symbols.add(code)
                    else:
                        self._halted_symbols.discard(code)
                affected = list(self._snap_cache) if "market" in scope else [code]
                if "market" in scope:
                    self._spike_candidates.clear()
                else:
                    self._spike_candidates.pop(code, None)
                for symbol in affected:
                    if not is_halted:
                        self._resume_after_ts[symbol] = max(stamp, self._resume_after_ts.get(symbol, 0))
                    cached = self._snap_cache.get(symbol)
                    if cached is None:
                        continue
                    ts_c, q_c = cached
                    halted = self._market_wide_halted or symbol in self._halted_symbols
                    flags = {"is_halted": halted}
                    if halted:
                        flags["rth_session_ready"] = False
                    if not is_halted and not halted:
                        # A resume is not itself a validated post-halt trade.
                        flags.update(is_stale=True, rth_session_ready=False)
                    self._snap_cache[symbol] = (ts_c, q_c.model_copy(update=flags))
        except Exception:
            logger.debug("Error handling Shioaji US halt event", exc_info=True)

    @staticmethod
    def _regular_us_session(session, stamp):
        if session:
            return session.rsplit(".", 1)[-1] == "regular"
        ny = datetime.fromtimestamp(stamp, ET_TZ)
        return 570 <= ny.hour * 60 + ny.minute < 960

    def _observe_tradable(self, code, raw, source):
        """Price validity and suspension are independent. Missing status cannot resume trading."""
        try:
            status = Decimal(str(getattr(raw, "value", raw)))
            if not status.is_finite():
                status = None
        except InvalidOperation:
            status = None
        stamp = self._us_source_time(source, fresh=False)
        with self._sub_lock:
            halted = status in (2, 3)
            prior = max(self._tradable_stamp.get(code, 0), self._market_resume_after)
            if halted and (stamp is None or stamp >= prior):
                self._tradable_stamp[code] = max(prior, stamp or time.time())
                self._halted_symbols.add(code)
                self._spike_candidates.pop(code, None)
                if code in self._snap_cache:
                    received, old = self._snap_cache[code]
                    self._snap_cache[code] = (received, overlay_halt(old, True))
            elif status in (0, 1) and stamp and stamp > prior:
                self._tradable_stamp[code] = stamp
                if code in self._halted_symbols:
                    # The first tradable price can itself re-open the symbol. A
                    # standalone exchange event still requires a later trade.
                    if status == 1:
                        self._resume_print_ts[code] = stamp
                        self._resume_after_ts[code] = max(stamp - 1, self._resume_after_ts.get(code, 0))
                    else:
                        self._resume_after_ts[code] = max(stamp, self._resume_after_ts.get(code, 0))
                self._halted_symbols.discard(code)
            return halted or self._market_wide_halted or code in self._halted_symbols

    def _before_us_resume(self, code, stamp):
        floor = max(self._market_resume_after, self._resume_after_ts.get(code, 0))
        # Source times are fractional seconds. Block delayed prints within
        # the last second too, while accepting the exact resume print.
        return floor > 0 and (stamp is None or stamp <= floor or stamp < self._resume_print_ts.get(code, 0))

    def _store_us_quote(self, code, received, quote):
        # A halt may arrive between parsing a snapshot and publishing it.
        with self._sub_lock:
            prior = self._snap_cache.get(code)
            stamp = quote_market_epoch(quote)
            if self._before_us_resume(code, stamp):
                return self._with_halt(code, prior[1]) if prior else None
            if prior:
                old = prior[1]
                then = quote_market_epoch(old)
                if (then and old.price > 0 and not old.is_override
                        and old.source == "shioaji_us" and (stamp is None or then > stamp)):
                    return overlay_halt(old, self._market_wide_halted or code in self._halted_symbols)
            if self._market_wide_halted or code in self._halted_symbols:
                quote = overlay_halt(quote, True)
            self._snap_cache[code] = (received, quote)
            return quote

    def _on_us_tick(self, tick: Any, expected_gen: Optional[int] = None) -> None:
        """Process real-time pushed `UsTick` into `_snap_cache` (ZERO daily quota bytes!)."""
        try:
            if expected_gen is not None and expected_gen != self._session_gen:
                return
            code = str(getattr(tick, "code", "") or "").upper().strip()
            if not code:
                return
            now_mono = time.monotonic()

            def _to_f(val: Any) -> float:
                if val is None or val == "":
                    return 0.0
                try:
                    f = float(val)
                    return f if math.isfinite(f) else 0.0
                except Exception:
                    return 0.0

            ts_dt = (getattr(tick, "exchange_datetime", None) or getattr(tick, "datetime", None)
                     or getattr(tick, "ts", None))
            is_halted = self._observe_tradable(code, getattr(tick, "tradable_status", None), ts_dt)
            stamp = self._us_source_time(ts_dt)
            if stamp is None or self._before_us_resume(code, stamp) or getattr(tick, "stale", False):
                return
            close_f = _to_f(getattr(tick, "close", None))
            price_f = _to_f(getattr(tick, "price", None))
            if getattr(tick, "updates_last", True) in (False, 0):
                return
            prev_cached = self._snap_cache.get(code)
            prev_q = prev_cached[1] if prev_cached is not None else None
            eff_price = close_f if close_f > 0 else price_f
            if eff_price <= 0:
                return

            raw_sess = getattr(tick, "session", None)
            sess_val = str(getattr(raw_sess, "value", raw_sess) or "").strip().lower()
            ext_sess: Optional[Literal["pre", "post"]] = None
            if "pre" in sess_val:
                ext_sess = "pre"
            elif any(k in sess_val for k in ("after", "post", "overnight")):
                ext_sess = "post"
            sess_is_extended = bool(ext_sess is not None or getattr(raw_sess, "is_extended_hours", False))

            ext_price: Optional[float] = None
            ext_chg: Optional[float] = None
            if ext_sess is not None:
                ext_cand = _to_f(getattr(tick, "ext_close", None)) or price_f
                if ext_cand > 0:
                    ext_price = round(ext_cand, 2)
                    ext_chg = (
                        round(((ext_price - eff_price) / eff_price) * 100.0, 2)
                        if eff_price > 0
                        else 0.0
                    )
            if ext_price is None:
                ext_sess = None

            open_f = _to_f(getattr(tick, "open", None))
            rth_session_ready = open_f > 0 and not sess_is_extended and self._regular_us_session(sess_val, stamp)
            ts_iso = datetime.fromtimestamp(stamp, tz=timezone.utc).isoformat()

            # Zero-network 52W enrichment from RAM cache
            base = self.market_data.get_cached_raw_quote_no_override(code)
            base_is_live = bool(base.high_52w_is_live and base.source != "snapshot")
            reference = _to_f(getattr(tick, "reference", None)) or (base.prev_close if base_is_live else 0)
            if is_halted:
                rth_session_ready = False
            elif not self._confirm_us_price(code, eff_price, stamp, reference, regular=rth_session_ready):
                return
            if base_is_live:
                high_52w = max(base.high_52w, eff_price)
                low_52w = min(base.low_52w, eff_price) if base.low_52w > 0 else eff_price
            elif prev_q is not None and prev_q.high_52w_is_live:
                high_52w = max(prev_q.high_52w, eff_price)
                low_52w = min(prev_q.low_52w, eff_price) if prev_q.low_52w > 0 else eff_price
                base_is_live = True
            else:
                high_52w = eff_price
                low_52w = eff_price

            prev_close = reference if reference > 0 else (
                prev_q.prev_close if prev_q is not None and prev_q.prev_close > 0 else round(eff_price, 2)
            )
            pct_chg_raw = getattr(tick, "pct_chg", None)
            if pct_chg_raw is not None and pct_chg_raw != "":
                chg_pct = round(_to_f(pct_chg_raw), 2)
            elif prev_close > 0:
                chg_pct = round(((eff_price - prev_close) / prev_close) * 100.0, 2)
            else:
                chg_pct = 0.0
            dd = round(((eff_price - high_52w) / high_52w) * 100.0, 2) if high_52w > 0 else 0.0
            is_stale = bool(getattr(tick, "stale", False))

            q = Quote(
                symbol=code,
                price=round(eff_price, 2),
                prev_close=round(prev_close, 2),
                change_pct=chg_pct,
                high_52w=round(high_52w, 2),
                low_52w=round(low_52w, 2),
                drawdown_pct=dd,
                timestamp=ts_iso,
                source="shioaji_us",
                is_override=False,
                is_stale=is_stale,
                high_52w_is_live=base_is_live,
                extended_price=ext_price,
                extended_change_pct=ext_chg,
                extended_session=ext_sess,
                extended_hours_supported=bool(ext_price and ext_price > 0 and ext_sess is not None),
                rth_session_ready=rth_session_ready,
                is_halted=is_halted,
            )
            self._store_us_quote(code, now_mono, q)
            self._last_stream_mono = now_mono
            self._last_broker_ok_mono = now_mono
            self._stream_tick_count += 1
            self._quote_fallback_active = False
            self._consecutive_quote_errors = 0
            self._quote_error_symbols.discard(code)
        except Exception:
            logger.debug("Error parsing Shioaji US tick", exc_info=True)

    def sync_subscriptions(
        self,
        symbols: list[str],
        *,
        priority_symbols: Optional[list[str]] = None,
        odd_lot_symbols: Optional[list[str]] = None,
    ) -> int:
        """Maintain passive real-time US tick subscriptions (capped at 150 contracts, seed-once via snapshot)."""
        ordered: list[str] = []
        seen: set[str] = set()
        for raw in list(priority_symbols or []) + list(symbols or []):
            s = str(raw or "").upper().strip()
            if s and s not in seen:
                seen.add(s)
                ordered.append(s)
            if len(ordered) >= self._subscription_limit:
                break

        with self._sub_lock:
            self._desired_symbols = list(ordered)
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
                    c = self._get_us_contract(s)
                    if qv is not None:
                        self._api.subscribe(c, quote_type=qt, version=qv)
                    else:
                        self._api.subscribe(c, quote_type=qt)
                    self._subscribed_symbols[s] = c
                    if s not in self._snap_cache:
                        newly_added_unseeded.append((s, c))
                except Exception as exc:
                    logger.debug("Shioaji US subscribe skipped for %s: %s", s, exc)

            sub_count = len(self._subscribed_symbols)

        # Seed-once outside _sub_lock: ONE batched snapshots() call for newly subscribed contracts only!
        if newly_added_unseeded and self.is_healthy() and self._api is not None:
            now = time.monotonic()
            contracts = [c for _, c in newly_added_unseeded]
            wanted = {s for s, _ in newly_added_unseeded}
            try:
                self._record_snapshot_call(len(contracts))
                snaps = self._api.snapshots(contracts) or []
                for snap in snaps:
                    code = str(getattr(snap, "code", "") or "").upper().strip()
                    if not code or code not in wanted:
                        continue
                    q = self._parse_snapshot_quote(code, snap)
                    if q is not None:
                        self._store_us_quote(code, now, q)
                        self._quote_fallback_active = False
                        self._consecutive_quote_errors = 0
                        self._quote_error_symbols.discard(code)
                        self._last_broker_ok_mono = now
            except Exception as exc:
                logger.debug("Shioaji US initial snapshot seed failed (%d syms): %s", len(contracts), exc)
        return sub_count

    def _get_us_contract(self, symbol: str) -> Any:
        if self._api is None:
            raise RuntimeError("Shioaji 尚未連線")
        contracts = getattr(self._api, "contracts", None)
        if contracts is None:
            raise RuntimeError(
                f"無法取得美股合約 {symbol.upper()}（需 shioaji==1.8.0 並支援 contracts.get(symbol, region='US')）。"
            )
        c = contracts.get(symbol.upper(), region="US")
        if c is None or str(getattr(c, "code", "") or "").strip().upper() != symbol.upper():
            raise RuntimeError(f"找不到美股合約 {symbol.upper()}（region='US'）。")
        return c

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

    @staticmethod
    def _us_source_time(raw, *, fresh=True):
        try:
            if isinstance(raw, datetime):
                stamp = (raw if raw.tzinfo else raw.replace(tzinfo=timezone.utc)).timestamp()
            else:
                stamp = float(raw)
                if stamp >= 1e18:
                    stamp /= 1e9
                elif stamp >= 1e15:
                    stamp /= 1e6
                elif stamp >= 1e12:
                    stamp /= 1e3
            # Compare at the same precision as the cached ISO datetime.
            now = time.time()
            return round(stamp, 6) if 0 < stamp <= now + 60 and (not fresh or now - stamp <= 60) else None
        except (TypeError, ValueError, OverflowError, OSError):
            return None

    def _confirm_us_price(self, code, price, stamp, reference, *, regular=True):
        """Use two distinct exchange observations for an unanchored or >8% move."""
        now = time.monotonic()
        with self._sub_lock:
            if self._before_us_resume(code, stamp):
                return False
            cached = self._snap_cache.get(code)
            anchor = reference
            if cached:
                prior = cached[1]
                prior_ts = quote_market_epoch(prior)
                if prior_ts and (stamp < prior_ts or (stamp == prior_ts and round(price, 2) != prior.price)):
                    return False
                if (prior_ts and prior.rth_session_ready and not prior.extended_session
                        and not prior.is_stale and not prior.is_halted and not prior.is_override
                        and prior.source == "shioaji_us" and fresh_us_source(prior)
                        and 0 <= stamp - prior_ts <= 60
                        and datetime.fromtimestamp(prior_ts, ET_TZ).date() == datetime.fromtimestamp(stamp, ET_TZ).date()):
                    anchor = prior.price
            pending = self._spike_candidates.get(code) if regular else None
            if pending and stamp <= pending[1]:
                return False
            anchored = math.isfinite(anchor) and anchor > 0
            side = (1 if price > anchor else -1) if anchored else 0
            if ((anchored and abs(price - anchor) <= anchor * .08)
                    or (pending and 0 <= now - pending[0] <= 15 and abs(price - pending[2]) <= pending[2] * .05
                        and (not side or not pending[3] or side == pending[3]))):
                if regular:
                    self._spike_candidates.pop(code, None)
                return True
            if regular:
                self._spike_candidates[code] = (now, stamp, price, side)
            return False

    def _parse_snapshot_quote(self, symbol: str, snap: Any) -> Optional[Quote]:
        symbol = symbol.strip().upper()
        if str(getattr(snap, "code", "") or "").strip().upper() != symbol:
            return None
        is_halted = self._observe_tradable(symbol, getattr(snap, "tradable_status", None), getattr(snap, "ts", None))
        close_p = float(self._parse_decimal(getattr(snap, "close", 0) or getattr(snap, "last_price", 0)))
        stamp = self._us_source_time(getattr(snap, "ts", None))
        if (not math.isfinite(close_p) or close_p <= 0 or stamp is None
                or self._before_us_resume(symbol, stamp) or getattr(snap, "stale", False)):
            return None
        ts_iso = datetime.fromtimestamp(stamp, tz=timezone.utc).isoformat()

        # R1-P2-5 & R2-P1-1: Use non-blocking cached 52W reference on the live hot path, flag accurately whether
        # 52W data is real (NEVER pass static placeholder $120 off as live!), and warm Yahoo cache asynchronously!
        base = self.market_data.get_cached_raw_quote_no_override(symbol)
        base_is_live = bool(base.high_52w_is_live and base.source != "snapshot")
        if base_is_live:
            high_52w = max(base.high_52w, close_p)
            low_52w = min(base.low_52w, close_p) if base.low_52w > 0 else close_p
        else:
            high_52w = close_p
            low_52w = close_p
            self.market_data.schedule_background_refresh(symbol)
        dd = round(((close_p - high_52w) / high_52w) * 100.0, 2) if high_52w > 0 else 0.0
        chg = round(float(getattr(snap, "change_rate", base.change_pct) or 0), 2)
        ref_p = float(getattr(snap, "reference", 0) or 0)
        if not math.isfinite(ref_p) or ref_p <= 0:
            ref_p = base.prev_close if base_is_live else 0
        prev_close = round(ref_p, 2) if ref_p > 0 else (base.prev_close if base_is_live else round(close_p, 2))

        # Calibrated to Shioaji v1.8.0 `UsSnapshot`:
        # 1) Populate `extended_*` ONLY when `snap.session` is explicitly PreMarket / AfterHours / Overnight
        #    (NEVER leak a leftover pre-market `ext_close` into Regular-session order pricing!).
        # 2) Mark `rth_session_ready=False` when `open <= 0` or `snap.session` is non-Regular (pre-open
        #    snapshots report `open=0` and `close=prev_close`; keep usable for valuation, block RTH open execution!).
        # 3) Mark `is_halted=True` when `tradable_status` is 2 (halted) or 3 (suspended); keep 0/1 permissive.
        raw_sess = getattr(snap, "session", None)
        sess_val = str(getattr(raw_sess, "value", raw_sess) or "").strip().lower()
        ext_sess: Optional[Literal["pre", "post"]] = None
        if "pre" in sess_val:
            ext_sess = "pre"
        elif any(k in sess_val for k in ("after", "post", "overnight")):
            ext_sess = "post"
        sess_is_extended = bool(ext_sess is not None or getattr(raw_sess, "is_extended_hours", False))

        ext_price: Optional[float] = None
        ext_chg: Optional[float] = None
        if ext_sess is not None:
            raw_ext = getattr(snap, "ext_close", None)
            if raw_ext is not None:
                try:
                    ef = float(raw_ext)
                    if math.isfinite(ef) and ef > 0:
                        ext_price = round(ef, 2)
                        ext_chg = (
                            round(((ext_price - close_p) / close_p) * 100.0, 2)
                            if close_p > 0
                            else 0.0
                        )
                except Exception:
                    ext_price = None
                    ext_chg = None
        if ext_price is None:
            ext_sess = None

        open_price = self._parse_decimal(getattr(snap, "open", None))
        regular = self._regular_us_session(sess_val, stamp)
        rth_session_ready = open_price > 0 and regular and not sess_is_extended

        if is_halted:
            rth_session_ready = False
        elif not self._confirm_us_price(symbol, close_p, stamp, ref_p, regular=rth_session_ready):
            return None

        return Quote(
            symbol=symbol.upper(),
            price=round(close_p, 2),
            prev_close=prev_close,
            change_pct=chg,
            high_52w=round(high_52w, 2),
            low_52w=round(low_52w, 2),
            drawdown_pct=dd,
            timestamp=ts_iso,
            source="shioaji_us",
            is_override=False,
            is_stale=False,
            high_52w_is_live=base_is_live,
            extended_price=ext_price,
            extended_change_pct=ext_chg,
            extended_session=ext_sess,
            extended_hours_supported=bool(ext_price and ext_price > 0 and ext_sess is not None),
            rth_session_ready=rth_session_ready,
            is_halted=is_halted,
        )

    def prefetch_quotes(self, symbols: list[str]) -> None:
        """Batch-fetch Shioaji snapshots once per cycle to avoid per-symbol rate limits."""
        if not self.is_healthy() or not symbols:
            return
        now = time.monotonic()
        need: list[str] = []
        for s in symbols:
            sym = s.upper().strip()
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
                    contracts.append(self._get_us_contract(sym))
                    sym_order.append(sym)
                except Exception:
                    continue
            if not contracts:
                return
            self._record_snapshot_call(len(contracts))
            snaps = self._api.snapshots(contracts) or []
            wanted_syms = set(sym_order)
            # P1-4: Match snapshots by snap.code instead of positional zip() so missing symbols NEVER shift prices!
            for snap in snaps:
                code = str(getattr(snap, "code", "") or "").upper().strip()
                if not code or code not in wanted_syms:
                    continue
                q = self._parse_snapshot_quote(code, snap)
                if q is not None:
                    self._store_us_quote(code, now, q)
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
                "Shioaji batch snapshots failed (#%d, syms=%d, %s); falling back to Yahoo",
                self._consecutive_quote_errors,
                len(self._quote_error_symbols),
                exc,
            )
            # R1-P1-6 & P2-6: Verify real trade session health via probe instead of letting quote faults blindly halt trading!
            if len(self._quote_error_symbols) >= 2:
                self._quote_error_symbols.clear()
                self._refresh_broker_trades()

    def _with_halt(self, sym, quote):
        with self._sub_lock:
            if quote and self._before_us_resume(sym, quote_market_epoch(quote)):
                quote = quote.model_copy(update={"is_stale": True, "rth_session_ready": False})
            return overlay_halt(quote, self._market_wide_halted or sym in self._halted_symbols)

    def _fallback_quote(self, sym):
        return self._with_halt(sym, self.market_data.get_raw_quote_no_override(sym))

    def get_cached_quote_with_age(self, symbol: str) -> tuple[Optional[Quote], Optional[float]]:
        """P2-2 / R2 P2-3: Unified zero-network, override-immune cached real quote selector used
        identically by live dashboard valuation, non-live dashboards, and `/api/accounts`!
        - Judges staleness by BOTH cache age AND market quote timestamp (`q.timestamp`) for Shioaji and Yahoo alike.
        - Prefers a non-stale real quote over a stale one (e.g. fresh RTH Yahoo beats 3-day-old Shioaji snap).
        - When both have equal staleness (e.g. BOTH off-hours closing quotes >15m past close, or both fresh RTH):
          picks the quote with a meaningfully newer market timestamp (>60s), else prefers a recently fetched
          Shioaji snapshot (`snap_age <= 900s`) so ALL tabs agree 100% on both price and `valuation_stale`!
        """
        sym = symbol.upper().strip()
        snap_q: Optional[Quote] = None
        snap_age: Optional[float] = None
        cached = self._snap_cache.get(sym)
        if cached is not None and cached[1].price > 0 and not cached[1].is_override:
            snap_age = max(time.monotonic() - float(cached[0]), 0.0)
            snap_q = cached[1]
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
            # Equal staleness & same market session/close: prefer broker's recently fetched snapshot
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
        """Zero-network, override-immune cached real quote lookup for fast portfolio valuation."""
        return self.get_cached_quote_with_age(symbol)[0]

    def get_quote(self, symbol: str) -> Quote:
        """Authoritative trading quote: fresh streaming/cached quote first, else ONE single-flight broker snapshot."""
        sym = symbol.upper().strip()
        now = time.monotonic()
        cached = self._snap_cache.get(sym)
        if cached and (now - cached[0]) < self._effective_snap_ttl(sym):
            return cached[1]
        if not (self._connected and self._api is not None):
            return self._fallback_quote(sym)
        # Single-flight: concurrent callers for the same symbol share ONE snapshots() request
        with self._single_flight_lock(sym):
            now = time.monotonic()
            cached = self._snap_cache.get(sym)
            if cached and (now - cached[0]) < self._effective_snap_ttl(sym):
                return cached[1]
            return self._get_quote_snapshot_locked(sym, now)

    def _get_quote_snapshot_locked(self, sym: str, now: float) -> Quote:
        if self._connected and self._api is not None:
            # R1-P1-6: Missing/unsupported contract for ONE symbol (e.g. ZZZZ) MUST NOT count as a broker session error!
            try:
                contract = self._get_us_contract(sym)
                if str(getattr(contract, "code", "") or "").strip().upper() != sym:
                    return self._fallback_quote(sym)
            except Exception as c_exc:
                logger.debug("Shioaji contract lookup missed for %s (%s); using Yahoo quote", sym, c_exc)
                return self._fallback_quote(sym)
            try:
                self._record_snapshot_call(1)
                snaps = self._api.snapshots([contract])
                if snaps:
                    q = self._parse_snapshot_quote(sym, snaps[0])
                    if q is not None:
                        q = self._store_us_quote(sym, now, q)
                        if q is None:
                            return self._fallback_quote(sym)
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
                    "Shioaji snapshot failed for %s (#%d, distinct_syms=%d, %s); falling back to Yahoo",
                    sym,
                    self._consecutive_quote_errors,
                    len(self._quote_error_symbols),
                    exc,
                )
                # R1-P1-6 & P2-6: Only probe trade session after >=2 distinct symbols fail snapshots; keep trade session up if probe passes!
                if len(self._quote_error_symbols) >= 2:
                    self._quote_error_symbols.clear()
                    self._refresh_broker_trades()
        return self._fallback_quote(sym)

    def get_kbars(self, symbol: str, days: int = 120) -> list[KBar]:
        # P1-1: Live/Sim Shioaji NEVER fabricates synthetic random-walk K-bars when real history is unavailable!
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
        # Live/Sim Shioaji NEVER fabricates synthetic random-walk K-bars or applies overrides!
        return self.market_data.get_kbars_with_source(
            symbol,
            days=days,
            allow_synthetic_fallback=False,
            apply_override=False,
            check_et_date=check_et_date,
        )

    def _build_shioaji_order(self, sj: Any, req: BrokerOrderRequest) -> Any:
        action = "Buy" if req.action == "BUY" else "Sell"
        order_price = (
            0.0
            if req.order_type == "MKT"
            else round(req.limit_price, 4 if req.limit_price < 1.0 else 2)
        )
        # Shioaji v1.8.0 canonical order constructor is `StockOrder` (Order() emits DeprecationWarning)
        order_cls = getattr(sj, "StockOrder", None) or sj.Order
        return order_cls(
            action=action,
            price_type=req.order_type,  # "LMT" or "MKT"
            price=order_price,
            quantity=int(req.quantity),
            time_in_force=req.tif,  # "DAY" or "ATC" (canonical since shioaji 1.7.9+)
            account=self._us_account,
        )

    def place_order(self, req: BrokerOrderRequest) -> BrokerOrderResult:
        # Strict pre-flight rejections (order has NOT left our process -> safe to return "rejected")
        if req.quantity <= 0:
            return BrokerOrderResult(
                broker_order_id="",
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message="永豐複委託委託股數須為大於 0 的整數股（>= 1 股）",
            )
        if req.action == "BUY" and req.order_type == "MKT":
            return BrokerOrderResult(
                broker_order_id="",
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message="永豐美股複委託不支援買進市價單（MKT 僅限賣出），請改用限價單 LMT",
            )
        if req.tif == "ATC" and req.order_type == "MKT":
            return BrokerOrderResult(
                broker_order_id="",
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message="永豐美股收盤價委託（ATC）僅支援限價單 LMT，不可搭配市價單",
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

        if not self._session_account_ok() or self._api is None or self._us_account is None:
            return BrokerOrderResult(
                broker_order_id="",
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message=self._last_error or "永豐 Shioaji H 帳戶尚未完成連線，無法送出委託。",
            )
        if self._degraded:
            return BrokerOrderResult(
                broker_order_id="",
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message="永豐 API 同步降級中，已暫停送出新單，待連線與對帳恢復後再試。",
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
        # Build contract & order BEFORE network call (local errors here are definitive rejections)
        try:
            contract = self._get_us_contract(req.symbol)
            order = self._build_shioaji_order(sj, req)
        except Exception as exc:
            return BrokerOrderResult(
                broker_order_id="",
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message=f"永豐委託物件建立失敗（未送出）：{exc}",
            )

        # Network submission: ONLY explicit pre-send / client / auth / validation errors from Shioaji v1.8.0
        # are definitive rejections (`rejected`); ALL ambiguous / network / server / `OrderOutcomeUnknownError`
        # failures remain `unknown` so an order that may have reached SinoPac is NEVER double-submitted!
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
                    notional_usd=round(req.limit_price * req.quantity, 2), fee_usd=0.0,
                    message=f"永豐回報委託結果不明（OrderOutcomeUnknownError，可能已送達，禁止重送，待對帳）：{exc}",
                    error_code=ERROR_CODE_FOR_KIND[kind],
                )
            if definite_reject_types and isinstance(exc, definite_reject_types):
                if auth_error_types and isinstance(exc, auth_error_types):
                    logger.warning(
                        "Shioaji place_order failed with %s for %s %s; scheduling reconnect: %s",
                        type(exc).__name__,
                        req.action,
                        req.symbol,
                        exc,
                    )
                    self._degraded = True
                    self._connected = False
                    self._last_error = f"永豐連線驗證失效（{type(exc).__name__}），已排程自動重連：{exc}"
                else:
                    logger.warning(
                        "Shioaji place_order definite rejection (%s) for %s %s: %s",
                        type(exc).__name__,
                        req.action,
                        req.symbol,
                        exc,
                    )
                return BrokerOrderResult(
                    broker_order_id="",
                    status="rejected",
                    fill_price=None,
                    notional_usd=0.0,
                    fee_usd=0.0,
                    message=f"永豐下單前置／驗證拒單（{type(exc).__name__}，未送進撮合）：{exc}",
                )
            logger.error("Shioaji place_order raised ambiguous error for %s %s: %s", req.action, req.symbol, exc)
            return BrokerOrderResult(
                broker_order_id="",
                status="unknown",
                fill_price=None,
                notional_usd=round(req.limit_price * req.quantity, 2),
                fee_usd=0.0,
                message=f"永豐下單逾時或連線異常（委託可能已送達，已鎖定待對帳）：{exc}",
            )

        order_obj = getattr(trade, "order", None)
        status_obj = getattr(trade, "status", None)
        order_id = str(
            getattr(order_obj, "id", None)
            or getattr(status_obj, "id", None)
            or ""
        ).strip()
        if not order_id:
            # NEVER fabricate synthetic SJ-xxxx IDs (P0-9): route through `unknown` reconciliation!
            logger.error("Shioaji place_order returned empty order_id for %s %s", req.action, req.symbol)
            return BrokerOrderResult(
                broker_order_id="",
                status="unknown",
                fill_price=None,
                notional_usd=round(req.limit_price * req.quantity, 2),
                fee_usd=0.0,
                initial_update=self._parse_trade_to_update(trade, placement=True),
                message="永豐未回傳委託單號，已鎖定該批次並交由 list_trades 對帳確認",
            )

        # P0-1: Inspect immediate trade status BEFORE assuming submitted!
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
                message=f"永豐複委託立即拒單：{parsed_init.message}",
            )

        self._active_trades[order_id] = trade
        self._trades_dirty = True
        notional = round(req.limit_price * req.quantity, 2)
        fee_rate = self.settings.fee_rate_pct / 100.0
        fee = round(notional * fee_rate, 2)
        return BrokerOrderResult(
            broker_order_id=order_id,
            status="submitted",
            initial_update=parsed_init,
            fill_price=None,
            notional_usd=notional,
            fee_usd=fee,
            message=f"已送出永豐複委託 {req.action} {req.quantity} 股 {req.symbol} @ ${req.limit_price:.2f} ({req.order_type}/{req.tif})",
        )

    def set_order_callback(
        self, callback: Optional[Callable[[BrokerOrderUpdate], None]]
    ) -> None:
        self._order_callback = callback

    def set_sync_trigger(self, trigger: Optional[Callable[[], None]]) -> None:
        """Register an off-thread sync trigger called safely whenever Shioaji pushes an order/deal event."""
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
                logger.exception("Async Shioaji order sync failed")
            finally:
                with self._sync_timer_lock:
                    self._sync_pending = False

        threading.Thread(target=_worker, daemon=True, name="shioaji-order-sync").start()

    def _on_shioaji_callback(
        self, stat: Any, msg: Any, expected_gen: Optional[int] = None
    ) -> None:
        try:
            if expected_gen is not None and expected_gen != self._session_gen:
                return
            logger.info("Shioaji order callback received: stat=%s", stat)
            self._trades_dirty = True
            self._last_broker_ok_mono = time.monotonic()
            self._schedule_async_sync()
        except Exception:
            logger.exception("Error handling Shioaji order callback")

    def _on_shioaji_session_down(self, expected_gen: Optional[int] = None) -> None:
        """Shioaji v1.8.0 dedicated `set_session_down_callback` handler with session-generation isolation."""
        if expected_gen is not None and expected_gen != self._session_gen:
            return
        logger.warning("Shioaji session_down callback fired; marking disconnected for automatic self-recovery")
        self._degraded = True
        self._connected = False
        self._last_error = "永豐連線中斷（session_down），已排程自動重連"

    def _on_shioaji_event(
        self,
        resp_code: Any,
        event_code: Any,
        info: Any,
        event: Any,
        expected_gen: Optional[int] = None,
    ) -> None:
        """R1-P2-1 & P2-6 (calibrated to real Shioaji v1.8.0 Solace event codes):
        - resp_code in (0, 200) indicates OK (Shioaji v1.8.0 emits 200 for codes 16 & 18 on login!)
        - 0 = UpNotice, 13 = ReconnectedNotice -> trigger verification sync (NOT down!)
        - 1 = DownError, 2 = ConnectFailedError, 12 = ReconnectingNotice -> mark degraded / reconnect
        - 16 = SubscribeOK, 18 = Session Property modification ok -> informational only
        """
        try:
            if expected_gen is not None and expected_gen != self._session_gen:
                logger.debug("Ignoring stale Shioaji event from old session gen=%s (cur=%s)", expected_gen, self._session_gen)
                return
            ev_int = int(event_code) if event_code is not None and str(event_code).lstrip("-").isdigit() else None
            rc_int = int(resp_code) if resp_code is not None and str(resp_code).lstrip("-").isdigit() else 0
            rc_ok = rc_int in (0, 200)
            txt = f"{info or ''} {event or ''}".lower()

            # Up / Reconnected notices (0 = UpNotice, 13 = ReconnectedNotice)
            # R2-P3-4: Verify session directly via `_refresh_broker_trades()` even when there are 0 open orders!
            if ev_int in (0, 13) and rc_ok:
                if self._degraded and self._connected:
                    logger.info(
                        "Shioaji session up/reconnected event (code=%s); probing session directly & syncing",
                        ev_int,
                    )
                    cur_gen = self._session_gen

                    def _verify_and_sync() -> None:
                        try:
                            if self._session_gen == cur_gen and self._connected:
                                self._refresh_broker_trades()
                            self._schedule_async_sync()
                        except Exception:
                            logger.exception("Shioaji reconnect verification probe failed")

                    threading.Thread(
                        target=_verify_and_sync, daemon=True, name="shioaji-reconnect-verify"
                    ).start()
                return

            # Informational subscribe/property ack codes (16 = SubscribeOK, 18 = Session Property modification ok)
            if ev_int in (16, 18) and rc_ok:
                return

            is_disconnect = (
                ev_int in (1, 2, 12)
                or any(tok in txt for tok in ("disconnect", "downerror", "broken", "kick", "reconnecting"))
                or ((not rc_ok) and any(tok in txt for tok in ("session", "socket", "timeout", "closed")))
            )
            if is_disconnect:
                logger.warning(
                    "Shioaji session event indicates disconnect/degraded (resp=%s, code=%s, info=%s, event=%s); scheduling self-recovery",
                    resp_code,
                    event_code,
                    info,
                    event,
                )
                self._degraded = True
                self._last_error = f"永豐連線中斷事件 (code={event_code}): {str(info or event)[:140]}"
                if ev_int in (1, 2) or "kick" in txt:
                    self._connected = False
        except Exception:
            logger.exception("Error handling Shioaji session event callback")

    @staticmethod
    def _map_status(raw_status: str, filled_qty: Decimal | int, order_qty: Decimal | int) -> str:
        # P0-1: `Inactive` -> "unknown" (NEVER "cancelled")
        return map_shioaji_status(raw_status, filled_qty, order_qty)

    def owns_trade_account(self, identity):
        account = getattr(self, "_us_account", None)
        pinned = getattr(self, "_pinned_account_identity", None)
        return ((pinned is None or identity == pinned)
                and ((pinned is None and not self._require_branch()) or self._session_account_ok())
                and owns_account(account, identity, "H", self._require_branch()))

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
        sym = str(getattr(contract_obj, "code", "") or "").upper().strip()
        # P0-4: Properly unwrap Shioaji Enum (`Action.Buy` -> `.value == 'Buy'`) instead of `str(enum).startswith('B')`!
        raw_action = getattr(order_obj, "action", None)
        if raw_action is None:
            return None
        act_val = str(getattr(raw_action, "value", raw_action) or "").strip().upper()
        if act_val in ("BUY", "B") or act_val.endswith(".BUY"):
            act: Literal["BUY", "SELL"] = "BUY"
        elif act_val in ("SELL", "S") or act_val.endswith(".SELL"):
            act = "SELL"
        else:
            logger.warning("Unrecognized Shioaji trade action %r for order %s; skipping", raw_action, order_id)
            return None

        order_qty_dec = self._parse_decimal(getattr(order_obj, "quantity", 0))
        order_price = getattr(order_obj, "price", 0) or 0

        return parse_execution(
            status_obj, order_id=order_id, symbol=sym, action=act,
            order=order_obj, account=getattr(self, "_us_account", None),
            require_branch=self._require_branch(),
            quantity=order_qty_dec, limit=order_price, multiplier=1, us=True,
        )

    def _refresh_broker_trades(self) -> tuple[bool, list[Any]]:
        if not self._session_account_ok() or self._api is None:
            return False, []
        # P1-3: Clear dirty flag BEFORE calling update_status() so any order callback firing concurrently
        # during the RPC re-sets `_trades_dirty = True` and is NEVER dropped!
        self._trades_dirty = False
        try:
            if self._us_account is not None:
                self._api.update_status(self._us_account)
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
            self._last_error = f"永豐委託同步失敗：{exc}"
            logger.error(
                "Shioaji update_status/list_trades failed (#%d): %s",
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
        # Callback-driven throttling: when order callback is active and no callback/order event occurred,
        # skip redundant `update_status()` polls within `_trade_poll_min_interval_sec` if all orders are already cached!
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
        res = self.sync_open_orders([broker_order_id])
        return res.get(broker_order_id)

    def list_positions(self) -> Optional[list[BrokerPosition]]:
        if not self._session_account_ok() or self._api is None or self._us_account is None:
            return None
        try:
            raw_pos = self._api.list_positions(self._us_account) or []
            positions: list[BrokerPosition] = []
            for p in raw_pos:
                raw_ccy = getattr(p, "currency", None)
                if raw_ccy is not None:
                    ccy_val = str(getattr(raw_ccy, "value", raw_ccy) or "").strip().upper()
                    if ccy_val and ccy_val != "USD":
                        continue
                sym = str(getattr(p, "code", "") or getattr(p, "symbol", "") or "").upper()
                # NEVER round fractional Decimal shares up (`10.7 -> 11`) or drop sub-1-share holdings (`0.5 -> 0`)!
                qty_dec = self._parse_decimal(getattr(p, "quantity", 0))
                whole_qty = int(qty_dec)
                frac_dec = qty_dec - Decimal(whole_qty)
                avg_p = float(getattr(p, "price", 0) or getattr(p, "avg_price", 0) or 0)
                # Real Shioaji v1.8.0 `IntlPosition` exposes `market_price` (while TW `StockPosition` uses `last_price`)
                raw_mkt = getattr(p, "market_price", None)
                last_p = float(raw_mkt if raw_mkt is not None else (getattr(p, "last_price", 0) or 0))
                if sym and (whole_qty != 0 or abs(frac_dec) > Decimal("1e-9")):
                    positions.append(
                        BrokerPosition(
                            symbol=sym,
                            quantity=whole_qty,
                            avg_price=round(avg_p, 4),
                            last_price=round(last_p, 4),
                            fractional_quantity=round(float(frac_dec), 6),
                        )
                    )
            self._mark_broker_healthy_ok()
            return positions
        except Exception as exc:
            self._consecutive_sync_errors += 1
            logger.warning("Shioaji list_positions failed (#%d): %s", self._consecutive_sync_errors, exc)
            if self._consecutive_sync_errors >= 3:
                self._degraded = True
                self._connected = False
                self._last_error = f"永豐庫存查詢連續異常 {self._consecutive_sync_errors} 次，已觸發自動重連：{exc}"
            return None

    def get_account_balance(self) -> Optional[BrokerAccountBalance]:
        """Query SinoPac US H-account USD balance strictly (FAIL-CLOSED: NEVER treat TWD stock balance as USD!).
        P0-1: Balance API failures use an isolated counter and NEVER mark the broker disconnected/degraded
        so SELL / take-profit / trailing-stop exits remain 100% unblocked during balance-endpoint outages!
        P0-2 / P1-1 / P2-6: Settlements failures set `settlement_verified=False` (never fake 0.0), missing
        settlement currency on non-zero rows fails closed (`settlement_verified=False`), and payables vs
        receivables are tracked separately so unsettled sell proceeds NEVER mask unsettled buy payables!
        - In simulation mode, Shioaji returns a zero/placeholder balance, so return None (not authoritative).
        """
        if not self._session_account_ok() or self._api is None or self._us_account is None:
            return None
        if self.settings.shioaji_simulation:
            return None

        try:
            try:
                raw_bal = self._api.account_balance(self._us_account, currency="USD")
            except TypeError:
                raw_bal = self._api.account_balance(self._us_account)
            self._balance_error_count = 0
            self._last_broker_ok_mono = time.monotonic()
        except Exception as exc:
            self._balance_error_count += 1
            logger.warning(
                "Shioaji H-account account_balance unavailable (isolated #%d; broker stays connected for SELL): %s",
                self._balance_error_count,
                exc,
            )
            return None

        if raw_bal is None:
            return None

        def _pick_float(obj: Any, keys: tuple[str, ...]) -> Optional[float]:
            for k in keys:
                val = obj.get(k) if isinstance(obj, dict) else getattr(obj, k, None)
                if val is not None and val != "":
                    try:
                        return float(val)
                    except Exception:
                        continue
            return None

        def _pick_str(obj: Any, keys: tuple[str, ...]) -> str:
            for k in keys:
                val = obj.get(k) if isinstance(obj, dict) else getattr(obj, k, None)
                if val is not None:
                    unwrapped = getattr(val, "value", val)
                    s = str(unwrapped).strip()
                    if s:
                        return s
            return ""

        entry = raw_bal
        if isinstance(raw_bal, list):
            usd_entry = next(
                (x for x in raw_bal if _pick_str(x, ("currency", "ccy")).upper() == "USD"),
                None,
            )
            if usd_entry is None:
                logger.warning("Shioaji account_balance list contained no explicit USD entry; refusing to guess currency")
                return None
            entry = usd_entry

        raw_status = _pick_str(entry, ("status",))
        # P0-2: a present non-`Fetched` status (Unfetch / Fetching / error) is NOT a real balance
        fetch_ok, _ = balance_fetch_ok({"status": raw_status} if isinstance(entry, dict) else entry)
        if not fetch_ok:
            logger.warning("Shioaji account_balance not fetched (status=%s); treating balance as unavailable", raw_status)
            return None

        currency = _pick_str(entry, ("currency", "ccy")).upper()
        if currency != "USD":
            logger.warning(
                "Shioaji account_balance currency=%r is not explicitly 'USD'; refusing to treat balance as USD",
                currency,
            )
            return None

        # Canonical Shioaji v1.8.0 `IntlAccountBalance` fields: `buying_power` (available) & `balance` (total cash)
        avail = _pick_float(
            entry,
            ("buying_power", "available_balance", "acc_balance", "balance"),
        )
        total = _pick_float(
            entry,
            ("balance", "total_balance", "acc_balance"),
        )
        if avail is None and total is None:
            return None
        if avail is None:
            avail = total or 0.0
        if not math.isfinite(avail) or (total is not None and not math.isfinite(total)):
            logger.warning("Shioaji account_balance returned non-finite value avail=%r total=%r", avail, total)
            return None

        raw_errmsg = _pick_str(entry, ("errmsg",))
        if raw_errmsg:
            logger.warning("Shioaji US account_balance returned errmsg=%r; rejecting", raw_errmsg)
            return None
        errmsg = _pick_str(entry, ("message",))

        pending_payable = 0.0
        pending_receivable = 0.0
        settlement_verified = True
        try:
            settlements_raw = self._api.settlements(self._us_account)
            if settlements_raw is None:
                settlement_verified = False
                logger.warning("Shioaji settlements() returned None; marking settlement_verified=False")
            else:
                for s in settlements_raw:
                    # Canonical Shioaji v1.8.0 `IntlSettlement` field: `net_amount` (positive=in, negative=out)
                    amt = _pick_float(s, ("net_amount", "amount", "t1_money"))
                    if amt is None or not math.isfinite(amt):
                        # P1-B: Unreadable/missing/non-finite settlement row MUST fail closed (never silently 0!)
                        logger.warning(
                            "Shioaji settlement row has missing/non-finite amount (%r); marking settlement_verified=False",
                            s,
                        )
                        settlement_verified = False
                        continue
                    if abs(amt) <= 1e-9:
                        continue
                    s_ccy = _pick_str(s, ("currency", "ccy")).upper()
                    if not s_ccy:
                        # P2-6: NEVER silently treat currency-less settlement row as USD (could be TWD!)
                        logger.warning(
                            "Shioaji settlement row missing currency for non-zero amount=%.2f; marking settlement_verified=False",
                            amt,
                        )
                        settlement_verified = False
                        continue
                    if s_ccy != "USD":
                        continue
                    if amt < 0:
                        pending_payable += abs(amt)
                    else:
                        pending_receivable += amt
        except Exception as exc:
            settlement_verified = False
            logger.warning("Shioaji settlements() failed; marking settlement_verified=False: %s", exc)

        pending_net = round(pending_receivable - pending_payable, 2)
        return BrokerAccountBalance(
            currency="USD",
            available_cash_usd=round(avail, 2),
            total_cash_usd=round(total, 2) if total is not None else None,
            pending_settlement_usd=pending_net,
            pending_payable_usd=round(pending_payable, 2),
            pending_receivable_usd=round(pending_receivable, 2),
            settlement_verified=settlement_verified,
            buy_settlements_prefunded=True,
            raw_status=raw_status,
            message=errmsg or "已取得永豐複委託美元餘額",
        )

    def cancel_order(self, broker_order_id: str, *, verify=None) -> tuple[bool, str]:
        if not self._session_account_ok() or self._api is None:
            return False, "永豐 Shioaji 尚未連線，無法撤單"
        cur = self.get_order_status(broker_order_id)
        if (cur is None or cur.identity_conflict or cur.unverified_cancel
                or not cur.cancel_conserved() or not self.owns_trade_account(cur.account_identity) or (verify and not verify(cur))):
            return False, "撤單前無法確認委託歸屬"
        if cur.status == "filled":
            return False, f"委託 {broker_order_id} 已全部成交，無法撤單"
        if cur is not None and cur.status in ("cancelled", "rejected"):
            self._active_trades.pop(broker_order_id, None)
            return True, f"永豐委託 {broker_order_id} 已處於撤單／拒單終態"

        trade = self._active_trades.get(broker_order_id)
        if not cancel_target_matches(self, trade, cur, verify):
            return False, "撤單前無法確認委託歸屬"
        try:
            self._trades_dirty = True
            resp = self._api.cancel_order(trade)
        except Exception as exc:
            return False, f"永豐撤單失敗：{exc}"
        # P0-5: inspect returned Trade so a Failed cancel is never a fake success
        resp_ok, resp_msg = inspect_cancel_response(resp)
        after = self.get_order_status(broker_order_id)
        if after is not None and after.status == "filled":
            return False, f"撤單瞬間委託 {broker_order_id} 已成交，將改以成交入帳"
        if after is not None and after.status in ("cancelled", "rejected"):
            self._active_trades.pop(broker_order_id, None)
            return True, f"永豐已確認撤銷委託單 {broker_order_id}"
        if resp_ok is False:
            return False, f"永豐撤單遭拒：{resp_msg or '券商回報撤單失敗'}"
        return True, f"已向永豐送出撤單請求 {broker_order_id}（等待交易所確認撤銷）"
