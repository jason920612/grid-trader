"""Paper broker adapter with real Yahoo Finance quotes/K-bars + offline fallback + live simulation overrides."""

from __future__ import annotations

import hashlib
import importlib.util
import logging
import math
import threading
import time
import urllib.parse
import uuid
from concurrent.futures import ThreadPoolExecutor, wait as cf_wait
from datetime import date, datetime, timedelta, timezone
from typing import Any, Literal, Optional

logger = logging.getLogger(__name__)

from ..engine.calculator import (
    compute_tw_order_fees,
    is_valid_tw_order_qty,
    round_tw_price,
)
from ..engine.market_hours import (
    ET_TZ,
    TW_TZ,
    effective_market_et_date,
    effective_market_tw_date,
    get_market_session,
    quote_quiet_period_key,
    target_trading_date_for_session,
)
from .free_market_data import (
    HistoryFetcher,
    KBarHistoryStore,
    default_history_fallbacks,
    sanitize_kbars,
)
from ..models import BrokerType, KBar, MarketType, Quote
from .base import (
    BrokerAdapter,
    BrokerConnectionStatus,
    BrokerOrderRequest,
    BrokerOrderResult,
    BrokerOrderUpdate,
)

# Baseline snapshot from handover doc (2026/11/30 close) used as reliable fallback
# if Yahoo Finance is temporarily unreachable or a newly listed ticker lacks history.
WATCHLIST_CATALOG: dict[str, dict] = {
    "SMH": {
        "name_zh": "VanEck 半導體 ETF",
        "theme": "半導體與 AI 算力",
        "category": "wide_grid",
        "price": 449.22,
        "high_52w": 671.83,
        "low_52w": 338.06,
        "tag": "第一批優先 · 深跌 -33%",
    },
    "GRID": {
        "name_zh": "First Trust 智慧電網 ETF",
        "theme": "AI 電力與智慧電網",
        "category": "wide_grid",
        "price": 156.36,
        "high_52w": 199.99,
        "low_52w": 144.67,
        "tag": "第一批優先 · 國會電網剛需",
    },
    "QQQM": {
        "name_zh": "Invesco 納斯達克 100 ETF",
        "theme": "納斯達克 100 穩健底盤",
        "category": "wide_grid",
        "price": 270.85,
        "high_52w": 314.12,
        "low_52w": 228.75,
        "tag": "穩健底盤 · 內扣 0.15%",
    },
    "ITA": {
        "name_zh": "iShares 美國航太國防 ETF",
        "theme": "國防航太軍工 (NDAA)",
        "category": "wide_grid",
        "price": 71.19,
        "high_52w": 85.53,
        "low_52w": 65.79,
        "tag": "備選 · 跨黨派國防預算",
    },
    "PAVE": {
        "name_zh": "Global X 美國基建 ETF",
        "theme": "美國本土基建",
        "category": "wide_grid",
        "price": 52.52,
        "high_52w": 60.43,
        "low_52w": 47.71,
        "tag": "備選 · 基建許可改革",
    },
    "CIBR": {
        "name_zh": "First Trust 網路安全 ETF",
        "theme": "網路安全 / 國安科技",
        "category": "wide_grid",
        "price": 101.20,
        "high_52w": 110.68,
        "low_52w": 60.07,
        "tag": "暫緩追高 · 等 $92-$95",
    },
    "TSLA": {
        "name_zh": "Tesla 特斯拉",
        "theme": "核心個股 · 馬斯克生態系",
        "category": "core_stock",
        "price": 414.00,
        "high_52w": 488.50,
        "low_52w": 248.00,
        "tag": "核心個股池 (10%) · 分批進場",
    },
    "SPCX": {
        "name_zh": "SpaceX 航太科技",
        "theme": "核心個股 · 馬斯克生態系",
        "category": "core_stock",
        "price": 138.00,
        "high_52w": 172.00,
        "low_52w": 104.00,
        "tag": "核心個股池 (10%) · 合併波動",
    },
    "SGOV": {
        "name_zh": "iShares 0-3 月美債 ETF",
        "theme": "待機資金停泊 (需 QI)",
        "category": "parking",
        "price": 100.45,
        "high_52w": 100.75,
        "low_52w": 100.12,
        "tag": "待機停泊 · 超短債領息",
    },
}

TW_WATCHLIST_CATALOG: dict[str, dict] = {
    "2330": {
        "name_zh": "台積電",
        "theme": "AI 先進製程龍頭",
        "category": "core_stock",
        "price": 1050.0,
        "high_52w": 1160.0,
        "low_52w": 780.0,
        "tag": "權值核心 · 先進製程護城河",
    },
    "0050": {
        "name_zh": "元大台灣50",
        "theme": "台灣市值前 50 大 ETF",
        "category": "wide_grid",
        "price": 195.0,
        "high_52w": 205.5,
        "low_52w": 152.0,
        "tag": "台股大盤寬網格核心",
    },
    "006208": {
        "name_zh": "富邦台50",
        "theme": "台灣市值前 50 大 ETF",
        "category": "wide_grid",
        "price": 112.0,
        "high_52w": 118.5,
        "low_52w": 89.0,
        "tag": "低內扣 · 台灣 50 追蹤",
    },
    "0056": {
        "name_zh": "元大高股息",
        "theme": "台灣高股息現金流 ETF",
        "category": "wide_grid",
        "price": 37.50,
        "high_52w": 42.50,
        "low_52w": 33.50,
        "tag": "季配息 · 高息寬網格",
    },
    "00878": {
        "name_zh": "國泰永續高股息",
        "theme": "ESG 高股息 ETF",
        "category": "wide_grid",
        "price": 22.80,
        "high_52w": 24.50,
        "low_52w": 20.50,
        "tag": "季配息 · 低波動高息",
    },
    "00919": {
        "name_zh": "群益台灣精選高息",
        "theme": "精選高息 ETF",
        "category": "wide_grid",
        "price": 23.60,
        "high_52w": 27.00,
        "low_52w": 21.50,
        "tag": "季配息 · 高殖利率精選",
    },
    "00713": {
        "name_zh": "元大台灣高息低波",
        "theme": "高息低波動防禦 ETF",
        "category": "wide_grid",
        "price": 55.20,
        "high_52w": 59.00,
        "low_52w": 50.50,
        "tag": "防禦寬網格 · 低波動因子",
    },
    "2454": {
        "name_zh": "聯發科",
        "theme": "AI 晶片與手機 SoC",
        "category": "core_stock",
        "price": 1380.0,
        "high_52w": 1550.0,
        "low_52w": 1050.0,
        "tag": "IC 設計龍頭 · 邊緣 AI",
    },
    "2317": {
        "name_zh": "鴻海",
        "theme": "AI 伺服器組裝龍頭",
        "category": "core_stock",
        "price": 198.0,
        "high_52w": 234.5,
        "low_52w": 145.0,
        "tag": "GB200/GB300 AI 機櫃主力",
    },
    "2382": {
        "name_zh": "廣達",
        "theme": "雲端 AI 伺服器",
        "category": "core_stock",
        "price": 292.0,
        "high_52w": 345.0,
        "low_52w": 230.0,
        "tag": "CSP 伺服器核心供應商",
    },
    "2308": {
        "name_zh": "台達電",
        "theme": "AI 資料中心電源與散熱",
        "category": "core_stock",
        "price": 410.0,
        "high_52w": 440.0,
        "low_52w": 315.0,
        "tag": "電源管理與液冷雙引擎",
    },
    "00679B": {
        "name_zh": "元大美債20年",
        "theme": "長天期美債停泊（免證交稅）",
        "category": "parking",
        "price": 29.80,
        "high_52w": 32.50,
        "low_52w": 27.50,
        "tag": "債券 ETF · 賣出免徵證交稅",
    },
}

_KNOWN_TW_OTC_SYMBOLS: frozenset[str] = frozenset(
    {
        "00679B",
        "00687B",
        "00720B",
        "00751B",
        "00937B",
        "00772B",
        "00740B",
        "6488",
        "8069",
        "5274",
        "3293",
        "6147",
        "5347",
        "3105",
        "3529",
    }
)


class MarketDataProvider:
    """Shared Yahoo Finance market data provider with fast TTL caching and deterministic offline fallback."""

    def __init__(
        self,
        cache_ttl_sec: int = 45,
        enable_live_yahoo: bool = True,
        allow_overrides: bool = True,
        split_store: Optional[Any] = None,
        market: MarketType = "US",
    ) -> None:
        self.market: MarketType = market
        self.cache_ttl_sec = cache_ttl_sec
        self.enable_live_yahoo = enable_live_yahoo
        self.allow_overrides = allow_overrides
        self._quote_cache: dict[str, tuple[float, Quote]] = {}
        self._last_live_quotes: dict[str, tuple[float, Quote]] = {}
        self._kbar_cache: dict[str, tuple[float, list[KBar]]] = {}
        self._split_cache: dict[str, tuple[float, list[tuple[str, float]]]] = {}
        self._split_sync_dates: dict[str, str] = {}
        self._split_last_check_mono: dict[str, float] = {}
        self._persisted_split_state: dict[str, tuple[tuple[tuple[str, float], ...], str]] = {}
        self._not_found_symbols: dict[str, float] = {}
        self._tw_yahoo_suffix_cache: dict[str, str] = {}
        self._split_store: Optional[Any] = None
        self._kbar_fail_until: dict[str, float] = {}
        self._cache_lock = threading.RLock()
        self._price_overrides: dict[str, float] = {}
        self._fx_cache: tuple[float, float] = (0.0, 32.5)
        self._fx_next_retry_ts: float = 0.0
        self._yahoo_hosts: tuple[str, str] = (
            "query1.finance.yahoo.com",
            "query2.finance.yahoo.com",
        )
        self._preferred_yahoo_idx: int = 0
        # R1-P2-5 / R2-P1-1: Shared Yahoo circuit breaker + throttled background 52W cache warm-up
        self._yahoo_fail_streak: int = 0
        self._yahoo_circuit_open_until_mono: float = 0.0
        self._yahoo_cb_lock = threading.Lock()
        self._bg_refresh_last_mono: dict[str, float] = {}
        self._bg_refresh_executor = ThreadPoolExecutor(max_workers=2, thread_name_prefix="yahoo-52w")
        # Long-range free daily K-bar history (Yahoo `period1=0` + free backups) with persistent cache.
        self._history_store: Optional[KBarHistoryStore] = None
        self._long_hist_cache: dict[str, tuple[list[KBar], dict[str, Any]]] = {}
        self._long_hist_fail_until: dict[str, float] = {}
        self._long_hist_locks: dict[str, threading.Lock] = {}
        self._history_fallbacks: list[tuple[str, HistoryFetcher]] = default_history_fallbacks(market)
        # Telemetry counters (also used by regression tests to prove cache hits / zero network)
        self.long_history_network_fetches: int = 0
        self.long_history_cache_hits: int = 0
        if split_store is not None:
            self.set_split_store(split_store)

    # ---------- Long-range free history (persistent cache) ----------

    def set_history_store(self, store: Optional[KBarHistoryStore]) -> None:
        """Attach the persistent long-range K-bar cache (separate SQLite file; never a trading ledger)."""
        self._history_store = store

    def set_history_fallbacks(self, fallbacks: list[tuple[str, HistoryFetcher]]) -> None:
        self._history_fallbacks = list(fallbacks or [])

    def _is_price_quiet_now(self) -> bool:
        return bool(quote_quiet_period_key(self.market))

    def _latest_known_split_date(self, sym: str) -> str:
        with self._cache_lock:
            entry = self._split_cache.get(sym)
        if not entry or not entry[1]:
            return ""
        return max((sd for sd, _r in entry[1] if sd), default="")

    @staticmethod
    def _bars_overlap_consistent(old: list[KBar], new: list[KBar], tol: float = 0.005) -> bool:
        """True when the most recent overlapping closes agree within `tol` (detects split re-adjustments)."""
        if not old or not new:
            return True
        new_by_t = {b.time: b for b in new}
        overlap = [b for b in old if b.time in new_by_t]
        for b in overlap[-12:]:
            nc = new_by_t[b.time].close
            if nc <= 0 or abs((b.close / nc) - 1.0) > tol:
                return False
        return True

    def _fetch_yahoo_full_history(self, sym_u: str) -> Optional[tuple[list[KBar], list[tuple[str, float]]]]:
        """Fetch ALL available split-adjusted daily bars (`indicators.quote[0]`, NOT dividend-adjusted `adjclose`)
        from Yahoo's free chart API using `period1=0` (more reliable daily granularity than `range=max`)."""
        if not self.enable_live_yahoo:
            return None
        with self._yahoo_cb_lock:
            if time.monotonic() < self._yahoo_circuit_open_until_mono:
                return None
        try:
            import httpx
        except Exception:
            return None
        params = {
            "period1": "0",
            "period2": str(int(time.time()) + 86400),
            "interval": "1d",
            "includePrePost": "false",
            "events": "split",
        }
        headers = {"User-Agent": "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36"}
        timeout = httpx.Timeout(connect=2.5, read=6.0, write=2.0, pool=2.0)
        mkt_tz = self._market_tz()
        for yahoo_sym, sfx in self._yahoo_ticker_candidates(sym_u):
            safe_sym = urllib.parse.quote(yahoo_sym, safe=".-")
            for host_idx, host in self._ordered_yahoo_hosts():
                try:
                    resp = httpx.get(
                        f"https://{host}/v8/finance/chart/{safe_sym}",
                        params=params,
                        headers=headers,
                        timeout=timeout,
                    )
                except Exception:
                    continue
                if resp.status_code != 200:
                    if resp.status_code in (400, 404):
                        break
                    continue
                try:
                    res0 = (resp.json().get("chart", {}).get("result") or [None])[0]
                except Exception:
                    res0 = None
                if not res0:
                    break
                bars = sanitize_kbars(self._parse_yahoo_bars(res0, mkt_tz))
                if len(bars) < 2:
                    break
                # Reject non-daily granularity (Yahoo may silently down-sample very long ranges)
                gaps = sorted(
                    (date.fromisoformat(bars[i].time) - date.fromisoformat(bars[i - 1].time)).days
                    for i in range(max(1, len(bars) - 60), len(bars))
                )
                if gaps and gaps[len(gaps) // 2] > 5:
                    break
                self._preferred_yahoo_idx = host_idx
                if sfx and self.market == "TW":
                    with self._cache_lock:
                        self._tw_yahoo_suffix_cache[sym_u] = sfx
                return bars, self._parse_yahoo_splits(res0, mkt_tz)
        return None

    def _get_long_history_entry(
        self, sym: str, recent: list[KBar], eff_today: str
    ) -> tuple[list[KBar], dict[str, Any]]:
        """Return `(long_bars, meta)` from RAM -> persistent store -> free network sources (single-flight)."""
        def _load_cached() -> Optional[tuple[list[KBar], dict[str, Any]]]:
            with self._cache_lock:
                mem = self._long_hist_cache.get(sym)
            if mem is not None:
                return mem
            if self._history_store is not None:
                try:
                    loaded = self._history_store.load(self.market, sym)
                except Exception as exc:
                    logger.warning("Failed reading persistent K-bar history for %s: %s", sym, exc)
                    loaded = None
                if loaded is not None and loaded[0]:
                    with self._cache_lock:
                        self._long_hist_cache[sym] = loaded
                    return loaded
            return None

        def _refresh_reason(entry: Optional[tuple[list[KBar], dict[str, Any]]]) -> str:
            if entry is None or not entry[0]:
                return "missing"
            bars_c, meta_c = entry
            # A split/reverse-split newer than the one baked into the cached series re-adjusts ALL history
            known_split = self._latest_known_split_date(sym)
            if known_split and known_split > str(meta_c.get("latest_split_date") or ""):
                return "split"
            if not self._bars_overlap_consistent(bars_c, recent):
                return "overlap_mismatch"
            fetched_d = str(meta_c.get("fetched_market_date") or "")
            if meta_c.get("source") != "yahoo" and fetched_d < eff_today:
                return "upgrade_source"
            try:
                if (date.fromisoformat(eff_today) - date.fromisoformat(fetched_d)).days > 30:
                    return "periodic"
            except Exception:
                return "periodic"
            return ""

        entry = _load_cached()
        reason = _refresh_reason(entry)
        if not reason:
            self.long_history_cache_hits += 1
            return entry[0], {**entry[1], "cache_hit": True}  # type: ignore[index]

        now_m = time.monotonic()
        with self._cache_lock:
            fail_until = self._long_hist_fail_until.get(sym, 0.0)
            lock = self._long_hist_locks.setdefault(sym, threading.Lock())
        if now_m < fail_until:
            return self._usable_stale_long(entry, reason)

        with lock:
            # Single-flight: another thread may have refreshed while we waited
            entry2 = _load_cached()
            reason2 = _refresh_reason(entry2)
            if not reason2:
                self.long_history_cache_hits += 1
                return entry2[0], {**entry2[1], "cache_hit": True}  # type: ignore[index]

            self.long_history_network_fetches += 1
            fetched: Optional[tuple[list[KBar], str, str]] = None
            yahoo_res = self._fetch_yahoo_full_history(sym)
            if yahoo_res is not None:
                y_bars, y_splits = yahoo_res
                latest_split = max((sd for sd, _ in y_splits), default="")
                if y_splits:
                    self._merge_splits_in_memory(sym, y_splits, "")
                fetched = (y_bars, "yahoo", latest_split)
            else:
                for name, fetcher in self._history_fallbacks:
                    try:
                        fb = sanitize_kbars(fetcher(sym, self.market, ""))
                    except Exception as exc:
                        logger.debug("Free backup history %s failed for %s: %s", name, sym, exc)
                        fb = []
                    if len(fb) < 2:
                        continue
                    # Backup sources may be split-unadjusted: only accept when consistent with Yahoo recent bars
                    if not self._bars_overlap_consistent(fb, recent, tol=0.02):
                        logger.warning("Free backup history %s for %s inconsistent with recent bars; skipped", name, sym)
                        continue
                    fetched = (fb, name, self._latest_known_split_date(sym))
                    break

            if fetched is None:
                with self._cache_lock:
                    self._long_hist_fail_until[sym] = time.monotonic() + 600.0
                return self._usable_stale_long(entry2, reason2)

            f_bars, f_src, f_split = fetched
            meta = {
                "source": f_src,
                "fetched_market_date": eff_today,
                "fetched_at_utc": datetime.now(timezone.utc).isoformat(),
                "latest_split_date": f_split,
                "bar_count": len(f_bars),
            }
            with self._cache_lock:
                self._long_hist_cache[sym] = (f_bars, meta)
                self._long_hist_fail_until.pop(sym, None)
            if self._history_store is not None:
                try:
                    self._history_store.save(
                        self.market,
                        sym,
                        f_bars,
                        source=f_src,
                        fetched_market_date=eff_today,
                        latest_split_date=f_split,
                    )
                except Exception as exc:
                    logger.warning("Failed persisting K-bar history for %s: %s", sym, exc)
            return f_bars, {**meta, "cache_hit": False}

    @staticmethod
    def _usable_stale_long(
        entry: Optional[tuple[list[KBar], dict[str, Any]]], reason: str
    ) -> tuple[list[KBar], dict[str, Any]]:
        """When refresh is impossible, reuse stale cached history ONLY if it is not split-inconsistent."""
        if entry is None or not entry[0] or reason in ("split", "overlap_mismatch", "missing"):
            return [], {"source": "unavailable", "cache_hit": False}
        return entry[0], {**entry[1], "cache_hit": True, "stale": True}

    def get_history_kbars_with_source(
        self,
        symbol: str,
        *,
        start_date: Optional[str] = None,
        min_bars: int = 0,
        check_et_date: str = "",
    ) -> tuple[list[KBar], str, dict[str, Any]]:
        """Long-range free daily history (3Y / 5Y / 10Y / max) merged with the fresh recent Yahoo window.

        - ZERO SinoPac traffic: Yahoo free chart API first, FinMind (TW) / Stooq (US) backups.
        - Persistent cache: closed bars are read from `KBarHistoryStore`; refetch only on split / overlap mismatch,
          non-Yahoo upgrade or a monthly safety refresh. During price-frozen windows a same-day cache is served
          with ZERO network requests (instant restart).
        - Returned bars are split-adjusted, deduped & ascending. Live stitching of today's bar happens in the engine.
        - `Quote.high_52w` is NEVER derived from this long series (it stays strictly trailing-1-year).
        """
        sym = symbol.upper().strip()
        eff_today = (check_et_date or "").strip() or self._effective_market_date()
        meta_out: dict[str, Any] = {"history_source": "", "cache_hit": False}

        def _slice(bars: list[KBar]) -> list[KBar]:
            if start_date:
                sliced = [b for b in bars if b.time >= start_date]
                if min_bars and len(sliced) < min_bars:
                    sliced = bars[-min_bars:]
                return sliced
            if min_bars:
                return bars[-min_bars:]
            return bars

        # Fast path: same-day persisted history during a price-frozen window -> zero network
        if self._is_price_quiet_now():
            with self._cache_lock:
                mem = self._long_hist_cache.get(sym)
            cached = mem
            if cached is None and self._history_store is not None:
                try:
                    cached = self._history_store.load(self.market, sym)
                except Exception:
                    cached = None
                if cached is not None and cached[0]:
                    with self._cache_lock:
                        self._long_hist_cache[sym] = cached
            if cached is not None and cached[0]:
                c_bars, c_meta = cached
                known_split = self._latest_known_split_date(sym)
                split_ok = not known_split or known_split <= str(c_meta.get("latest_split_date") or "")
                if (
                    split_ok
                    and c_meta.get("source") == "yahoo"
                    and str(c_meta.get("fetched_market_date") or "") >= eff_today
                    and c_bars[-1].time >= eff_today
                ):
                    self.long_history_cache_hits += 1
                    return (
                        _slice(c_bars),
                        "yahoo",
                        {"history_source": "yahoo", "cache_hit": True, "network": False},
                    )

        recent, recent_src = self.get_kbars_with_source(
            sym,
            days=450,
            allow_synthetic_fallback=False,
            apply_override=False,
            check_et_date=eff_today,
        )
        recent = recent if recent_src not in ("unavailable", "simulated") else []

        # Requested window fully covered by the recent 2Y window -> no long-history work at all
        if recent and start_date and recent[0].time <= start_date:
            meta_out.update({"history_source": recent_src, "cache_hit": True})
            return _slice(recent), recent_src, meta_out

        long_bars, long_meta = self._get_long_history_entry(sym, recent, eff_today)
        if recent:
            first_recent = recent[0].time
            merged = [b for b in long_bars if b.time < first_recent] + list(recent)
            src = recent_src
        else:
            merged = list(long_bars)
            src = str(long_meta.get("source") or "unavailable") if long_bars else "unavailable"
        merged = sanitize_kbars(merged)
        meta_out.update(
            {
                "history_source": str(long_meta.get("source") or recent_src or ""),
                "cache_hit": bool(long_meta.get("cache_hit")),
                "history_stale": bool(long_meta.get("stale")),
            }
        )
        if not merged:
            return [], "unavailable", meta_out
        return _slice(merged), src, meta_out

    def set_split_store(self, store: Any) -> None:
        """R3-P2-1: Attach persistent SQLite split store and hydrate all saved splits & sync dates (merge-only)."""
        self._split_store = store
        if store is None:
            return
        try:
            persisted_splits, persisted_syncs = store.load_all_stock_splits()
        except Exception as exc:
            logger.warning("Failed hydrating persisted stock splits from DB: %s", exc)
            return
        now_t = time.time()
        with self._cache_lock:
            all_syms = set(persisted_splits.keys()) | set(persisted_syncs.keys())
            for sym in all_syms:
                existing_entry = self._split_cache.get(sym)
                merged: dict[str, float] = {}
                if existing_entry:
                    for sd, r in existing_entry[1]:
                        merged[sd] = r
                for sd, r in persisted_splits.get(sym, []):
                    merged[sd] = r
                sorted_m = sorted(merged.items())
                self._split_cache[sym] = (now_t, sorted_m)
                p_sync = persisted_syncs.get(sym, "")
                if p_sync:
                    cur_sync = self._split_sync_dates.get(sym, "")
                    if p_sync > cur_sync:
                        self._split_sync_dates[sym] = p_sync
                # Record DB state so unchanged fetches never trigger redundant SQLite writes (R4-P3-4)
                p_list = tuple(sorted((sd, r) for sd, r in persisted_splits.get(sym, [])))
                self._persisted_split_state[sym] = (p_list, p_sync)

    def _merge_splits_in_memory(
        self,
        sym: str,
        new_splits: list[tuple[str, float]],
        sync_et_date: str,
        *,
        from_yahoo: bool = False,
    ) -> tuple[list[tuple[str, float]], bool]:
        """R3-P2-1 / R4-P3-3 / R4-P3-4 / R5-P3-2: Merge splits into `_split_cache` WITHOUT dropping
        older >2y splits, while replacing a stored split date when Yahoo corrects it (same ratio within
        <=5 calendar days and old date absent from latest response). Updates `_split_last_check_mono`
        ONLY when `from_yahoo=True` (never when lazy-reading from SQLite!).
        """
        clean_incoming: list[tuple[str, float]] = []
        for sd, r in new_splits:
            if sd and math.isfinite(r) and r > 0 and abs(r - 1.0) > 1e-6:
                clean_incoming.append((sd, r))
        with self._cache_lock:
            existing_entry = self._split_cache.get(sym)
            merged: dict[str, float] = {}
            if existing_entry:
                for sd, r in existing_entry[1]:
                    if sd and math.isfinite(r) and r > 0 and abs(r - 1.0) > 1e-6:
                        merged[sd] = r
            if clean_incoming:
                incoming_dates = {sd for sd, _ in clean_incoming}
                to_replace: set[str] = set()
                for new_sd, new_r in clean_incoming:
                    try:
                        new_dt = date.fromisoformat(new_sd)
                    except Exception:
                        continue
                    for old_sd, old_r in merged.items():
                        if old_sd == new_sd or old_sd in incoming_dates:
                            continue
                        if abs(old_r - new_r) / max(abs(new_r), 1e-9) <= 0.001:
                            try:
                                old_dt = date.fromisoformat(old_sd)
                            except Exception:
                                continue
                            if abs((new_dt - old_dt).days) <= 5:
                                to_replace.add(old_sd)
                for old_sd in to_replace:
                    merged.pop(old_sd, None)
                for sd, r in clean_incoming:
                    merged[sd] = r
            sorted_splits = sorted(merged.items())
            self._split_cache[sym] = (time.time(), sorted_splits)
            if from_yahoo:
                self._split_last_check_mono[sym] = time.monotonic()
            eff_sync = self._split_sync_dates.get(sym, "")
            if sync_et_date and sync_et_date > eff_sync:
                eff_sync = sync_et_date
                self._split_sync_dates[sym] = eff_sync
            cur_state = (tuple(sorted_splits), eff_sync)
            needs_db_write = cur_state != self._persisted_split_state.get(sym)
            return sorted_splits, needs_db_write

    def _ordered_yahoo_hosts(self) -> list[tuple[int, str]]:
        idx = self._preferred_yahoo_idx % len(self._yahoo_hosts)
        alt = (idx + 1) % len(self._yahoo_hosts)
        return [(idx, self._yahoo_hosts[idx]), (alt, self._yahoo_hosts[alt])]

    def get_cached_usd_twd_rate(self) -> float:
        """Zero-network cached USD/TWD FX rate lookup (never stalls HTTP event loop or bounded timeouts)."""
        return round(float(self._fx_cache[1]), 2)

    def get_usd_twd_rate(self) -> float:
        """Fetch live USD/TWD FX rate from Yahoo Finance with automatic multi-host failover (cached 10m; 3m failure backoff).
        Failed fetches update `_fx_next_retry_ts` ONLY and NEVER pollute `_fx_cache[0]` (real last-success timestamp)!
        """
        now = time.time()
        if self._fx_cache[0] > 0.0 and (now - self._fx_cache[0]) < 600 and self._fx_cache[1] > 20.0:
            return self._fx_cache[1]
        if now < self._fx_next_retry_ts:
            return self._fx_cache[1]
        if not self.enable_live_yahoo:
            return self._fx_cache[1]
        with self._yahoo_cb_lock:
            if time.monotonic() < self._yahoo_circuit_open_until_mono:
                return self._fx_cache[1]
        try:
            import httpx

            timeout = httpx.Timeout(connect=2.0, read=2.5, write=2.0, pool=2.0)
            for host_idx, host in self._ordered_yahoo_hosts():
                try:
                    resp = httpx.get(
                        f"https://{host}/v8/finance/chart/TWD=X",
                        params={"range": "5d", "interval": "1d"},
                        headers={"User-Agent": "Mozilla/5.0"},
                        timeout=timeout,
                    )
                    if resp.status_code == 200:
                        res = (resp.json().get("chart", {}).get("result") or [None])[0]
                        if res:
                            rate = float((res.get("meta") or {}).get("regularMarketPrice") or 0)
                            if 25.0 <= rate <= 40.0:
                                self._preferred_yahoo_idx = host_idx
                                self._fx_cache = (now, round(rate, 2))
                                self._fx_next_retry_ts = 0.0
                                return self._fx_cache[1]
                except Exception:
                    continue
        except Exception:
            pass
        # 3-minute circuit-breaker backoff on FX outage WITHOUT mutating `_fx_cache[0]`!
        self._fx_next_retry_ts = now + 180.0
        return self._fx_cache[1]

    def set_override(self, symbol: str, price: float) -> Quote:
        if not self.allow_overrides:
            raise ValueError("實盤／非模擬盤行情實例禁止寫入模擬調價（多帳號行情隔離）")
        sym = symbol.upper().strip()
        self._price_overrides[sym] = round(max(price, 0.01), 2)
        return self.get_quote(sym)

    def clear_override(self, symbol: str) -> Quote:
        sym = symbol.upper().strip()
        self._price_overrides.pop(sym, None)
        return self.get_quote(sym)

    def clear_all_overrides(self) -> int:
        cnt = len(self._price_overrides)
        self._price_overrides.clear()
        return cnt

    def get_overrides(self) -> dict[str, float]:
        return dict(self._price_overrides)

    def _market_tz(self):
        return TW_TZ if self.market == "TW" else ET_TZ

    def _effective_market_date(self, now_utc: Optional[datetime] = None) -> str:
        if self.market == "TW":
            return effective_market_tw_date(now_utc)
        return effective_market_et_date(now_utc)

    def _yahoo_ticker_candidates(self, sym_u: str) -> list[tuple[str, str]]:
        """Return `[(yahoo_symbol, suffix_used), ...]` for US or TW (auto-discovering `.TW` vs `.TWO`)."""
        if self.market != "TW":
            return [(sym_u, "")]
        if sym_u.endswith(".TW"):
            return [(sym_u, ".TW")]
        if sym_u.endswith(".TWO"):
            return [(sym_u, ".TWO")]
        with self._cache_lock:
            cached_sfx = self._tw_yahoo_suffix_cache.get(sym_u)
        if cached_sfx:
            return [(f"{sym_u}{cached_sfx}", cached_sfx)]
        if sym_u in _KNOWN_TW_OTC_SYMBOLS:
            return [(f"{sym_u}.TWO", ".TWO"), (f"{sym_u}.TW", ".TW")]
        return [(f"{sym_u}.TW", ".TW"), (f"{sym_u}.TWO", ".TWO")]

    def _fallback_quote(self, symbol: str) -> Quote:
        from ..engine.etf_themes import (
            ETF_CONSTITUENT_FALLBACK_QUOTES,
            TW_ETF_CONSTITUENT_FALLBACK_QUOTES,
        )

        sym = symbol.upper().strip()
        if self.market == "TW":
            meta = (
                TW_WATCHLIST_CATALOG.get(sym)
                or TW_ETF_CONSTITUENT_FALLBACK_QUOTES.get(sym)
                or {
                    "price": 100.0,
                    "high_52w": 120.0,
                    "low_52w": 80.0,
                }
            )
        else:
            meta = (
                WATCHLIST_CATALOG.get(sym)
                or ETF_CONSTITUENT_FALLBACK_QUOTES.get(sym)
                or {
                    "price": 100.0,
                    "high_52w": 120.0,
                    "low_52w": 80.0,
                }
            )
        price = float(meta["price"])
        high_52w = float(meta["high_52w"])
        low_52w = float(meta["low_52w"])
        prev_close = round(price * 0.996, 2)
        change_pct = round(((price - prev_close) / prev_close) * 100.0, 2)
        drawdown_pct = round(((price - high_52w) / high_52w) * 100.0, 2) if high_52w > 0 else 0.0
        return Quote(
            symbol=sym,
            price=round(price, 2),
            prev_close=prev_close,
            change_pct=change_pct,
            high_52w=round(high_52w, 2),
            low_52w=round(low_52w, 2),
            drawdown_pct=drawdown_pct,
            timestamp=datetime.now(timezone.utc).isoformat(),
            source="snapshot",
            is_override=False,
            is_stale=True,
            high_52w_is_live=False,
        )

    def schedule_background_refresh(self, symbol: str) -> None:
        """R2-P1-1: Non-blocking throttled Yahoo 52W cache warm-up (at most once per 120s per symbol)."""
        if not self.enable_live_yahoo:
            return
        sym = symbol.upper().strip()
        now_m = time.monotonic()
        with self._yahoo_cb_lock:
            if now_m < self._yahoo_circuit_open_until_mono:
                return
            last_m = self._bg_refresh_last_mono.get(sym, 0.0)
            if (now_m - last_m) < 120.0:
                return
            self._bg_refresh_last_mono[sym] = now_m

        def _warm() -> None:
            try:
                self.get_raw_quote_no_override(sym)
            except Exception:
                pass

        try:
            self._bg_refresh_executor.submit(_warm)
        except Exception:
            pass

    def _cache_live_quote(self, sym: str, q: Quote) -> None:
        """P2-5: Write BOTH `_last_live_quotes` and `_quote_cache` atomically so K-bar fetches never
        leave `_last_live_quotes` empty or stale behind `_quote_cache`!
        """
        now_ts = time.time()
        with self._cache_lock:
            self._last_live_quotes[sym] = (now_ts, q)
            self._quote_cache[sym] = (now_ts, q)

    @staticmethod
    def _parse_yahoo_bars(result: dict[str, Any], mkt_tz: Any) -> list[KBar]:
        """Parse Yahoo chart `indicators.quote[0]` OHLCV (split-adjusted, NOT dividend-adjusted `adjclose`)."""
        timestamps = result.get("timestamp") or []
        quote_block = (result.get("indicators", {}).get("quote") or [{}])[0]
        opens = quote_block.get("open") or []
        highs = quote_block.get("high") or []
        lows = quote_block.get("low") or []
        closes = quote_block.get("close") or []
        volumes = quote_block.get("volume") or []
        kbars: list[KBar] = []
        for i, ts in enumerate(timestamps):
            o = opens[i] if i < len(opens) else None
            h = highs[i] if i < len(highs) else None
            l = lows[i] if i < len(lows) else None
            c = closes[i] if i < len(closes) else None
            v = volumes[i] if i < len(volumes) else 0
            if None in (o, h, l, c):
                continue
            fo, fh, fl, fc = float(o), float(h), float(l), float(c)
            if not all(math.isfinite(x) and x > 0 for x in (fo, fh, fl, fc)):
                continue
            dt_str = datetime.fromtimestamp(int(ts), tz=mkt_tz).strftime("%Y-%m-%d")
            ro, rh, rl, rc = round(fo, 2), round(fh, 2), round(fl, 2), round(fc, 2)
            kbars.append(
                KBar(
                    time=dt_str,
                    open=ro,
                    high=max(rh, ro, rc),
                    low=min(rl, ro, rc),
                    close=rc,
                    volume=max(int(v or 0), 0),
                )
            )
        return kbars

    @staticmethod
    def _parse_yahoo_splits(result: dict[str, Any], mkt_tz: Any) -> list[tuple[str, float]]:
        raw_splits = (result.get("events") or {}).get("splits") or {}
        parsed_splits: list[tuple[str, float]] = []
        if isinstance(raw_splits, dict):
            for _k, ev in raw_splits.items():
                if not isinstance(ev, dict):
                    continue
                try:
                    s_ts = int(ev.get("date") or 0)
                    num = float(ev.get("numerator") or 0.0)
                    den = float(ev.get("denominator") or 0.0)
                except Exception:
                    continue
                if s_ts <= 0 or not (math.isfinite(num) and math.isfinite(den) and num > 0 and den > 0):
                    continue
                ratio = num / den
                if abs(ratio - 1.0) > 1e-6:
                    s_date = datetime.fromtimestamp(s_ts, tz=mkt_tz).strftime("%Y-%m-%d")
                    parsed_splits.append((s_date, ratio))
        parsed_splits.sort(key=lambda x: x[0])
        return parsed_splits

    def _fetch_yahoo_quote(
        self, symbol: str, *, check_et_date: str = "", ignore_circuit_breaker: bool = False
    ) -> Optional[Quote]:
        if not self.enable_live_yahoo:
            return None
        sym_u = symbol.upper().strip()
        now_m = time.monotonic()
        if not ignore_circuit_breaker:
            with self._yahoo_cb_lock:
                if now_m < self._yahoo_circuit_open_until_mono:
                    return None
        try:
            import httpx

            # P3-6 & R2-P2-3: Request 2y daily bars + split events so 1Y charts have full MA60 warmup
            # and post-creation stock splits adjust `base_prices` accurately while 52W stats stay strictly 1Y!
            params = {
                "range": "2y",
                "interval": "1d",
                "includePrePost": "false" if self.market == "TW" else "true",
                "events": "split",
            }
            headers = {
                "User-Agent": "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36"
            }
            timeout = httpx.Timeout(connect=2.0, read=3.0, write=2.0, pool=2.0)
            payload = None
            matched_suffix = ""
            saw_outage_error = False
            saw_not_found = False
            for yahoo_sym, sfx in self._yahoo_ticker_candidates(sym_u):
                safe_sym = urllib.parse.quote(yahoo_sym, safe=".-")
                for host_idx, host in self._ordered_yahoo_hosts():
                    url = f"https://{host}/v8/finance/chart/{safe_sym}"
                    try:
                        resp = httpx.get(url, params=params, headers=headers, timeout=timeout)
                        if resp.status_code == 200:
                            candidate = resp.json()
                            res0 = (candidate.get("chart", {}).get("result") or [None])[0]
                            if res0:
                                self._preferred_yahoo_idx = host_idx
                                payload = candidate
                                matched_suffix = sfx
                                break
                            # 200 with empty chart result = unknown/delisted symbol, NOT a Yahoo outage!
                            saw_not_found = True
                            continue
                        # R2-P3-2: Only count 429 / 5xx as outage errors (NEVER 400/404 bad ticker lookups!)
                        if resp.status_code == 429 or resp.status_code >= 500:
                            saw_outage_error = True
                            continue
                        # 400/404 unknown ticker -> stop trying second host for this suffix (try next suffix if TW)
                        saw_not_found = True
                        break
                    except (httpx.TimeoutException, httpx.TransportError):
                        saw_outage_error = True
                        continue
                    except Exception:
                        continue
                if payload is not None:
                    break
            if payload is not None and matched_suffix and self.market == "TW":
                with self._cache_lock:
                    self._tw_yahoo_suffix_cache[sym_u] = matched_suffix
            if payload is None:
                if saw_not_found and not saw_outage_error:
                    # P3-5 / R4-P2-1: Remember confirmed 400/404 / empty symbols (Yahoo reachable, ticker unknown/delisted!)
                    with self._cache_lock:
                        self._kbar_fail_until[sym_u] = time.monotonic() + 120.0
                        self._not_found_symbols[sym_u] = time.monotonic()
                elif saw_outage_error:
                    with self._cache_lock:
                        self._kbar_fail_until[sym_u] = time.monotonic() + 30.0
                    with self._yahoo_cb_lock:
                        self._yahoo_fail_streak += 1
                        if self._yahoo_fail_streak >= 4:
                            self._yahoo_circuit_open_until_mono = time.monotonic() + 30.0
                            logger.warning(
                                "Yahoo Finance outage errors reached %d in a row; opening 30s circuit breaker",
                                self._yahoo_fail_streak,
                            )
                return None
            with self._yahoo_cb_lock:
                self._yahoo_fail_streak = 0
                self._yahoo_circuit_open_until_mono = 0.0
            result = (payload.get("chart", {}).get("result") or [None])[0]
            if not result:
                with self._cache_lock:
                    self._kbar_fail_until[sym_u] = time.monotonic() + 120.0
                    self._not_found_symbols[sym_u] = time.monotonic()
                return None

            mkt_tz = self._market_tz()
            kbars = self._parse_yahoo_bars(result, mkt_tz)

            if not kbars:
                with self._cache_lock:
                    self._kbar_fail_until[sym_u] = time.monotonic() + 120.0
                return None

            # Deduplicate any duplicate dates (keep latest) and retain up to 450 bars (~2Y for 1Y + MA60 warmup!)
            dedup: dict[str, KBar] = {}
            for bar in kbars[-450:]:
                dedup[bar.time] = bar
            clean_bars = [dedup[k] for k in sorted(dedup.keys())]
            if not clean_bars:
                return None

            # P3-6: Strictly restrict 52-week high/low to trailing 1 year (NEVER 2-year-old peaks!)
            cutoff_1y = (datetime.now(mkt_tz).date() - timedelta(days=366)).isoformat()
            bars_1y = [b for b in clean_bars if b.time >= cutoff_1y] or clean_bars[-252:]
            valid_closes_1y = [b.close for b in bars_1y]
            valid_highs_1y = [b.high for b in bars_1y]
            valid_lows_1y = [b.low for b in bars_1y]

            meta = result.get("meta") or {}
            price = float(meta.get("regularMarketPrice") or valid_closes_1y[-1])
            prev_close = (
                float(meta.get("chartPreviousClose") or valid_closes_1y[-2])
                if len(valid_closes_1y) >= 2
                else price
            )
            if len(valid_closes_1y) >= 2:
                prev_close = valid_closes_1y[-2]
            high_52w = max(valid_highs_1y + [price])
            low_52w = min(valid_lows_1y + [price])
            change_pct = (
                round(((price - prev_close) / prev_close) * 100.0, 2) if prev_close > 0 else 0.0
            )
            drawdown_pct = (
                round(((price - high_52w) / high_52w) * 100.0, 2) if high_52w > 0 else 0.0
            )

            # Extract Pre/Post extended-hours market price when Yahoo provides it
            ext_price: Optional[float] = None
            ext_chg: Optional[float] = None
            ext_sess: Optional[str] = None
            pre_p = meta.get("preMarketPrice")
            post_p = meta.get("postMarketPrice")
            if pre_p and float(pre_p) > 0:
                ext_price = round(float(pre_p), 2)
                ext_chg = round(((ext_price - price) / price) * 100.0, 2) if price > 0 else 0.0
                ext_sess = "pre"
            elif post_p and float(post_p) > 0:
                ext_price = round(float(post_p), 2)
                ext_chg = round(((ext_price - price) / price) * 100.0, 2) if price > 0 else 0.0
                ext_sess = "post"

            # R2-P2-3 / R3-P2-1: Parse Yahoo split events (`events.splits`) and MERGE (never overwrite old >2y splits!)
            parsed_splits = self._parse_yahoo_splits(result, mkt_tz)

            # R4-P2-1 & R4-P2-2: Separate WHEN Yahoo answered successfully (`sync_et_date`) from the stock's
            # own market quote timestamp (`quote_ts_iso` from `meta.regularMarketTime`)!
            # - A halted/acquired/delisted stock whose last bar stopped advancing still completes today's check.
            # - The returned Quote keeps its true market timestamp so stale pre-split quotes never get today's date!
            sync_candidates: list[str] = []
            quote_ts_iso = datetime.now(timezone.utc).isoformat()
            has_rmt = False
            rmt_raw = meta.get("regularMarketTime")
            if rmt_raw:
                try:
                    rmt_ts = int(rmt_raw)
                    if rmt_ts > 0:
                        rmt_dt = datetime.fromtimestamp(rmt_ts, tz=timezone.utc)
                        quote_ts_iso = rmt_dt.isoformat()
                        sync_candidates.append(self._effective_market_date(rmt_dt))
                        has_rmt = True
                except Exception:
                    pass
            if clean_bars:
                sync_candidates.append(clean_bars[-1].time)
            checked_day = (check_et_date or "").strip() or self._effective_market_date()
            if checked_day:
                sync_candidates.append(checked_day)
            sync_et_date = max(sync_candidates) if sync_candidates else self._effective_market_date()

            latest_split_date = parsed_splits[-1][0] if parsed_splits else ""
            quote_obj = Quote(
                symbol=sym_u,
                price=round(price, 2),
                prev_close=round(prev_close, 2),
                change_pct=change_pct,
                high_52w=round(high_52w, 2),
                low_52w=round(low_52w, 2),
                drawdown_pct=drawdown_pct,
                timestamp=quote_ts_iso,
                source="yahoo",
                is_override=False,
                extended_price=ext_price,
                extended_change_pct=ext_chg,
                extended_session=ext_sess,
                extended_hours_supported=bool(ext_price and ext_price > 0),
                rth_session_ready=has_rmt,
                split_adjusted_through_date=latest_split_date,
            )

            with self._cache_lock:
                self._kbar_cache[sym_u] = (time.time(), clean_bars)
                self._kbar_fail_until.pop(sym_u, None)
                self._not_found_symbols.pop(sym_u, None)
            # R4-P3-4: Cache the live quote FIRST, and only write SQLite when splits or sync date actually changed!
            self._cache_live_quote(sym_u, quote_obj)
            merged_splits, needs_db_write = self._merge_splits_in_memory(
                sym_u, parsed_splits, sync_et_date, from_yahoo=True
            )
            if needs_db_write and self._split_store is not None:
                try:
                    eff_sync_to_save = self._split_sync_dates.get(sym_u, sync_et_date)
                    self._split_store.merge_stock_splits(sym_u, parsed_splits, eff_sync_to_save)
                    with self._cache_lock:
                        self._persisted_split_state[sym_u] = (
                            tuple(merged_splits),
                            eff_sync_to_save,
                        )
                except Exception as db_exc:
                    logger.warning("Failed persisting stock splits for %s: %s", sym_u, db_exc)

            return quote_obj
        except Exception:
            return None

    def get_raw_quote_no_override(self, symbol: str) -> Quote:
        """Return base market quote IGNORING any Paper simulated price overrides (safe for live 52W stats!)."""
        sym = symbol.upper().strip()
        now = time.time()
        cached = self._quote_cache.get(sym)
        if cached and (now - cached[0]) < self.cache_ttl_sec:
            return cached[1]
        fetched = self._fetch_yahoo_quote(sym)
        done_ts = time.time()
        if fetched is not None:
            self._cache_live_quote(sym, fetched)
            return fetched
        last_live = self._last_live_quotes.get(sym)
        if last_live is not None:
            base_quote = last_live[1].model_copy(update={"is_stale": True})
            retry_ts = done_ts - max(self.cache_ttl_sec - 15, 0)
            self._quote_cache[sym] = (retry_ts, base_quote)
            logger.warning(
                "Yahoo quote fetch failed for %s; retaining last live quote $%.2f (marked stale)",
                sym,
                base_quote.price,
            )
            return base_quote
        base_quote = self._fallback_quote(sym)
        retry_ts = done_ts - max(self.cache_ttl_sec - 15, 0) if self.enable_live_yahoo else done_ts
        self._quote_cache[sym] = (retry_ts, base_quote)
        return base_quote

    def _apply_override_to_quote(self, sym: str, base_quote: Quote) -> Quote:
        if self.allow_overrides and sym in self._price_overrides:
            ov = self._price_overrides[sym]
            high_52w = max(base_quote.high_52w, ov)
            low_52w = min(base_quote.low_52w, ov)
            prev = base_quote.price or ov
            chg = round(((ov - prev) / prev) * 100.0, 2) if prev > 0 else 0.0
            dd = round(((ov - high_52w) / high_52w) * 100.0, 2) if high_52w > 0 else 0.0
            return Quote(
                symbol=sym,
                price=ov,
                prev_close=base_quote.price,
                change_pct=chg,
                high_52w=round(high_52w, 2),
                low_52w=round(low_52w, 2),
                drawdown_pct=dd,
                timestamp=datetime.now(timezone.utc).isoformat(),
                source="simulated_tick",
                is_override=True,
            )
        return base_quote

    def get_quote(self, symbol: str) -> Quote:
        sym = symbol.upper().strip()
        return self._apply_override_to_quote(sym, self.get_raw_quote_no_override(sym))

    def get_cached_raw_quote_with_age_no_override(
        self, symbol: str
    ) -> tuple[Optional[Quote], Optional[float]]:
        """P2-2: Zero-network, override-immune real cached quote plus wall-clock age in seconds.
        Returns `(None, None)` when only static placeholder fallback exists.
        Uses true last-live timestamp when a stale retry entry is cached so retry backoff timestamps
        never masquerade as fresh quotes!
        """
        sym = symbol.upper().strip()
        now_t = time.time()
        cached = self._quote_cache.get(sym)
        if cached is not None:
            ts_c, q_c = cached
            if q_c.price > 0 and not q_c.is_override and q_c.source in ("shioaji_us", "shioaji_tw", "yahoo"):
                eff_ts = ts_c
                if q_c.is_stale and sym in self._last_live_quotes:
                    eff_ts = min(eff_ts, float(self._last_live_quotes[sym][0]))
                age_s = max(now_t - eff_ts, 0.0)
                if age_s > 900.0 and not q_c.is_stale:
                    q_c = q_c.model_copy(update={"is_stale": True})
                return q_c, age_s
        last_live = self._last_live_quotes.get(sym)
        if last_live is not None:
            ts_l, q_l = last_live
            if q_l.price > 0 and not q_l.is_override and q_l.source in ("shioaji_us", "shioaji_tw", "yahoo"):
                return q_l.model_copy(update={"is_stale": True}), max(now_t - ts_l, 0.0)
        return None, None

    def get_cached_raw_quote_no_override(self, symbol: str, max_52w_age_sec: float = 86400.0) -> Quote:
        """R1-P2-5 & R3-P3-3: Non-blocking, override-immune base quote lookup for live Shioaji 52W enrichment
        (ZERO network I/O!). Marks cached 52W data older than 24h as `high_52w_is_live=False` so splits/new highs refresh!
        """
        sym = symbol.upper().strip()
        now_t = time.time()
        cached = self._quote_cache.get(sym)
        if cached is not None:
            ts_c, q_c = cached
            if q_c.high_52w_is_live and (now_t - ts_c) > max_52w_age_sec:
                return q_c.model_copy(update={"high_52w_is_live": False})
            return q_c
        if sym in self._last_live_quotes:
            ts_l, q_l = self._last_live_quotes[sym]
            expired_52w = (now_t - ts_l) > max_52w_age_sec
            return q_l.model_copy(
                update={
                    "is_stale": True,
                    "high_52w_is_live": bool(q_l.high_52w_is_live and not expired_52w),
                }
            )
        return self._fallback_quote(sym)

    def get_cached_or_fallback_quote(self, symbol: str) -> Quote:
        """Non-blocking quote lookup: returns override -> cached -> last_live -> static fallback (ZERO network I/O!)."""
        sym = symbol.upper().strip()
        cached = self._quote_cache.get(sym)
        if cached is not None:
            base_quote = cached[1]
        elif sym in self._last_live_quotes:
            base_quote = self._last_live_quotes[sym][1].model_copy(update={"is_stale": True})
        else:
            base_quote = self._fallback_quote(sym)
        return self._apply_override_to_quote(sym, base_quote)

    def prefetch_quotes(self, symbols: list[str], budget_sec: float = 5.0) -> None:
        """P2-10: Parallel bounded quote warm-up so 30 ETF theme symbols NEVER serialize past HTTP read timeout!"""
        now = time.time()
        to_fetch = []
        seen: set[str] = set()
        for raw in symbols:
            sym = raw.upper().strip()
            if not sym or sym in seen:
                continue
            seen.add(sym)
            cached = self._quote_cache.get(sym)
            if cached and (now - cached[0]) < self.cache_ttl_sec:
                continue
            to_fetch.append(sym)
        if not to_fetch:
            return
        if not self.enable_live_yahoo:
            for sym in to_fetch:
                self.get_raw_quote_no_override(sym)
            return
        ex = ThreadPoolExecutor(max_workers=min(8, len(to_fetch)), thread_name_prefix="md-prefetch")
        try:
            futs = [ex.submit(self.get_raw_quote_no_override, sym) for sym in to_fetch]
            cf_wait(futs, timeout=max(float(budget_sec), 0.5))
        finally:
            ex.shutdown(wait=False)

    def _synthetic_kbars(
        self, symbol: str, days: int = 120, *, no_network: bool = False
    ) -> list[KBar]:
        """Generate a realistic, deterministic OHLC series ending at the current quote price."""
        quote = self.get_cached_or_fallback_quote(symbol) if no_network else self.get_quote(symbol)
        target_end = quote.price
        peak = max(quote.high_52w, target_end * 1.05)
        trough = min(quote.low_52w, target_end * 0.85)
        seed = int(hashlib.sha256(symbol.encode()).hexdigest()[:8], 16)

        # Build backward-anchored smooth swing curve peaking ~40 bars ago and ending at target_end
        bars: list[KBar] = []
        today = datetime.now(timezone.utc).date()
        trading_days = []
        cursor = today
        while len(trading_days) < days:
            if cursor.weekday() < 5:
                trading_days.append(cursor)
            cursor -= timedelta(days=1)
        trading_days.reverse()

        prices: list[float] = []
        peak_idx = int(days * 0.62)
        for i in range(days):
            if i <= peak_idx:
                t = i / max(peak_idx, 1)
                base = trough + (peak - trough) * (0.25 + 0.75 * math.sin(t * math.pi / 2))
            else:
                t = (i - peak_idx) / max(days - 1 - peak_idx, 1)
                base = peak + (target_end - peak) * t
            wave = math.sin(i * 0.42 + (seed % 17)) * (peak - trough) * 0.055
            jitter = math.cos(i * 1.13 + (seed % 31)) * (peak - trough) * 0.025
            val = max(base + wave + jitter, trough * 0.92)
            prices.append(val)

        # Smoothly pin final close to target_end
        diff = target_end - prices[-1]
        for i in range(days):
            prices[i] = max(round(prices[i] + diff * ((i / max(days - 1, 1)) ** 2), 2), 0.5)
        prices[-1] = round(target_end, 2)

        for i, d in enumerate(trading_days):
            close_p = prices[i]
            open_p = prices[i - 1] if i > 0 else round(close_p * 0.995, 2)
            spread = max(abs(close_p - open_p) * 0.6, close_p * 0.008)
            high_p = round(max(open_p, close_p) + spread, 2)
            low_p = round(max(min(open_p, close_p) - spread, 0.1), 2)
            vol = int(2_000_000 + abs(math.sin(i + seed)) * 6_500_000)
            bars.append(
                KBar(
                    time=d.isoformat(),
                    open=round(open_p, 2),
                    high=high_p,
                    low=low_p,
                    close=round(close_p, 2),
                    volume=vol,
                )
            )
        return bars

    def _apply_override_to_bars(self, sym: str, bars: list[KBar]) -> list[KBar]:
        if self.allow_overrides and sym in self._price_overrides and bars:
            ov = round(float(self._price_overrides[sym]), 2)
            last = bars[-1]
            bars[-1] = KBar(
                time=last.time,
                open=last.open,
                high=round(max(last.high, ov), 2),
                low=round(min(last.low, ov), 2),
                close=ov,
                volume=last.volume,
            )
        return bars

    def get_cached_kbars_no_network(
        self, symbol: str, days: int = 120, *, apply_override: bool = True
    ) -> tuple[list[KBar], str]:
        """P2-6: Zero-network read of `<24h` cached real Yahoo K-bars (used when a refresh times out!)."""
        sym = symbol.upper().strip()
        days_clamped = max(int(days), 1)
        with self._cache_lock:
            cached = self._kbar_cache.get(sym)
        if cached and cached[1] and (time.time() - cached[0]) < 86400:
            bars = list(cached[1][-days_clamped:])
            if apply_override:
                bars = self._apply_override_to_bars(sym, bars)
            return bars, "yahoo"
        return [], "unavailable"

    def is_symbol_not_found(self, symbol: str) -> bool:
        """R4-P2-1: True when Yahoo was reachable and confirmed this symbol returned 404 / empty result."""
        sym = symbol.upper().strip()
        with self._cache_lock:
            return sym in self._not_found_symbols

    def is_yahoo_in_cooldown(self, symbol: str) -> bool:
        """R4-P3-2: True when per-symbol failure cache or shared Yahoo circuit breaker is currently active."""
        sym = symbol.upper().strip()
        now_m = time.monotonic()
        with self._cache_lock:
            if now_m < self._kbar_fail_until.get(sym, 0.0):
                return True
        with self._yahoo_cb_lock:
            if now_m < self._yahoo_circuit_open_until_mono:
                return True
        return False

    def get_latest_yahoo_quote_no_network(self, symbol: str) -> Optional[Quote]:
        """R4-P2-2: Return latest real Yahoo quote from RAM cache (ignoring overrides & static fallbacks)."""
        sym = symbol.upper().strip()
        with self._cache_lock:
            entry = self._last_live_quotes.get(sym) or self._quote_cache.get(sym)
        if entry is None:
            return None
        q = entry[1]
        if q.source == "yahoo" and math.isfinite(q.price) and q.price > 0:
            return q
        return None

    def get_cached_kbar_on_or_before(
        self, symbol: str, et_date: str, *, max_gap_days: int = 7
    ) -> Optional[KBar]:
        """R4-P2-2: Zero-network lookup of the Yahoo K-bar on `et_date` (or nearest prior within `max_gap_days`)."""
        sym = symbol.upper().strip()
        target = (et_date or "").strip()
        if not sym or not target:
            return None
        with self._cache_lock:
            cached = self._kbar_cache.get(sym)
        if not cached or not cached[1]:
            return None
        bars = cached[1]
        exact = next((b for b in bars if b.time == target), None)
        if exact is not None:
            return exact
        prior = [b for b in bars if b.time <= target]
        if not prior:
            return None
        cand = prior[-1]
        try:
            gap = (date.fromisoformat(target) - date.fromisoformat(cand.time)).days
            if 0 <= gap <= max_gap_days:
                return cand
        except Exception:
            pass
        return None

    def get_split_factor_checked(
        self,
        symbol: str,
        since_et_date: str,
        *,
        required_et_date: str = "",
        until_et_date: str = "",
        require_verified: bool = True,
    ) -> tuple[float, bool]:
        """R2-P2-3 / R3-P2-1 / R4-P2-2: Return `(cumulative_split_factor, is_verified)` for splits in
        `(since_et_date, until_et_date]` (or all splits `> since_et_date` when `until_et_date == ""`).
        - Reads merged in-memory + persistent SQLite split history (never loses splits >2y old!).
        - Missing `since_et_date` or missing/stale `synced_et_date < target_check_d` (when `since < target_check_d`)
          returns `is_verified=False` so callers hold NAV as unverified and BLOCK weight rebases!
        """
        sym = symbol.upper().strip()
        since = (since_et_date or "").strip()
        if not sym:
            return 1.0, True
        if not since:
            return 1.0, False
        req_d = (required_et_date or "").strip() or self._effective_market_date()
        until_d = (until_et_date or "").strip()
        # R6-P2-1: Verify split sync against `min(until_d, req_d)` (the earlier of quote date & RTH open date)
        # while still using `until_d` to select splits `(since, until_d]`, so normal 04:00-09:29 ET pre-market
        # quotes never stall waiting for Yahoo's 09:30 ET rollover!
        target_check_d = min(until_d, req_d) if until_d else req_d

        with self._cache_lock:
            entry = self._split_cache.get(sym)
            synced_d = self._split_sync_dates.get(sym, "")

        # Lazy-read persisted DB splits if memory is missing or stale (e.g. synced by another account's provider!)
        if (entry is None or not synced_d or synced_d < target_check_d) and self._split_store is not None:
            try:
                db_splits, db_sync = self._split_store.get_stock_splits(sym)
                if db_splits or db_sync:
                    self._merge_splits_in_memory(sym, db_splits, db_sync)
                    with self._cache_lock:
                        self._persisted_split_state[sym] = (
                            tuple(sorted(db_splits)),
                            db_sync,
                        )
                        entry = self._split_cache.get(sym)
                        synced_d = self._split_sync_dates.get(sym, "")
            except Exception:
                pass

        # Backwards-compat for tests writing directly into `_split_cache[sym] = (ts, splits)`
        if entry is not None and not synced_d:
            try:
                synced_d = self._effective_market_date(datetime.fromtimestamp(entry[0], tz=timezone.utc))
            except Exception:
                synced_d = ""

        factor = 1.0
        if entry is not None:
            for s_date, ratio in entry[1]:
                if (
                    s_date > since
                    and (not until_d or s_date <= until_d)
                    and math.isfinite(ratio)
                    and ratio > 0
                ):
                    factor *= ratio

        if since >= target_check_d:
            verified = True
        elif synced_d and synced_d >= target_check_d:
            verified = True
        elif not require_verified:
            verified = True
        else:
            verified = False
        return factor, verified

    def ensure_splits_synced_bounded(
        self,
        symbols: list[str],
        required_et_date: str,
        *,
        budget_sec: float = 3.5,
        force_refetch: bool = False,
    ) -> None:
        """R3-P2-1 / R4-P2-2: Bounded parallel Yahoo split sync.
        When `force_refetch=True` (always used before a weight rebase!), refetches Yahoo even if the symbol
        was already checked earlier today so late-published ex-date splits are never missed!
        """
        if not self.enable_live_yahoo or not symbols:
            return
        req_d = (required_et_date or "").strip() or self._effective_market_date()
        now_m = time.monotonic()
        to_sync: list[str] = []
        seen: set[str] = set()
        for raw in symbols:
            sym = raw.upper().strip()
            if not sym or sym in seen:
                continue
            seen.add(sym)
            if not force_refetch:
                with self._cache_lock:
                    synced_d = self._split_sync_dates.get(sym, "")
                    fail_until = self._kbar_fail_until.get(sym, 0.0)
                if synced_d and synced_d >= req_d:
                    continue
                if now_m < fail_until:
                    continue
            to_sync.append(sym)
        if not to_sync:
            return

        def _sync_one(sym: str) -> None:
            self._fetch_yahoo_quote(
                sym, check_et_date=req_d, ignore_circuit_breaker=force_refetch
            )

        ex = ThreadPoolExecutor(max_workers=min(6, len(to_sync)), thread_name_prefix="split-sync")
        try:
            futs = [ex.submit(_sync_one, sym) for sym in to_sync]
            cf_wait(futs, timeout=max(float(budget_sec), 0.2))
        finally:
            ex.shutdown(wait=False)

    def schedule_background_split_sync(
        self, symbols: list[str], required_et_date: str, *, need_quote_cache: bool = False
    ) -> None:
        """Non-blocking throttled background split self-recovery for live dashboard reads (NEVER stalls HTTP!)."""
        if not self.enable_live_yahoo or not symbols:
            return
        req_d = (required_et_date or "").strip() or self._effective_market_date()
        now_m = time.monotonic()
        for raw in symbols:
            sym = raw.upper().strip()
            if not sym:
                continue
            with self._cache_lock:
                synced_d = self._split_sync_dates.get(sym, "")
                fail_until = self._kbar_fail_until.get(sym, 0.0)
            has_q = (not need_quote_cache) or (self.get_latest_yahoo_quote_no_network(sym) is not None)
            if (synced_d and synced_d >= req_d and has_q) or now_m < fail_until:
                continue
            last_bg = self._bg_refresh_last_mono.get(f"split:{sym}", 0.0)
            if (now_m - last_bg) < 60.0:
                continue
            self._bg_refresh_last_mono[f"split:{sym}"] = now_m
            try:
                self._bg_refresh_executor.submit(self._bg_fetch_split_one, sym, req_d)
            except Exception:
                pass

    def _bg_fetch_split_one(self, sym: str, req_d: str = "") -> None:
        try:
            self._fetch_yahoo_quote(sym, check_et_date=req_d)
        except Exception:
            pass

    def get_simulated_kbars_direct(
        self, symbol: str, days: int = 120, *, apply_override: bool = True
    ) -> list[KBar]:
        """P2-6 / R2-P2-1: Directly generate deterministic simulated K-bars with ZERO network I/O."""
        sym = symbol.upper().strip()
        bars = self._synthetic_kbars(sym, days=max(int(days), 1), no_network=True)
        if apply_override:
            bars = self._apply_override_to_bars(sym, bars)
        return bars

    def get_kbars_with_source(
        self,
        symbol: str,
        days: int = 120,
        *,
        allow_synthetic_fallback: bool = True,
        apply_override: bool = True,
        check_et_date: str = "",
    ) -> tuple[list[KBar], str]:
        """Return `(bars, source)` where `source` is `'yahoo'`, `'simulated'`, or `'unavailable'`.
        - P2-5: Writes both `_last_live_quotes` and `_quote_cache` via `_cache_live_quote()`.
        - P3-5: Honors per-symbol negative failure cache (`_kbar_fail_until`) so 404 tickers never hammer Yahoo.
        - P2-6: Reuses real cached Yahoo bars up to 24h old on transient blips; never fabricates when `allow_synthetic_fallback=False`.
        - R3-P3-3: Synthetic fallback ALWAYS uses `no_network=True` so a failed fetch NEVER contacts Yahoo twice!
        - R4-P3-1: Rollover split refetches are strictly capped to at most once per symbol per 60 seconds!
        """
        sym = symbol.upper().strip()
        days_clamped = max(int(days), 1)
        fresh_ttl = max(self.cache_ttl_sec * 10, 300)
        now = time.time()
        now_m = time.monotonic()
        eff_today = (check_et_date or "").strip() or self._effective_market_date()
        with self._cache_lock:
            cached = self._kbar_cache.get(sym)
            fail_until = self._kbar_fail_until.get(sym, 0.0)
            synced_d = self._split_sync_dates.get(sym, "")
            last_chk = self._split_last_check_mono.get(sym, 0.0)
        needs_split_rollover = bool(
            cached and synced_d and synced_d < eff_today and (now_m - last_chk) >= 60.0
        )
        if (
            (not cached or (now - cached[0]) >= fresh_ttl or needs_split_rollover)
            and self.enable_live_yahoo
            and now_m >= fail_until
        ):
            self._fetch_yahoo_quote(sym, check_et_date=eff_today)
            with self._cache_lock:
                cached = self._kbar_cache.get(sym)

        bars: list[KBar] = []
        source = "unavailable"
        if cached and cached[1] and (time.time() - cached[0]) < 86400:
            bars = list(cached[1][-days_clamped:])
            source = "yahoo"
        elif allow_synthetic_fallback:
            bars = self._synthetic_kbars(sym, days=days_clamped, no_network=True)
            source = "simulated"
        else:
            return [], "unavailable"

        if apply_override:
            bars = self._apply_override_to_bars(sym, bars)
        return bars, source

    def get_kbars(self, symbol: str, days: int = 120) -> list[KBar]:
        bars, _ = self.get_kbars_with_source(symbol, days=days, allow_synthetic_fallback=True)
        return bars


class PaperBroker(BrokerAdapter):
    """Local paper trading broker simulating SinoPac US sub-brokerage or Taiwan stock rules."""

    broker_type: BrokerType = "paper"

    def __init__(
        self,
        market_data: MarketDataProvider,
        fee_rate: float = 0.0008,
        market: MarketType = "US",
        tw_fee_discount: float = 0.2,
        tw_odd_lot_min_fee_twd: float = 1.0,
        tw_common_lot_min_fee_twd: float = 20.0,
        tw_stock_tax_rate_pct: float = 0.3,
        tw_etf_tax_rate_pct: float = 0.1,
    ) -> None:
        self.market_data = market_data
        self.market: MarketType = market
        self.broker_type: BrokerType = "paper_tw" if market == "TW" else "paper"
        self.fee_rate = fee_rate
        self.tw_fee_discount = tw_fee_discount
        self.tw_odd_lot_min_fee_twd = tw_odd_lot_min_fee_twd
        self.tw_common_lot_min_fee_twd = tw_common_lot_min_fee_twd
        self.tw_stock_tax_rate_pct = tw_stock_tax_rate_pct
        self.tw_etf_tax_rate_pct = tw_etf_tax_rate_pct
        self._connected = True
        self._resting_orders: dict[str, BrokerOrderRequest] = {}
        self._cancelled_ids: dict[str, BrokerOrderRequest] = {}
        self._resting_order_dates: dict[str, str] = {}

    def _current_et_session(self):
        return get_market_session(self.market)

    def _effective_trading_date(self, sess) -> str:
        """P2-1: Off-hours DAY/ROD/ATC orders target the NEXT trading session rather than expiring before open."""
        return target_trading_date_for_session(sess, self.market)

    def _calc_paper_fee(
        self,
        action: Literal["BUY", "SELL"],
        quantity: int,
        unit_price: float,
        symbol: str,
    ) -> float:
        if self.market == "TW":
            fb = compute_tw_order_fees(
                action=action,
                quantity=quantity,
                unit_price=unit_price,
                symbol=symbol,
                tw_fee_discount=self.tw_fee_discount,
                tw_odd_lot_min_fee_twd=self.tw_odd_lot_min_fee_twd,
                tw_common_lot_min_fee_twd=self.tw_common_lot_min_fee_twd,
                tw_stock_tax_rate_pct=self.tw_stock_tax_rate_pct,
                tw_etf_tax_rate_pct=self.tw_etf_tax_rate_pct,
                actual_order_lot="IntradayOdd" if quantity < 1000 else "Common",
            )
            return fb.total_fees_usd
        return round(round(unit_price * quantity, 2) * self.fee_rate, 2)

    def connect(self) -> BrokerConnectionStatus:
        self._connected = True
        return self.get_status()

    def disconnect(self) -> None:
        self._connected = False

    def get_status(self) -> BrokerConnectionStatus:
        if self.market == "TW":
            return BrokerConnectionStatus(
                broker_type="paper_tw",
                connected=self._connected,
                account_id="PAPER-SINOPAC-TW01",
                mode_label=f"台股紙上模擬 (Paper TW · 手續費 {self.tw_fee_discount * 10:g} 折)",
                shioaji_installed=self._check_shioaji_installed(),
                supports_us_subbrokerage=True,
                market="TW",
                currency="TWD",
                message="本機台股模擬撮合就緒（全站以股數計價，支援零股／整股自動對應與滑桿調價測試）",
            )
        return BrokerConnectionStatus(
            broker_type="paper",
            connected=self._connected,
            account_id="PAPER-SINOPAC-H001",
            mode_label=f"美股紙上模擬 (Paper · {self.fee_rate * 100:g}% 費率模擬)",
            shioaji_installed=self._check_shioaji_installed(),
            supports_us_subbrokerage=True,
            market="US",
            currency="USD",
            message="本機模擬撮合就緒，使用美股行情並支援滑桿測試觸價與移動停利",
        )

    @staticmethod
    def _check_shioaji_installed() -> bool:
        try:
            return importlib.util.find_spec("shioaji") is not None
        except Exception:
            return False

    def get_quote(self, symbol: str) -> Quote:
        return self.market_data.get_quote(symbol)

    def get_cached_quote(self, symbol: str) -> Optional[Quote]:
        return self.market_data.get_cached_or_fallback_quote(symbol)

    def get_cached_quote_with_age(self, symbol: str) -> tuple[Optional[Quote], Optional[float]]:
        return self.market_data.get_cached_or_fallback_quote(symbol), 0.0

    def get_kbars(self, symbol: str, days: int = 120) -> list[KBar]:
        return self.market_data.get_kbars(symbol, days=days)

    def get_kbars_with_source(
        self,
        symbol: str,
        days: int = 120,
        *,
        allow_synthetic_fallback: bool = True,
        apply_override: bool = True,
        check_et_date: str = "",
    ) -> tuple[list[KBar], str]:
        return self.market_data.get_kbars_with_source(
            symbol,
            days=days,
            allow_synthetic_fallback=allow_synthetic_fallback,
            apply_override=apply_override,
            check_et_date=check_et_date,
        )

    def place_order(self, req: BrokerOrderRequest) -> BrokerOrderResult:
        if req.quantity <= 0:
            return BrokerOrderResult(
                broker_order_id="",
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message="委託股數必須為大於 0 的整數",
            )

        ccy_sym = "NT$" if self.market == "TW" else "$"
        eff_tif = req.tif
        eff_limit = req.limit_price

        if self.market == "TW":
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
                        f"台股單筆委託支援 1~999 股或 1,000 股整數倍；目前 {req.quantity:,} 股請分兩筆送出"
                        f"（先 {whole_part:,} 股，再 {odd_part:,} 股）"
                    ),
                )
            if eff_tif == "DAY":
                eff_tif = "ROD"
            elif eff_tif == "ATC":
                return BrokerOrderResult(
                    broker_order_id="",
                    status="rejected",
                    fill_price=None,
                    notional_usd=0.0,
                    fee_usd=0.0,
                    message="台股不支援 ATC（收盤價）委託，請使用 ROD / IOC / FOK",
                )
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
                if eff_tif != "ROD":
                    return BrokerOrderResult(
                        broker_order_id="",
                        status="rejected",
                        fill_price=None,
                        notional_usd=0.0,
                        fee_usd=0.0,
                        message="台股盤中零股（1~999 股）僅支援當日有效 ROD",
                    )
            if req.order_type == "LMT" and eff_limit and eff_limit > 0:
                eff_limit = round_tw_price(
                    eff_limit,
                    req.symbol,
                    "down" if req.action == "BUY" else "up",
                )

        quote = self.get_quote(req.symbol)
        oid = f"{'PTW' if self.market == 'TW' else 'PPR'}-{uuid.uuid4().hex[:10].upper()}"

        if req.order_type == "MKT":
            fill_price = (
                round_tw_price(quote.price, req.symbol, "nearest")
                if self.market == "TW"
                else round(quote.price, 2)
            )
        else:
            if not eff_limit or eff_limit <= 0:
                return BrokerOrderResult(
                    broker_order_id="",
                    status="rejected",
                    fill_price=None,
                    notional_usd=0.0,
                    fee_usd=0.0,
                    message="限價單必須指定大於 0 的限價",
                )
            sess = self._current_et_session()
            eff_date = self._effective_trading_date(sess)
            atc_blocked = eff_tif == "ATC"
            marketable = (
                not atc_blocked
                and (
                    (req.action == "BUY" and eff_limit >= quote.price)
                    or (req.action == "SELL" and eff_limit <= quote.price)
                )
            )
            if not marketable:
                # TW IOC/FOK non-marketable orders cancel immediately (never rest on the book)
                if self.market == "TW" and eff_tif in ("IOC", "FOK"):
                    return BrokerOrderResult(
                        broker_order_id="",
                        status="rejected",
                        fill_price=None,
                        notional_usd=0.0,
                        fee_usd=0.0,
                        message=(
                            f"台股模擬盤 {eff_tif} 限價單未達立即成交條件已自動取消"
                            f"（委託 {ccy_sym}{eff_limit:,.2f}，現價 {ccy_sym}{quote.price:,.2f}）"
                        ),
                    )
                stored_req = BrokerOrderRequest(
                    symbol=req.symbol,
                    action=req.action,
                    quantity=req.quantity,
                    limit_price=eff_limit,
                    order_type=req.order_type,
                    tif=eff_tif,
                )
                self._resting_orders[oid] = stored_req
                self._resting_order_dates[oid] = eff_date
                est_notional = round(eff_limit * req.quantity, 2)
                est_fee = self._calc_paper_fee(req.action, req.quantity, eff_limit, req.symbol)
                return BrokerOrderResult(
                    broker_order_id=oid,
                    status="submitted",
                    fill_price=None,
                    notional_usd=est_notional,
                    fee_usd=est_fee,
                    message=(
                        f"模擬盤已掛出{'收盤(ATC)' if eff_tif == 'ATC' else '當日'}限價單 "
                        f"{req.action} {req.quantity:,} 股 {req.symbol} @ {ccy_sym}{eff_limit:,.2f}"
                        f"（現價 {ccy_sym}{quote.price:,.2f}，待撮合成交）"
                    ),
                )
            fill_price = (
                round_tw_price(quote.price, req.symbol, "nearest")
                if self.market == "TW"
                else round(quote.price, 2)
            )

        notional = round(fill_price * req.quantity, 2)
        fee = self._calc_paper_fee(req.action, req.quantity, fill_price, req.symbol)

        return BrokerOrderResult(
            broker_order_id=oid,
            status="filled",
            fill_price=fill_price,
            notional_usd=notional,
            fee_usd=fee,
            message=f"模擬盤成交 {req.action} {req.quantity:,} 股 {req.symbol} @ {ccy_sym}{fill_price:,.2f}",
        )

    def get_order_status(self, broker_order_id: str) -> Optional[BrokerOrderUpdate]:
        if req := self._cancelled_ids.get(broker_order_id):
            return BrokerOrderUpdate(
                broker_order_id=broker_order_id,
                symbol=req.symbol,
                action=req.action,
                status="cancelled",
                order_qty=req.quantity,
                cancel_quantity=req.quantity,
                filled_qty=0,
                message="模擬盤已撤銷委託單",
            )
        req = self._resting_orders.get(broker_order_id)
        if req is None:
            return None
        sess = self._current_et_session()
        sub_date = self._resting_order_dates.get(broker_order_id)
        # P2-8: Expire DAY/ATC resting orders once the ET trading date rolls over!
        if sub_date and sess.et_date_str > sub_date:
            self._resting_orders.pop(broker_order_id, None)
            self._resting_order_dates.pop(broker_order_id, None)
            self._cancelled_ids[broker_order_id] = req
            return BrokerOrderUpdate(
                broker_order_id=broker_order_id,
                symbol=req.symbol,
                action=req.action,
                status="cancelled",
                order_qty=req.quantity,
                cancel_quantity=req.quantity,
                filled_qty=0,
                limit_price=req.limit_price,
                message=f"模擬盤 {req.tif} 限價單已跨日收盤自動過期",
            )
        # P2-4 / P2-8: ATC orders ONLY match at/after closing auction ON their effective trading date
        # (NEVER fill early during 00:00-04:00 ET overnight_23h, weekends, pre-market, or mid-RTH!).
        if req.tif == "ATC":
            after_close_same_day = bool(sub_date) and sess.et_date_str == sub_date and (
                sess.session in ("after_hours", "settlement_pause")
                or (
                    sess.session in ("overnight_23h", "weekend")
                    and self._effective_trading_date(sess) > sub_date
                )
            )
            if not after_close_same_day:
                return BrokerOrderUpdate(
                    broker_order_id=broker_order_id,
                    symbol=req.symbol,
                    action=req.action,
                    status="submitted",
                    order_qty=req.quantity,
                    filled_qty=0,
                    limit_price=req.limit_price,
                    message=f"模擬盤 ATC 收盤限價單等待美東 {sub_date or sess.et_date_str} 收盤撮合中",
                )
        q = self.get_quote(req.symbol)
        marketable = (
            (req.action == "BUY" and q.price <= req.limit_price)
            or (req.action == "SELL" and q.price >= req.limit_price)
        )
        if marketable:
            fill_p = round(
                min(q.price, req.limit_price) if req.action == "BUY" else max(q.price, req.limit_price),
                2,
            )
            self._resting_orders.pop(broker_order_id, None)
            self._resting_order_dates.pop(broker_order_id, None)
            return BrokerOrderUpdate(
                broker_order_id=broker_order_id,
                symbol=req.symbol,
                action=req.action,
                status="filled",
                order_qty=req.quantity,
                filled_qty=req.quantity,
                avg_fill_price=fill_p,
                limit_price=req.limit_price,
                deals_qty=req.quantity,
                price_is_tentative=False,
                message=f"模擬盤限價單觸價成交 @ {'NT$' if self.market == 'TW' else '$'}{fill_p:.2f}",
            )
        return BrokerOrderUpdate(
            broker_order_id=broker_order_id,
            symbol=req.symbol,
            action=req.action,
            status="submitted",
            order_qty=req.quantity,
            filled_qty=0,
            limit_price=req.limit_price,
            message="模擬盤限價掛單等待觸價中",
        )

    def restore_resting_order(
        self, broker_order_id: str, req: BrokerOrderRequest, submitted_et_date: Optional[str] = None
    ) -> None:
        if broker_order_id and broker_order_id not in self._cancelled_ids:
            self._resting_orders.setdefault(broker_order_id, req)
            if submitted_et_date:
                self._resting_order_dates.setdefault(broker_order_id, submitted_et_date)

    def cancel_order(self, broker_order_id: str) -> tuple[bool, str]:
        if req := self._resting_orders.pop(broker_order_id, None):
            self._cancelled_ids[broker_order_id] = req
        self._resting_order_dates.pop(broker_order_id, None)
        return True, f"模擬盤已撤銷限價單 {broker_order_id}，釋放圈存資金"

    def prefetch_quotes(self, symbols: list[str]) -> None:
        self.market_data.prefetch_quotes(symbols, budget_sec=4.5)
