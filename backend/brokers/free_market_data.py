"""Free (zero-SinoPac-quota) market data helpers.

Layers:
1. `KBarHistoryStore`: persistent SQLite cache (a SEPARATE file from every trading ledger) for long-range
   split-adjusted daily K-bars, so restarts read years of history instantly with ZERO network requests.
2. Free backup daily history sources used ONLY when Yahoo Finance fails / rate-limits:
   - Taiwan: FinMind public `TaiwanStockPrice` dataset (TWSE + TPEx, no API key required).
   - US: Stooq daily CSV.
3. `fetch_twse_mis_quotes()`: TWSE MIS free real-time quotes for BROWSE-ONLY Taiwan symbols that are not
   subscribed to Shioaji streaming (watchlist / K-line browsing NEVER burns SinoPac `snapshots()`).

None of these helpers ever call SinoPac / Shioaji APIs. Every network call is bounded by short timeouts and
returns an empty result on failure (callers keep negative caches) so the event loop is never blocked.
"""

from __future__ import annotations

import csv
import io
import logging
import math
import sqlite3
import threading
import time
from datetime import date, datetime, timezone
from pathlib import Path
from typing import Any, Callable, Optional

from ..models import KBar, Quote

logger = logging.getLogger(__name__)

_HTTP_HEADERS = {"User-Agent": "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36"}

# Type of a backup daily-history fetcher: (symbol, market, yahoo_suffix_hint) -> bars (ascending, deduped)
HistoryFetcher = Callable[[str, str, str], list[KBar]]


def sanitize_kbars(bars: list[KBar]) -> list[KBar]:
    """Drop invalid/non-positive bars, dedupe by date (last wins) and sort ascending."""
    dedup: dict[str, KBar] = {}
    for b in bars or []:
        t = str(getattr(b, "time", "") or "").strip()
        if len(t) != 10:
            continue
        try:
            o, h, l, c = float(b.open), float(b.high), float(b.low), float(b.close)
            v = max(int(b.volume or 0), 0)
        except Exception:
            continue
        if not all(math.isfinite(x) and x > 0 for x in (o, h, l, c)):
            continue
        dedup[t] = KBar(time=t, open=o, high=max(h, o, c), low=min(l, o, c), close=c, volume=v)
    return [dedup[k] for k in sorted(dedup.keys())]


class KBarHistoryStore:
    """Thread-safe persistent long-range daily K-bar cache.

    Closed historical daily bars never change except when a split/reverse-split re-adjusts the whole series;
    the provider detects that (new split event or overlap price mismatch) and rewrites the symbol atomically.
    """

    def __init__(self, path: Optional[str | Path] = None) -> None:
        raw = str(path) if path is not None else ":memory:"
        self.path = raw
        self._lock = threading.RLock()
        if raw != ":memory:":
            Path(raw).parent.mkdir(parents=True, exist_ok=True)
        self._conn = sqlite3.connect(raw, check_same_thread=False, timeout=5.0)
        with self._lock:
            if raw != ":memory:":
                try:
                    self._conn.execute("PRAGMA journal_mode=WAL")
                except Exception:
                    pass
            self._conn.execute(
                """CREATE TABLE IF NOT EXISTS kbar_history (
                    market TEXT NOT NULL,
                    symbol TEXT NOT NULL,
                    time TEXT NOT NULL,
                    open REAL NOT NULL,
                    high REAL NOT NULL,
                    low REAL NOT NULL,
                    close REAL NOT NULL,
                    volume INTEGER NOT NULL DEFAULT 0,
                    PRIMARY KEY (market, symbol, time)
                )"""
            )
            self._conn.execute(
                """CREATE TABLE IF NOT EXISTS kbar_history_meta (
                    market TEXT NOT NULL,
                    symbol TEXT NOT NULL,
                    source TEXT NOT NULL,
                    fetched_market_date TEXT NOT NULL,
                    fetched_at_utc TEXT NOT NULL,
                    latest_split_date TEXT NOT NULL DEFAULT '',
                    bar_count INTEGER NOT NULL DEFAULT 0,
                    PRIMARY KEY (market, symbol)
                )"""
            )
            self._conn.commit()

    def load(self, market: str, symbol: str) -> Optional[tuple[list[KBar], dict[str, Any]]]:
        with self._lock:
            meta_row = self._conn.execute(
                "SELECT source, fetched_market_date, fetched_at_utc, latest_split_date, bar_count "
                "FROM kbar_history_meta WHERE market=? AND symbol=?",
                (market, symbol),
            ).fetchone()
            if meta_row is None:
                return None
            rows = self._conn.execute(
                "SELECT time, open, high, low, close, volume FROM kbar_history "
                "WHERE market=? AND symbol=? ORDER BY time ASC",
                (market, symbol),
            ).fetchall()
        bars = [
            KBar(time=r[0], open=r[1], high=r[2], low=r[3], close=r[4], volume=int(r[5] or 0))
            for r in rows
        ]
        meta = {
            "source": meta_row[0],
            "fetched_market_date": meta_row[1],
            "fetched_at_utc": meta_row[2],
            "latest_split_date": meta_row[3] or "",
            "bar_count": int(meta_row[4] or 0),
        }
        return bars, meta

    def save(
        self,
        market: str,
        symbol: str,
        bars: list[KBar],
        *,
        source: str,
        fetched_market_date: str,
        latest_split_date: str = "",
    ) -> None:
        clean = sanitize_kbars(bars)
        with self._lock:
            try:
                self._conn.execute("BEGIN")
                self._conn.execute(
                    "DELETE FROM kbar_history WHERE market=? AND symbol=?", (market, symbol)
                )
                self._conn.executemany(
                    "INSERT INTO kbar_history (market, symbol, time, open, high, low, close, volume) "
                    "VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
                    [
                        (market, symbol, b.time, b.open, b.high, b.low, b.close, int(b.volume))
                        for b in clean
                    ],
                )
                self._conn.execute(
                    "INSERT OR REPLACE INTO kbar_history_meta "
                    "(market, symbol, source, fetched_market_date, fetched_at_utc, latest_split_date, bar_count) "
                    "VALUES (?, ?, ?, ?, ?, ?, ?)",
                    (
                        market,
                        symbol,
                        source,
                        fetched_market_date,
                        datetime.now(timezone.utc).isoformat(),
                        latest_split_date or "",
                        len(clean),
                    ),
                )
                self._conn.commit()
            except Exception:
                self._conn.rollback()
                raise

    def delete(self, market: str, symbol: str) -> None:
        with self._lock:
            self._conn.execute("DELETE FROM kbar_history WHERE market=? AND symbol=?", (market, symbol))
            self._conn.execute(
                "DELETE FROM kbar_history_meta WHERE market=? AND symbol=?", (market, symbol)
            )
            self._conn.commit()

    def close(self) -> None:
        with self._lock:
            try:
                self._conn.close()
            except Exception:
                pass


# ---------------------------------------------------------------------------
# Free backup daily history sources (used ONLY when Yahoo fails)
# ---------------------------------------------------------------------------


def fetch_finmind_tw_daily(symbol: str, market: str = "TW", _suffix_hint: str = "") -> list[KBar]:
    """FinMind public `TaiwanStockPrice` (TWSE + TPEx) daily bars. No token required (rate-limited)."""
    if market != "TW":
        return []
    code = symbol.upper().strip()
    for sfx in (".TWO", ".TW"):
        if code.endswith(sfx):
            code = code[: -len(sfx)]
    if not code:
        return []
    try:
        import httpx

        resp = httpx.get(
            "https://api.finmindtrade.com/api/v4/data",
            params={"dataset": "TaiwanStockPrice", "data_id": code, "start_date": "1990-01-01"},
            headers=_HTTP_HEADERS,
            timeout=httpx.Timeout(connect=3.0, read=8.0, write=3.0, pool=3.0),
        )
        if resp.status_code != 200:
            return []
        rows = (resp.json() or {}).get("data") or []
    except Exception as exc:
        logger.debug("FinMind TW history fetch failed for %s: %s", code, exc)
        return []
    out: list[KBar] = []
    for r in rows:
        try:
            out.append(
                KBar(
                    time=str(r.get("date") or "")[:10],
                    open=round(float(r.get("open") or 0), 2),
                    high=round(float(r.get("max") or 0), 2),
                    low=round(float(r.get("min") or 0), 2),
                    close=round(float(r.get("close") or 0), 2),
                    volume=int(float(r.get("Trading_Volume") or 0)),
                )
            )
        except Exception:
            continue
    return sanitize_kbars(out)


def fetch_stooq_us_daily(symbol: str, market: str = "US", _suffix_hint: str = "") -> list[KBar]:
    """Stooq free daily CSV for US symbols (`https://stooq.com/q/d/l/?s=aapl.us&i=d`)."""
    if market != "US":
        return []
    sym = symbol.lower().strip().replace(".", "-")
    if not sym:
        return []
    try:
        import httpx

        resp = httpx.get(
            "https://stooq.com/q/d/l/",
            params={"s": f"{sym}.us", "i": "d"},
            headers=_HTTP_HEADERS,
            timeout=httpx.Timeout(connect=3.0, read=8.0, write=3.0, pool=3.0),
        )
        if resp.status_code != 200 or not resp.text.lower().startswith("date"):
            return []
        text = resp.text
    except Exception as exc:
        logger.debug("Stooq US history fetch failed for %s: %s", sym, exc)
        return []
    out: list[KBar] = []
    for row in csv.DictReader(io.StringIO(text)):
        try:
            out.append(
                KBar(
                    time=str(row.get("Date") or "")[:10],
                    open=round(float(row.get("Open") or 0), 2),
                    high=round(float(row.get("High") or 0), 2),
                    low=round(float(row.get("Low") or 0), 2),
                    close=round(float(row.get("Close") or 0), 2),
                    volume=int(float(row.get("Volume") or 0)),
                )
            )
        except Exception:
            continue
    return sanitize_kbars(out)


def default_history_fallbacks(market: str) -> list[tuple[str, HistoryFetcher]]:
    if market == "TW":
        return [("finmind", fetch_finmind_tw_daily)]
    return [("stooq", fetch_stooq_us_daily)]


# ---------------------------------------------------------------------------
# TWSE MIS free real-time quotes (browse-only, Taiwan)
# ---------------------------------------------------------------------------


def _mis_float(raw: Any) -> float:
    try:
        s = str(raw or "").strip()
        if not s or s == "-":
            return 0.0
        v = float(s.split("_")[0])
        return v if math.isfinite(v) and v > 0 else 0.0
    except Exception:
        return 0.0


def parse_twse_mis_payload(payload: dict[str, Any], now_epoch: Optional[float] = None) -> dict[str, Quote]:
    """Parse `getStockInfo.jsp` JSON into `{code: Quote(source='twse_mis')}` (pure, unit-testable)."""
    out: dict[str, Quote] = {}
    now_t = time.time() if now_epoch is None else float(now_epoch)
    for row in (payload or {}).get("msgArray") or []:
        code = str(row.get("c") or "").upper().strip()
        if not code:
            continue
        prev_close = _mis_float(row.get("y"))
        last = _mis_float(row.get("z"))
        if last <= 0:
            # No trade yet in this session -> use best bid as display only when available, else skip
            last = _mis_float(row.get("b")) or _mis_float(row.get("a"))
        if last <= 0:
            continue
        try:
            t_ms = float(row.get("tlong") or 0)
        except Exception:
            t_ms = 0.0
        ts_epoch = t_ms / 1000.0 if t_ms > 0 else now_t
        ts_iso = datetime.fromtimestamp(ts_epoch, tz=timezone.utc).isoformat()
        chg = round(((last - prev_close) / prev_close) * 100.0, 2) if prev_close > 0 else 0.0
        open_p = _mis_float(row.get("o"))
        out[code] = Quote(
            symbol=code,
            price=round(last, 2),
            prev_close=round(prev_close, 2) if prev_close > 0 else round(last, 2),
            change_pct=chg,
            high_52w=round(last, 2),
            low_52w=round(last, 2),
            drawdown_pct=0.0,
            timestamp=ts_iso,
            source="twse_mis",
            is_override=False,
            is_stale=(now_t - ts_epoch) > 900.0,
            high_52w_is_live=False,
            rth_session_ready=open_p > 0,
        )
    return out


def fetch_twse_mis_quotes(codes_with_exchange: list[tuple[str, str]]) -> dict[str, Quote]:
    """Batch TWSE MIS real-time quotes. `codes_with_exchange=[('2330', 'tse'), ('6488', 'otc')]`."""
    if not codes_with_exchange:
        return {}
    ex_ch = "|".join(f"{ex}_{code}.tw" for code, ex in codes_with_exchange[:50])
    try:
        import httpx

        resp = httpx.get(
            "https://mis.twse.com.tw/stock/api/getStockInfo.jsp",
            params={"ex_ch": ex_ch, "json": "1", "delay": "0"},
            headers=_HTTP_HEADERS,
            timeout=httpx.Timeout(connect=2.0, read=3.0, write=2.0, pool=2.0),
        )
        if resp.status_code != 200:
            return {}
        return parse_twse_mis_payload(resp.json())
    except Exception as exc:
        logger.debug("TWSE MIS quote fetch failed (%d syms): %s", len(codes_with_exchange), exc)
        return {}


def range_key_to_start_date(range_key: str, today: date) -> Optional[str]:
    """Map a chart range key to an inclusive calendar start date (None = all history)."""
    rk = (range_key or "").strip().lower()
    months = {"1m": 1, "3m": 3, "6m": 6}
    years = {"1y": 1, "3y": 3, "5y": 5, "10y": 10}
    if rk in ("max", "all"):
        return None
    if rk in months:
        m = today.month - months[rk]
        y = today.year
        while m <= 0:
            m += 12
            y -= 1
        d = min(today.day, 28)
        return date(y, m, d).isoformat()
    if rk in years:
        try:
            return today.replace(year=today.year - years[rk]).isoformat()
        except ValueError:
            return today.replace(year=today.year - years[rk], day=28).isoformat()
    raise ValueError(f"unsupported range: {range_key}")


VALID_RANGE_KEYS: tuple[str, ...] = ("1m", "3m", "6m", "1y", "3y", "5y", "10y", "max")
