"""Shared SinoPac (Shioaji) active-request quota savers for the US & TW brokers.

Design (push-first, snapshot-last):
- Streaming subscriptions keep every *active* symbol (running bots, Custom ETF bot constituents, holdings,
  resting compensation orders) fresh at zero quota cost.
- `get_browse_quote()` / `prefetch_browse_quotes()` serve read-only browsing (watchlist, K-line pages, ETF
  previews) WITHOUT ever calling `api.snapshots()`: subscribed/fresh broker cache first, then free sources
  (TWSE MIS real-time for Taiwan during the session, Yahoo Finance otherwise).
- Trading paths keep calling `get_quote()` / `prefetch_quotes()`, which still take an authoritative broker
  snapshot when no fresh streaming quote exists, now with per-symbol single-flight de-duplication.
- Price-frozen windows (weekends / holidays / after the final close): a confirmed closing quote fetched inside
  the same frozen window is held until the next session instead of being re-polled every 15-180 seconds.
- Telemetry counters (`snapshot_requests`, `free_quote_requests`, ...) are exposed via `get_status()`.
"""

from __future__ import annotations

import logging
import math
import threading
import time
from datetime import datetime, timedelta, timezone
from typing import Any, Optional

from ..engine.market_hours import (
    effective_market_date_from_iso,
    get_market_session,
    quote_quiet_period_key,
)
from ..models import Quote
from .free_market_data import fetch_twse_mis_quotes

logger = logging.getLogger(__name__)

QUIET_HOLD_TTL_SEC = 10**9


class ShioajiQuotaMixin:
    """Mixin expecting: `market`, `market_data`, `_snap_cache`, `_sub_lock`, `_subscribed_symbols`,
    `_normalize_symbol(sym)`, `_api`, `_connected`."""

    market: str
    market_data: Any
    _snap_cache: dict[str, tuple[float, Quote]]
    _sub_lock: Any
    _subscribed_symbols: dict[str, Any]

    def _init_quota_state(self) -> None:
        self._quota_lock = threading.Lock()
        self._sf_locks: dict[str, threading.Lock] = {}
        self.snapshot_requests: int = 0
        self.snapshot_symbols_requested: int = 0
        self.free_quote_requests: int = 0
        self.browse_cache_hits: int = 0
        self.quiet_hold_hits: int = 0
        self._quiet_usage_ttl_sec: float = 1800.0
        self._mis_quote_cache: dict[str, tuple[float, Quote]] = {}
        self._mis_ttl_sec: float = 10.0
        self._mis_fail_until_mono: float = 0.0
        # Injectable for tests: (list[(code, exchange)]) -> dict[code, Quote]
        self._mis_fetcher = fetch_twse_mis_quotes

    # ---------- helpers ----------

    def _normalize_symbol(self, symbol: str) -> str:  # overridden by brokers
        return str(symbol or "").upper().strip()

    def _record_snapshot_call(self, n_symbols: int) -> None:
        with self._quota_lock:
            self.snapshot_requests += 1
            self.snapshot_symbols_requested += max(int(n_symbols), 0)

    def _single_flight_lock(self, sym: str) -> threading.Lock:
        with self._quota_lock:
            lk = self._sf_locks.get(sym)
            if lk is None:
                lk = threading.Lock()
                self._sf_locks[sym] = lk
            return lk

    def _quiet_key_now(self) -> str:
        try:
            return quote_quiet_period_key(self.market)  # type: ignore[arg-type]
        except Exception:
            return ""

    def _quiet_hold_valid(self, cached: Optional[tuple[float, Quote]]) -> bool:
        """True when a cached broker quote is the confirmed close of the latest session AND was obtained
        inside the CURRENT price-frozen window, so re-polling cannot return a different price."""
        if cached is None:
            return False
        key_now = self._quiet_key_now()
        if not key_now:
            return False
        ts_mono, q = cached
        if q is None or q.is_override or not (math.isfinite(q.price) and q.price > 0):
            return False
        age = max(time.monotonic() - float(ts_mono), 0.0)
        fetched_utc = datetime.now(timezone.utc) - timedelta(seconds=age)
        try:
            if quote_quiet_period_key(self.market, fetched_utc) != key_now:  # type: ignore[arg-type]
                return False
            sess = get_market_session(self.market)  # type: ignore[arg-type]
            q_date = effective_market_date_from_iso(q.timestamp, self.market)  # type: ignore[arg-type]
        except Exception:
            return False
        return bool(q_date) and q_date >= str(sess.effective_et_date_str or "")

    def _is_quiet_idle(self) -> bool:
        """Price-frozen window AND no live broker orders being tracked -> long poll intervals are safe."""
        if not self._quiet_key_now():
            return False
        active = getattr(self, "_active_trades", None) or {}
        return not active

    def quota_status_fields(self) -> dict[str, Any]:
        return {
            "snapshot_requests": int(self.snapshot_requests),
            "snapshot_symbols_requested": int(self.snapshot_symbols_requested),
            "free_quote_requests": int(self.free_quote_requests),
            "browse_cache_hits": int(self.browse_cache_hits),
            "quiet_hold_hits": int(self.quiet_hold_hits),
            "quote_quiet_mode": bool(self._quiet_key_now()),
        }

    # ---------- browse-only (zero snapshot) quotes ----------

    def _broker_cache_for_browse(self, sym: str) -> Optional[Quote]:
        cached = self._snap_cache.get(sym)
        if cached is None or cached[1].price <= 0 or cached[1].is_override:
            return None
        ttl_fn = getattr(self, "_effective_snap_ttl", None)
        ttl = float(ttl_fn(sym)) if callable(ttl_fn) else 15.0
        if (time.monotonic() - cached[0]) < ttl:
            return cached[1]
        return None

    def _tw_mis_exchange(self, sym: str) -> str:
        c = getattr(self, "_contract_cache", {}).get(sym)
        exch = str(getattr(getattr(c, "exchange", None), "value", getattr(c, "exchange", "")) or "").upper()
        if "OTC" in exch or "TPEX" in exch:
            return "otc"
        try:
            sfx = self.market_data._tw_yahoo_suffix_cache.get(sym, "")
        except Exception:
            sfx = ""
        if sfx == ".TWO":
            return "otc"
        try:
            from .paper import _KNOWN_TW_OTC_SYMBOLS

            if sym in _KNOWN_TW_OTC_SYMBOLS:
                return "otc"
        except Exception:
            pass
        return "tse"

    def _fetch_mis_batch(self, syms: list[str]) -> dict[str, Quote]:
        if self.market != "TW" or not syms:
            return {}
        if not bool(getattr(self.market_data, "enable_live_yahoo", True)):
            return {}  # free-network sources disabled (offline / tests)
        now_m = time.monotonic()
        out: dict[str, Quote] = {}
        need: list[str] = []
        for s in syms:
            c = self._mis_quote_cache.get(s)
            if c is not None and (now_m - c[0]) < self._mis_ttl_sec:
                out[s] = c[1]
            else:
                need.append(s)
        if not need or now_m < self._mis_fail_until_mono:
            return out
        try:
            with self._quota_lock:
                self.free_quote_requests += 1
            got = self._mis_fetcher([(s, self._tw_mis_exchange(s)) for s in need]) or {}
        except Exception as exc:
            logger.debug("TWSE MIS browse quote batch failed: %s", exc)
            got = {}
        if not got:
            self._mis_fail_until_mono = now_m + 60.0
        for s, q in got.items():
            s_n = self._normalize_symbol(s)
            if s_n in need and q is not None and q.price > 0:
                # Enrich 52W stats from the free Yahoo cache (zero network) so browsing shows true 1Y range
                base = self.market_data.get_cached_raw_quote_no_override(s_n)
                if base is not None and base.source == "yahoo" and base.high_52w > 0:
                    hi = max(base.high_52w, q.price)
                    lo = min(base.low_52w, q.price) if base.low_52w > 0 else q.price
                    q = q.model_copy(
                        update={
                            "high_52w": round(hi, 2),
                            "low_52w": round(lo, 2),
                            "drawdown_pct": round(((q.price - hi) / hi) * 100.0, 2) if hi > 0 else 0.0,
                            "high_52w_is_live": bool(base.high_52w_is_live),
                        }
                    )
                self._mis_quote_cache[s_n] = (now_m, q)
                out[s_n] = q
        return out

    def _free_browse_quote(self, sym: str, mis_quotes: Optional[dict[str, Quote]] = None) -> Quote:
        if mis_quotes and sym in mis_quotes:
            return mis_quotes[sym]
        with self._quota_lock:
            self.free_quote_requests += 1
        q = self.market_data.get_raw_quote_no_override(sym)
        if q.source not in ("yahoo",):
            # Free source unavailable -> reuse last broker quote (marked stale) rather than a static placeholder
            cached = self._snap_cache.get(sym)
            if cached is not None and cached[1].price > 0:
                cq = cached[1]
                return cq if cq.is_stale else cq.model_copy(update={"is_stale": True})
        return q

    def get_browse_quote(self, symbol: str) -> Quote:
        """Read-only quote for browsing: broker stream/cache -> free sources. NEVER calls `api.snapshots()`."""
        sym = self._normalize_symbol(symbol)
        cached = self._broker_cache_for_browse(sym)
        if cached is not None:
            with self._quota_lock:
                self.browse_cache_hits += 1
            return cached
        mis: dict[str, Quote] = {}
        if self.market == "TW" and not self._quiet_key_now():
            mis = self._fetch_mis_batch([sym])
        return self._free_browse_quote(sym, mis)

    def prefetch_browse_quotes(self, symbols: list[str]) -> None:
        """Warm free-source quotes for unsubscribed/expired browse symbols (zero SinoPac requests)."""
        need: list[str] = []
        for raw in symbols or []:
            s = self._normalize_symbol(raw)
            if s and s not in need and self._broker_cache_for_browse(s) is None:
                need.append(s)
        if not need:
            return
        if self.market == "TW" and not self._quiet_key_now():
            got = self._fetch_mis_batch(need)
            need = [s for s in need if s not in got]
        if need:
            try:
                with self._quota_lock:
                    self.free_quote_requests += 1
                self.market_data.prefetch_quotes(need, budget_sec=3.0)
            except Exception:
                logger.debug("Free Yahoo browse prefetch failed (%d syms)", len(need))
