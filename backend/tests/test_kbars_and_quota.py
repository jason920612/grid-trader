"""Long-range FREE K-line history + persistent cache + SinoPac (Shioaji) active-request quota regression tests.

Covers:
1. 3Y / 5Y / Max (>1000 daily bars) free history: complete, sorted, deduped; `Quote.high_52w` and the bot
   52-week anchor stay STRICTLY trailing-1-year even when years of older (higher) history are cached.
2. Persistent `KBarHistoryStore`: restart = cache hit with ZERO network; split / overlap mismatch / cross-day
   source upgrade trigger a refetch; Yahoo failure falls back to free backups; `api.kbars()` is never used.
3. Live stitching: free history + Shioaji streaming quote -> last bar close/high/low exactly match (same day
   update AND new trading day append).
4. SinoPac active traffic: watchlist / unsubscribed K-line browsing -> 0 `snapshots()`; subscribed symbols
   read many times intraday -> 0; frozen-market repeated reads / monitor ticks -> no re-polling; trading
   paths without a stream still obtain ONE authoritative snapshot and the stale-quote trade guard holds.
5. Custom ETF long-range synthesis with a late-IPO constituent clamps to the common valid range.
"""

from __future__ import annotations

import re
import threading
import time
import types
from datetime import date, datetime, timedelta, timezone
from pathlib import Path
from typing import Any, Optional
from unittest.mock import MagicMock

import httpx
import pytest

import backend.brokers.shioaji_quota as quota_mod
from backend.brokers.free_market_data import (
    KBarHistoryStore,
    parse_twse_mis_payload,
    range_key_to_start_date,
)
from backend.brokers.paper import MarketDataProvider
from backend.brokers.shioaji_tw import ShioajiTWBroker
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.engine.account_manager import AccountManager
from backend.engine.market_hours import ET_TZ, TW_TZ, get_market_session, quote_quiet_period_key
from backend.models import AppSettings, KBar, PreviewBotRequest, Quote

BACKEND_DIR = Path(__file__).resolve().parents[1]


# ---------------------------------------------------------------------------
# Fixtures: deterministic weekday bar series + fake free-network router
# ---------------------------------------------------------------------------


def _weekday_dates_ending(end_iso: str, n: int) -> list[str]:
    out: list[str] = []
    cur = date.fromisoformat(end_iso)
    while len(out) < n:
        if cur.weekday() < 5:
            out.append(cur.isoformat())
        cur -= timedelta(days=1)
    return list(reversed(out))


def _make_bars(
    end_iso: str,
    n: int,
    *,
    close: float = 120.0,
    spikes: Optional[dict[int, float]] = None,
    scale_before: Optional[tuple[str, float]] = None,
) -> list[KBar]:
    """`spikes={bars_ago: high}`; `scale_before=(date, factor)` multiplies prices before `date` (split sim)."""
    dates = _weekday_dates_ending(end_iso, n)
    bars: list[KBar] = []
    for i, d in enumerate(dates):
        bars_ago = n - 1 - i
        f = scale_before[1] if (scale_before and d < scale_before[0]) else 1.0
        c = round(close * f, 2)
        hi = round((spikes or {}).get(bars_ago, close + 5.0) * f, 2)
        bars.append(KBar(time=d, open=c, high=max(hi, c), low=round((close - 5.0) * f, 2), close=c, volume=1000 + i))
    return bars


class _Resp:
    def __init__(self, status: int, payload: Any = None, text: str = "") -> None:
        self.status_code = status
        self._payload = payload
        self.text = text

    def json(self) -> Any:
        return self._payload


class FakeFreeNet:
    """Routes httpx.get to fake Yahoo chart / TWSE MIS responses and records every call."""

    def __init__(self, market: str) -> None:
        self.market = market
        self.series: dict[str, tuple[list[KBar], list[tuple[str, float]]]] = {}
        self.calls: list[tuple[str, dict[str, Any]]] = []
        self.fail_full = False
        self.fail_all_yahoo = False
        self.forbid_all = False
        self.mis_rows: list[dict[str, Any]] = []

    def _ts(self, d: str) -> int:
        y, m, dd = (int(x) for x in d.split("-"))
        if self.market == "TW":
            return int(datetime(y, m, dd, 1, 0, tzinfo=timezone.utc).timestamp())  # 09:00 Taipei
        return int(datetime(y, m, dd, 14, 30, tzinfo=timezone.utc).timestamp())  # 09:30/10:30 ET

    def payload(self, bars: list[KBar], splits: list[tuple[str, float]]) -> dict[str, Any]:
        ev = {
            str(self._ts(sd)): {"date": self._ts(sd), "numerator": r, "denominator": 1.0}
            for sd, r in splits
        }
        return {
            "chart": {
                "result": [
                    {
                        "meta": {
                            "regularMarketPrice": bars[-1].close,
                            "chartPreviousClose": bars[-2].close,
                            "regularMarketTime": self._ts(bars[-1].time) + 3600 * 5,
                        },
                        "timestamp": [self._ts(b.time) for b in bars],
                        "events": {"splits": ev} if ev else {},
                        "indicators": {
                            "quote": [
                                {
                                    "open": [b.open for b in bars],
                                    "high": [b.high for b in bars],
                                    "low": [b.low for b in bars],
                                    "close": [b.close for b in bars],
                                    "volume": [b.volume for b in bars],
                                }
                            ],
                            # Dividend-adjusted series MUST be ignored by the parser
                            "adjclose": [{"adjclose": [round(b.close * 0.5, 2) for b in bars]}],
                        },
                    }
                ]
            }
        }

    def full_calls(self) -> int:
        return sum(1 for u, p in self.calls if "finance/chart" in u and "period1" in p)

    def recent_calls(self) -> int:
        return sum(1 for u, p in self.calls if "finance/chart" in u and p.get("range") == "2y")

    def get(self, url: str, params: Any = None, headers: Any = None, timeout: Any = None) -> _Resp:
        p = dict(params or {})
        self.calls.append((url, p))
        if self.forbid_all:
            raise AssertionError(f"network forbidden: {url}")
        if "finance/chart/" in url:
            if self.fail_all_yahoo:
                return _Resp(503, {})
            ysym = url.rsplit("/", 1)[-1]
            data = self.series.get(ysym)
            if data is None:
                return _Resp(404, {"chart": {"result": None}})
            bars, splits = data
            if "period1" in p:
                if self.fail_full:
                    return _Resp(503, {})
                return _Resp(200, self.payload(bars, splits))
            return _Resp(200, self.payload(bars[-504:], splits))
        if "mis.twse.com.tw" in url:
            return _Resp(200, {"msgArray": list(self.mis_rows)})
        return _Resp(404, {})


@pytest.fixture
def fake_net_us(monkeypatch: pytest.MonkeyPatch) -> FakeFreeNet:
    net = FakeFreeNet("US")
    monkeypatch.setattr(httpx, "get", net.get)
    return net


@pytest.fixture
def fake_net_tw(monkeypatch: pytest.MonkeyPatch) -> FakeFreeNet:
    net = FakeFreeNet("TW")
    monkeypatch.setattr(httpx, "get", net.get)
    return net


def _no_fallbacks(md: MarketDataProvider) -> MarketDataProvider:
    md.set_history_fallbacks([])
    return md


# ---------------------------------------------------------------------------
# 1. Long-range history completeness + strict trailing-1Y 52W high
# ---------------------------------------------------------------------------


def _spiky_series(end_iso: str) -> list[KBar]:
    # 5Y+ of bars: 3Y-ago spike 500 (only in full history), 18M-ago spike 300 (inside 2Y window but OUTSIDE 1Y),
    # 1Y max = 180.
    return _make_bars(end_iso, 1300, close=120.0, spikes={756: 500.0, 380: 300.0, 100: 180.0})


def test_long_range_history_complete_sorted_deduped_and_52w_strictly_one_year(fake_net_us: FakeFreeNet, tmp_path: Path):
    md = _no_fallbacks(MarketDataProvider(enable_live_yahoo=True, market="US"))
    md.set_history_store(KBarHistoryStore(tmp_path / "kbar_cache.sqlite3"))
    md._is_price_quiet_now = lambda: False  # type: ignore[method-assign]
    eff = md._effective_market_date()
    fake_net_us.series["SPKY"] = (_spiky_series(eff), [])

    q_before = md.get_raw_quote_no_override("SPKY")
    assert q_before.source == "yahoo"
    assert q_before.high_52w == 180.0  # NOT 300 (18M ago) and NOT 500 (3Y ago)

    for rk, min_expected in (("max", 1290), ("5y", 1200), ("3y", 740)):
        start = range_key_to_start_date(rk, date.fromisoformat(eff))
        bars, src, meta = md.get_history_kbars_with_source("SPKY", start_date=start, check_et_date=eff)
        assert src == "yahoo"
        assert len(bars) >= min_expected, (rk, len(bars))
        times = [b.time for b in bars]
        assert times == sorted(times)
        assert len(times) == len(set(times))
        if start:
            assert times[0] >= start
        assert times[-1] == eff
    max_bars, _, _ = md.get_history_kbars_with_source("SPKY", start_date=None, check_et_date=eff)
    assert len(max_bars) > 1000
    assert max(b.high for b in max_bars) == 500.0  # the old peak IS in the long chart...
    # ...but the quote's 52W high is still strictly trailing-1Y even after years of history are cached
    md._quote_cache.clear()
    q_after = md.get_raw_quote_no_override("SPKY")
    assert q_after.high_52w == 180.0
    # Only ONE full-history download for 3 ranges + max (later ranges hit the RAM/persistent cache)
    assert fake_net_us.full_calls() == 1
    # Dividend-adjusted `adjclose` (0.5x) was ignored: bars use split-adjusted quote[0] OHLC
    assert max_bars[-1].close == 120.0


def test_engine_max_range_payload_and_bot_52w_anchor_ignore_multi_year_peaks(fake_net_us: FakeFreeNet, tmp_path: Path):
    mgr = AccountManager(db_path=tmp_path / "grid.db", enable_live_yahoo=True)
    eng = mgr.get_account("paper").engine
    eng.market_data.set_history_fallbacks([])
    eng.market_data._is_price_quiet_now = lambda: False  # type: ignore[method-assign]
    eff = eng.market_data._effective_market_date()
    fake_net_us.series["SPKY"] = (_spiky_series(eff), [])

    payload = eng.get_symbol_kbars_payload("SPKY", range_key="max")
    assert payload["data_source"] == "yahoo"
    assert payload["history"]["bar_count"] > 1000
    assert max(b["high"] for b in payload["bars"]) == 500.0
    assert payload["quote"]["high_52w"] == 180.0
    assert payload["history"]["start_date"] == payload["bars"][0]["time"]

    prev = eng.preview_bot(PreviewBotRequest(symbol="SPKY", budget_usd=1000.0))
    assert prev["reference_high"] == 180.0  # bot 52W anchor NEVER polluted by the 3Y-ago 500 peak

    # Legacy `days` (bar-count) requests above 450 bars also use the long cache (no extra full download)
    _q, bars_1095, src_1095 = eng.get_symbol_kbars_with_source("SPKY", days=1095)
    assert src_1095 == "yahoo" and len(bars_1095) == 1095
    assert fake_net_us.full_calls() == 1


def test_kbars_api_range_param_validation_and_long_days(fake_net_us: FakeFreeNet):
    from fastapi.testclient import TestClient

    from backend import main as main_mod

    client = TestClient(main_mod.app)
    hdrs = {"X-Account-Id": "paper"}
    bad = client.get("/api/market/kbars/NVDA?range=7y", headers=hdrs)
    assert bad.status_code == 400
    ok_days = client.get("/api/market/kbars/NVDA?days=3650", headers=hdrs)
    assert ok_days.status_code == 200
    assert "history" in ok_days.json()
    ok_range = client.get("/api/market/kbars/NVDA?range=max", headers=hdrs)
    assert ok_range.status_code == 200 and ok_range.json()["history"]["range"] == "max"
    too_many = client.get("/api/market/kbars/NVDA?days=20000", headers=hdrs)
    assert too_many.status_code == 422
    etf_bad = client.get("/api/custom-etfs/themes/bipartisan_chips/kbars?range=2y", headers=hdrs)
    assert etf_bad.status_code == 400
    etf_ok = client.get("/api/custom-etfs/themes/bipartisan_chips/kbars?range=5y", headers=hdrs)
    assert etf_ok.status_code == 200 and etf_ok.json()["range"] == "5y"


# ---------------------------------------------------------------------------
# 2. Persistent cache, restart, split refetch, fallback, zero api.kbars()
# ---------------------------------------------------------------------------


def test_persistent_cache_restart_zero_network_and_split_refetch(fake_net_us: FakeFreeNet, tmp_path: Path):
    store_path = tmp_path / "market_kbar_cache.sqlite3"
    md1 = _no_fallbacks(MarketDataProvider(enable_live_yahoo=True, market="US"))
    md1.set_history_store(KBarHistoryStore(store_path))
    md1._is_price_quiet_now = lambda: False  # type: ignore[method-assign]
    eff = md1._effective_market_date()
    series = _make_bars(eff, 1400, close=50.0)
    fake_net_us.series["LONG"] = (series, [])
    b1, _s, m1 = md1.get_history_kbars_with_source("LONG", check_et_date=eff)
    assert len(b1) == 1400 and fake_net_us.full_calls() == 1 and m1["cache_hit"] is False

    # --- Restart #1 during a price-frozen window: ZERO network requests of any kind ---
    fake_net_us.forbid_all = True
    md2 = _no_fallbacks(MarketDataProvider(enable_live_yahoo=True, market="US"))
    md2.set_history_store(KBarHistoryStore(store_path))
    md2._is_price_quiet_now = lambda: True  # type: ignore[method-assign]
    n_calls = len(fake_net_us.calls)
    b2, s2, m2 = md2.get_history_kbars_with_source("LONG", check_et_date=eff)
    assert len(fake_net_us.calls) == n_calls  # 0 network requests
    assert md2.long_history_network_fetches == 0
    assert [b.time for b in b2] == [b.time for b in b1] and s2 == "yahoo" and m2["cache_hit"] is True

    # --- Restart #2 intraday: only the light recent-window refresh, NEVER the multi-year download ---
    fake_net_us.forbid_all = False
    md3 = _no_fallbacks(MarketDataProvider(enable_live_yahoo=True, market="US"))
    md3.set_history_store(KBarHistoryStore(store_path))
    md3._is_price_quiet_now = lambda: False  # type: ignore[method-assign]
    full_before = fake_net_us.full_calls()
    b3, _s3, m3 = md3.get_history_kbars_with_source("LONG", check_et_date=eff)
    assert fake_net_us.full_calls() == full_before
    assert md3.long_history_network_fetches == 0 and m3["cache_hit"] is True
    assert len(b3) == 1400

    # --- 2:1 split: Yahoo re-adjusts ALL history (old prices halve) + split event -> cache refetched ---
    split_day = _weekday_dates_ending(eff, 30)[0]
    split_series = _make_bars(eff, 1400, close=50.0, scale_before=(split_day, 0.5))
    fake_net_us.series["LONG"] = (split_series, [(split_day, 2.0)])
    md3._kbar_cache.clear()  # force the recent window to refresh (normally every 5 min / on rollover)
    md3._quote_cache.clear()
    b4, _s4, m4 = md3.get_history_kbars_with_source("LONG", check_et_date=eff)
    assert fake_net_us.full_calls() == full_before + 1
    assert m4["cache_hit"] is False
    assert b4[0].close == 25.0  # pre-split history re-adjusted, never a stale unadjusted series
    persisted = KBarHistoryStore(store_path).load("US", "LONG")
    assert persisted is not None and persisted[0][0].close == 25.0 and persisted[1]["latest_split_date"] == split_day

    # --- Silent re-adjustment without split event (overlap mismatch) also forces a refetch ---
    md4 = _no_fallbacks(MarketDataProvider(enable_live_yahoo=True, market="US"))
    md4.set_history_store(KBarHistoryStore(store_path))
    md4._is_price_quiet_now = lambda: False  # type: ignore[method-assign]
    fake_net_us.series["LONG"] = (_make_bars(eff, 1400, close=10.0), [(split_day, 2.0)])
    full_before = fake_net_us.full_calls()
    b5, _s5, _m5 = md4.get_history_kbars_with_source("LONG", check_et_date=eff)
    assert fake_net_us.full_calls() == full_before + 1
    assert b5[0].close == 10.0 and b5[-1].close == 10.0


def test_split_event_alone_invalidates_cache_and_cross_day_source_upgrade(fake_net_us: FakeFreeNet, tmp_path: Path):
    store = KBarHistoryStore(tmp_path / "c.sqlite3")
    md = MarketDataProvider(enable_live_yahoo=True, market="US")
    md.set_history_store(store)
    md._is_price_quiet_now = lambda: False  # type: ignore[method-assign]
    eff = md._effective_market_date()
    bars = _make_bars(eff, 1200, close=80.0)
    fake_net_us.series["UPG"] = (bars, [])
    # Simulate a yesterday-fetched backup-source (FinMind/Stooq) cache -> must upgrade to Yahoo on a new day
    yday = (date.fromisoformat(eff) - timedelta(days=1)).isoformat()
    store.save("US", "UPG", bars, source="stooq", fetched_market_date=yday)
    out, _src, meta = md.get_history_kbars_with_source("UPG", check_et_date=eff)
    assert fake_net_us.full_calls() == 1 and meta["history_source"] == "yahoo"
    assert store.load("US", "UPG")[1]["source"] == "yahoo"  # type: ignore[index]

    # A newly learned split (e.g. from the 45s quote refresh) newer than the cached one -> refetch
    md._merge_splits_in_memory("UPG", [(eff, 3.0)], eff, from_yahoo=True)
    md.get_history_kbars_with_source("UPG", check_et_date=eff)
    assert fake_net_us.full_calls() == 2


def test_yahoo_failure_uses_free_backup_and_never_calls_shioaji_kbars(fake_net_tw: FakeFreeNet, tmp_path: Path):
    md = MarketDataProvider(enable_live_yahoo=True, market="TW")
    md.set_history_store(KBarHistoryStore(tmp_path / "c.sqlite3"))
    md._is_price_quiet_now = lambda: False  # type: ignore[method-assign]
    eff = md._effective_market_date()
    full = _make_bars(eff, 1500, close=600.0)
    fake_net_tw.series["2330.TW"] = (full, [])
    fake_net_tw.fail_full = True  # Yahoo long download rate-limited / failing
    backup_calls: list[str] = []

    def _finmind(sym: str, market: str, _hint: str) -> list[KBar]:
        backup_calls.append(sym)
        return list(full)

    md.set_history_fallbacks([("finmind", _finmind)])
    bars, src, meta = md.get_history_kbars_with_source("2330", check_et_date=eff)
    assert backup_calls == ["2330"]
    assert len(bars) == 1500 and src == "yahoo"  # recent window still Yahoo; older history from backup
    assert meta["history_source"] == "finmind"

    # Inconsistent (e.g. split-unadjusted) backup data is rejected instead of corrupting the chart
    md2 = MarketDataProvider(enable_live_yahoo=True, market="TW")
    md2._is_price_quiet_now = lambda: False  # type: ignore[method-assign]
    md2.set_history_fallbacks([("finmind", lambda s, m, h: _make_bars(eff, 1500, close=1200.0))])
    bars2, _s2, meta2 = md2.get_history_kbars_with_source("2330", check_et_date=eff)
    assert len(bars2) <= 504 and meta2["history_source"] in ("unavailable", "")

    # Broker adapters NEVER request SinoPac historical K-bars (zero `api.kbars()` traffic)
    api = MagicMock()
    api.kbars.side_effect = AssertionError("api.kbars() must never be called")
    b = ShioajiTWBroker(AppSettings(broker_type="shioaji_tw_sim", shioaji_simulation=True), md)
    b._api = api
    b._connected = True
    kb, ksrc = b.get_kbars_with_source("2330", 120)
    assert ksrc == "yahoo" and len(kb) == 120
    assert api.kbars.call_count == 0
    src_files = [p for p in BACKEND_DIR.rglob("*.py") if ".venv" not in p.parts and "tests" not in p.parts]
    offenders = [str(p) for p in src_files if re.search(r"\.kbars\(", p.read_text(encoding="utf-8"))]
    assert offenders == []


# ---------------------------------------------------------------------------
# 3. Live stitching precision
# ---------------------------------------------------------------------------


def test_stitch_free_history_with_shioaji_stream_quote_exact(tmp_path: Path):
    mgr = AccountManager(db_path=tmp_path / "grid.db", enable_live_yahoo=False)
    eng = mgr.get_account("shioaji_tw_sim").engine
    now_utc = datetime(2026, 12, 3, 3, 0, tzinfo=timezone.utc)  # Thu 11:00 Taipei (RTH)
    sess = get_market_session("TW", now_utc=now_utc)
    assert sess.is_rth and sess.et_date_str == "2026-12-03"
    hist = _make_bars("2026-12-03", 1300, close=1000.0)
    hist[-1] = KBar(time="2026-12-03", open=1000.0, high=1010.0, low=995.0, close=1002.0, volume=5)

    def _q(price: float) -> Quote:
        return Quote(
            symbol="2330", price=price, prev_close=1000.0, change_pct=0.0, high_52w=1100.0, low_52w=900.0,
            drawdown_pct=0.0, timestamp=now_utc.isoformat(), source="shioaji_tw", is_stale=False,
            high_52w_is_live=True, rth_session_ready=True,
        )

    up = eng.stitch_live_quote_into_kbars(hist, _q(1025.0), sess, now_utc=now_utc)
    assert (up[-1].time, up[-1].close, up[-1].high, up[-1].low) == ("2026-12-03", 1025.0, 1025.0, 995.0)
    down = eng.stitch_live_quote_into_kbars(hist, _q(990.0), sess, now_utc=now_utc)
    assert (down[-1].close, down[-1].high, down[-1].low) == (990.0, 1010.0, 990.0)
    assert len(up) == len(hist) and up[:-1] == hist[:-1]  # older history untouched

    # New trading day not yet in free history -> today's bar appended from the live stream
    hist_prev = hist[:-1]
    app = eng.stitch_live_quote_into_kbars(hist_prev, _q(1018.5), sess, now_utc=now_utc)
    assert len(app) == len(hist_prev) + 1
    last = app[-1]
    assert (last.time, last.open, last.close) == ("2026-12-03", hist_prev[-1].close, 1018.5)
    assert last.high == max(hist_prev[-1].close, 1018.5) and last.low == min(hist_prev[-1].close, 1018.5)

    # Stale quotes are never stitched as live
    stale = eng.stitch_live_quote_into_kbars(hist_prev, _q(1.0).model_copy(update={"is_stale": True}), sess, now_utc=now_utc)
    assert stale == hist_prev


# ---------------------------------------------------------------------------
# 4. SinoPac active traffic: browse = 0 snapshots, stream = 0, frozen market = no re-polling
# ---------------------------------------------------------------------------


class _FakeSJApi:
    def __init__(self, market: str) -> None:
        self.market = market
        self.snapshots_calls = 0
        self.snapshot_symbols: list[str] = []
        self.update_status_calls = 0
        self.usage_calls = 0
        self.snap_price = 1050.0
        self.snap_ts = datetime.now(timezone.utc)
        self._contracts: dict[str, Any] = {}
        self.subscribe = MagicMock()
        self.unsubscribe = MagicMock()
        self.kbars = MagicMock(side_effect=AssertionError("api.kbars() must never be called"))
        outer = self

        class _C:
            Stocks = types.SimpleNamespace(TSE={}, OTC={}, OES={})

            def get(self, symbol: str, region: str = "TW") -> Any:
                return outer.contract(symbol)

            def __getattr__(self, item: str) -> Any:
                raise AttributeError(item)

        self.contracts = _C()
        self.Contracts = self.contracts

    def contract(self, code: str) -> Any:
        c = self._contracts.get(code)
        if c is None:
            c = types.SimpleNamespace(code=code, symbol=code, reference=1000.0, limit_up=1100.0, limit_down=900.0,
                                      update_date=datetime.now(TW_TZ).date().isoformat(), exchange="TSE")
            self._contracts[code] = c
        return c

    def snapshots(self, contracts: list[Any]) -> list[Any]:
        self.snapshots_calls += 1
        out = []
        for c in contracts:
            self.snapshot_symbols.append(c.code)
            if self.market == "TW":
                naive = self.snap_ts.astimezone(TW_TZ).replace(tzinfo=timezone.utc).timestamp()
            else:
                naive = self.snap_ts.timestamp()
            out.append(types.SimpleNamespace(
                code=c.code, close=self.snap_price, open=self.snap_price, high=self.snap_price,
                low=self.snap_price, change_rate=0.5, change_price=5.0, ts=int(naive * 1e9),
                total_volume=100, tick_type="", session="Regular",
            ))
        return out

    def update_status(self, *a: Any, **k: Any) -> None:
        self.update_status_calls += 1

    def list_trades(self) -> list[Any]:
        return []

    def usage(self) -> Any:
        self.usage_calls += 1
        return types.SimpleNamespace(connections=1, bytes=1024, limit_bytes=500 * 1024 * 1024,
                                     remaining_bytes=499 * 1024 * 1024)


def _connect_fake(broker: Any, api: _FakeSJApi) -> None:
    broker._api = api
    broker._connected = True
    broker._degraded = False
    if hasattr(broker, "_tw_account"):
        broker._tw_account = types.SimpleNamespace(account_id="9809999")
        broker._get_tw_contract = lambda sym, allow_refresh=True: api.contract(sym)  # type: ignore[method-assign]
    else:
        broker._us_account = types.SimpleNamespace(account_id="H-1")
        broker._get_us_contract = lambda sym: api.contract(sym)  # type: ignore[method-assign]


def _quiet(monkeypatch: pytest.MonkeyPatch, key: str) -> None:
    monkeypatch.setattr(quota_mod, "quote_quiet_period_key", lambda market="US", now_utc=None: key)


def test_watchlist_and_unsubscribed_kline_browsing_make_zero_snapshots(
    fake_net_tw: FakeFreeNet, monkeypatch: pytest.MonkeyPatch, tmp_path: Path
):
    _quiet(monkeypatch, "")  # intraday: free TWSE MIS real-time used for unsubscribed browsing
    mgr = AccountManager(db_path=tmp_path / "grid.db", enable_live_yahoo=True)
    eng = mgr.get_account("shioaji_tw_sim").engine
    eng.market_data.set_history_fallbacks([])
    eng.market_data._is_price_quiet_now = lambda: False  # type: ignore[method-assign]
    eff = eng.market_data._effective_market_date()
    api = _FakeSJApi("TW")
    _connect_fake(eng.broker, api)
    now_ms = int(time.time() * 1000)
    from backend.brokers.paper import TW_WATCHLIST_CATALOG

    for code in TW_WATCHLIST_CATALOG:
        fake_net_tw.series[f"{code}.TW"] = (_make_bars(eff, 600, close=100.0), [])
        fake_net_tw.mis_rows.append({"c": code, "z": "101.50", "y": "100.00", "o": "100.5", "tlong": str(now_ms)})

    items = eng.get_watchlist()
    assert len(items) >= len(TW_WATCHLIST_CATALOG)
    assert api.snapshots_calls == 0  # browsing 12 symbols NEVER burns SinoPac snapshots()
    row = next(i for i in items if i.symbol == "2330")
    assert row.price == 101.5 and row.source == "twse_mis" and not row.quote_unavailable

    payload = eng.get_symbol_kbars_payload("2454", range_key="5y")
    assert api.snapshots_calls == 0
    assert payload["history"]["bar_count"] > 300
    assert api.kbars.call_count == 0
    st = eng.broker.get_status()
    assert st.snapshot_requests == 0 and st.free_quote_requests > 0

    # A free MIS browse quote is display-only: the trade guard refuses it outright
    mis_q = eng.broker.get_browse_quote("2330")
    assert mis_q.source == "twse_mis"
    assert eng._is_quote_tradable(mis_q) is False


def test_subscribed_stream_reads_and_frozen_market_reads_do_not_repoll(monkeypatch: pytest.MonkeyPatch):
    md = MarketDataProvider(enable_live_yahoo=False, market="TW")
    b = ShioajiTWBroker(AppSettings(broker_type="shioaji_tw_sim", shioaji_simulation=True), md)
    api = _FakeSJApi("TW")
    _connect_fake(b, api)

    # Intraday: subscribed symbol (seeded once, then kept fresh by the push stream) -> 100 reads = 0 snapshots
    _quiet(monkeypatch, "")
    b.sync_subscriptions(["2330"])
    seed = api.snapshots_calls
    assert seed == 1  # seed-once on first subscription
    for _ in range(100):
        q = b.get_quote("2330")
        b.prefetch_quotes(["2330"])
        b.get_browse_quote("2330")
    assert q.source == "shioaji_tw" and q.price == 1050.0
    assert api.snapshots_calls == seed

    # Frozen market (after the close / weekend): an unsubscribed symbol's confirmed close is fetched ONCE,
    # then held for the whole frozen window even far beyond the normal 15s TTL.
    _quiet(monkeypatch, "TW:2026-12-07T01:02:00+00:00")
    # Latest completed session date the confirmed close must belong to (snapshot dated today >= this)
    monkeypatch.setattr(
        quota_mod,
        "get_market_session",
        lambda market="US": types.SimpleNamespace(effective_et_date_str="2000-01-01"),
    )
    api.snap_ts = datetime.now(timezone.utc) - timedelta(hours=3)
    before = api.snapshots_calls
    q1 = b.get_quote("2317")
    assert api.snapshots_calls == before + 1
    ts_m, qq = b._snap_cache["2317"]
    b._snap_cache["2317"] = (ts_m - 3600.0, qq)  # pretend it was fetched 1h ago inside the same window
    for _ in range(50):
        b.get_quote("2317")
        b.prefetch_quotes(["2317", "2330"])
    assert api.snapshots_calls == before + 1
    assert b.get_status().quiet_hold_hits > 0 and q1.price == 1050.0

    # When the next session can trade (quiet key changes / empty), the held quote expires normally
    _quiet(monkeypatch, "")
    b.get_quote("2317")
    assert api.snapshots_calls == before + 2


def test_frozen_market_monitor_ticks_stretch_usage_and_health_polling(monkeypatch: pytest.MonkeyPatch):
    md = MarketDataProvider(enable_live_yahoo=False, market="US")
    b = ShioajiUSBroker(AppSettings(broker_type="shioaji_sim", shioaji_simulation=True), md)
    api = _FakeSJApi("US")
    _connect_fake(b, api)
    now = time.monotonic()
    b._usage_cache = {"bytes": 1}
    b._usage_fetched_mono = now - 400.0  # > 5-min TTL
    b._last_broker_ok_mono = now - 400.0  # > 5-min health probe interval
    b._last_health_probe_mono = now - 400.0
    b._last_stream_mono = 0.0

    _quiet(monkeypatch, "US:2026-12-07T14:32:00+00:00")
    for _ in range(20):
        assert b.check_session_health() is True
    # Frozen + no live orders: `usage()` stretched to 30 min (0 calls); the tiny liveness probe still runs at
    # most once per 5 min (silent overnight drops still self-heal) — 20 monitor ticks => exactly 1 probe.
    assert api.usage_calls == 0
    assert api.update_status_calls == 1

    # Live orders tracked -> normal 5-min usage cadence restored even in a frozen window
    b._active_trades["X1"] = object()
    b.check_session_health()
    assert api.usage_calls == 1
    b._active_trades.clear()

    # Intraday -> normal 5-minute cadence
    _quiet(monkeypatch, "")
    b._usage_fetched_mono = time.monotonic() - 400.0
    b.check_session_health()
    assert api.usage_calls == 2


def test_monitor_reconcile_interval_stretched_only_when_frozen_and_idle(monkeypatch: pytest.MonkeyPatch):
    """`main.py` step 4 uses `broker._is_quiet_idle()` to stretch positions/balance reconcile to 30 min."""
    from backend import main as main_mod

    md = MarketDataProvider(enable_live_yahoo=False, market="TW")
    b = ShioajiTWBroker(AppSettings(broker_type="shioaji_tw_sim", shioaji_simulation=True), md)
    _quiet(monkeypatch, "TW:2026-12-07T01:02:00+00:00")
    assert b._is_quiet_idle() is True
    b._active_trades["T1"] = object()
    assert b._is_quiet_idle() is False  # open broker orders -> keep real-time reconcile
    b._active_trades.clear()
    _quiet(monkeypatch, "")
    assert b._is_quiet_idle() is False
    assert main_mod._QUIET_RECONCILE_INTERVAL_SEC == 1800
    src = (BACKEND_DIR / "main.py").read_text(encoding="utf-8")
    assert "_is_quiet_idle" in src and "max(recon_interval_sec, _QUIET_RECONCILE_INTERVAL_SEC)" in src


def test_trading_path_without_stream_gets_one_authoritative_snapshot_single_flight(monkeypatch: pytest.MonkeyPatch, tmp_path: Path):
    _quiet(monkeypatch, "")
    mgr = AccountManager(db_path=tmp_path / "grid.db", enable_live_yahoo=False)
    eng = mgr.get_account("shioaji_sim").engine
    api = _FakeSJApi("US")
    api.snap_price = 142.75
    _connect_fake(eng.broker, api)

    orig = api.snapshots

    def _slow(contracts: list[Any]) -> list[Any]:
        time.sleep(0.15)
        return orig(contracts)

    api.snapshots = _slow  # type: ignore[method-assign]
    results: list[Quote] = []
    threads = [threading.Thread(target=lambda: results.append(eng.broker.get_quote("NVDA"))) for _ in range(8)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    assert api.snapshots_calls == 1  # 8 concurrent trade-path readers -> ONE snapshots() call
    assert all(r.source == "shioaji_us" and r.price == 142.75 for r in results)
    assert eng._is_quote_tradable(results[0]) is True
    st = eng.broker.get_status()
    assert st.snapshot_requests == 1 and st.snapshot_symbols_requested == 1

    # Strict stale guard is NOT relaxed: a stale broker quote is refused for live execution
    stale = results[0].model_copy(update={"is_stale": True})
    assert eng._is_quote_tradable(stale) is False
    # Static placeholder never tradable either
    assert eng._is_quote_tradable(eng.market_data._fallback_quote("NVDA")) is False


def test_quote_quiet_period_key_windows():
    def k(market: str, y: int, mo: int, d: int, hh: int, mm: int, tz: Any) -> str:
        return quote_quiet_period_key(market, datetime(y, mo, d, hh, mm, tzinfo=tz).astimezone(timezone.utc))

    # TW: Thu 11:00 trading -> not quiet; Thu 14:40 after close -> quiet; Fri 15:00 & Sat & Mon 08:00 share one key
    assert k("TW", 2026, 12, 3, 11, 0, TW_TZ) == ""
    assert k("TW", 2026, 12, 3, 14, 20, TW_TZ) == ""  # fixed-price after-hours session still running
    thu = k("TW", 2026, 12, 3, 14, 40, TW_TZ)
    assert thu
    fri = k("TW", 2026, 12, 4, 15, 0, TW_TZ)
    assert fri and fri != thu
    assert k("TW", 2026, 12, 5, 12, 0, TW_TZ) == fri
    assert k("TW", 2026, 12, 7, 8, 0, TW_TZ) == fri
    assert k("TW", 2026, 12, 7, 8, 45, TW_TZ) == ""  # pre-open auction
    # US: weekend quiet; weekday overnight/extended sessions NOT quiet (SinoPac can print prices)
    assert k("US", 2026, 12, 5, 12, 0, ET_TZ)
    assert k("US", 2026, 12, 3, 22, 0, ET_TZ) == ""
    assert k("US", 2026, 12, 3, 11, 0, ET_TZ) == ""


def test_twse_mis_payload_parser():
    now = time.time()
    out = parse_twse_mis_payload(
        {"msgArray": [
            {"c": "2330", "z": "1055.0000", "y": "1050.0000", "o": "1052", "tlong": str(int(now * 1000))},
            {"c": "6488", "z": "-", "b": "300.5_300.0_", "y": "310", "tlong": str(int(now * 1000))},
            {"c": "9999", "z": "-", "y": "10"},
        ]},
        now_epoch=now,
    )
    assert out["2330"].price == 1055.0 and out["2330"].source == "twse_mis" and not out["2330"].is_stale
    assert round(out["2330"].change_pct, 2) == round((1055 - 1050) / 1050 * 100, 2)
    assert out["6488"].price == 300.5
    assert "9999" not in out


# ---------------------------------------------------------------------------
# 5. Custom ETF long-range synthesis with a late IPO constituent
# ---------------------------------------------------------------------------


def test_custom_etf_theme_long_range_clamps_to_common_range_for_late_ipo(fake_net_us: FakeFreeNet, tmp_path: Path):
    from backend.engine.etf_themes import BIPARTISAN_THEMES_BY_ID

    mgr = AccountManager(db_path=tmp_path / "grid.db", enable_live_yahoo=True)
    eng = mgr.get_account("paper").engine
    eng.market_data.set_history_fallbacks([])
    eng.market_data._is_price_quiet_now = lambda: False  # type: ignore[method-assign]
    eff = eng.market_data._effective_market_date()
    theme = BIPARTISAN_THEMES_BY_ID["bipartisan_chips"]
    syms = [str(c["symbol"]) for c in theme["constituents"]]
    late = syms[-1]
    for s in syms:
        n = 2 * 252 + 20 if s == late else 6 * 252  # `late` IPO'd ~2 years ago
        fake_net_us.series[s] = (_make_bars(eff, n, close=100.0), [])
    late_ipo_date = _weekday_dates_ending(eff, 2 * 252 + 20)[0]

    for rk in ("5y", "max"):
        res = eng.get_bipartisan_theme_kbars("bipartisan_chips", range_key=rk)
        assert res is not None and res["data_source"] == "yahoo"
        assert late in res["included_symbols"]
        assert res["coverage_start_date"] == late_ipo_date
        assert res["limited_by_listing"] is True
        assert res["bars"][0]["time"] >= late_ipo_date
        assert all(b["close"] > 0 and b["low"] > 0 for b in res["bars"])  # never zero-filled
        assert any(late in w and late_ipo_date in w for w in res["warnings"])
        assert res["range"] == rk

    # 1Y range is fully covered by every constituent -> no listing warning
    res_1y = eng.get_bipartisan_theme_kbars("bipartisan_chips", range_key="1y")
    assert res_1y is not None and res_1y["limited_by_listing"] is False
    start_1y = range_key_to_start_date("1y", datetime.now(ET_TZ).date())
    assert res_1y["bars"][0]["time"] >= start_1y  # type: ignore[operator]

    # Legacy days semantics unchanged
    res_30 = eng.get_bipartisan_theme_kbars("bipartisan_chips", days=30)
    assert res_30 is not None and len(res_30["bars"]) == 30
