"""Comprehensive tests for GridTrader Safe Self-Recovery Architecture."""

from __future__ import annotations

import asyncio
import sqlite3
import time
import types
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any

import httpx
import pytest

from backend import main as main_mod
from backend.brokers.base import BrokerOrderRequest, BrokerOrderResult, BrokerOrderUpdate
from backend.brokers.paper import MarketDataProvider
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.database import Database
from backend.engine.strategy_engine import StrategyEngine
from backend.models import AppSettings, CreateBotRequest, OrderRecord, QueuedCompensationOrder
from backend.notifier import format_event_telegram_html, send_telegram_message


class _StubLiveBroker:
    """Minimal controllable non-paper broker for deterministic self-recovery tests."""

    broker_type = "shioaji_sim"

    def __init__(self, md: MarketDataProvider) -> None:
        self.md = md
        self.healthy = True
        self.connected = True
        self.order_updates: dict[str, BrokerOrderUpdate] = {}
        self.placed_orders: list[tuple[str, BrokerOrderRequest]] = []
        self._seq = 0

    def connect(self):
        return self.get_status()

    def disconnect(self) -> None:
        return None

    def get_status(self):
        return types.SimpleNamespace(
            broker_type="shioaji_sim",
            connected=self.connected,
            account_id="H-SIM-TEST",
            mode_label="永豐模擬",
            shioaji_installed=True,
            supports_us_subbrokerage=True,
            degraded=not self.healthy,
            quote_fallback_active=False,
            message="ok" if self.healthy else "degraded",
        )

    def is_healthy(self) -> bool:
        return bool(self.connected and self.healthy)

    def check_session_health(self) -> bool:
        return self.is_healthy()

    def ensure_connected(self) -> bool:
        return self.is_healthy()

    def prefetch_quotes(self, symbols: list[str]) -> None:
        return None

    def get_quote(self, symbol: str):
        q = self.md.get_quote(symbol)
        if q.source == "simulated_tick":
            return q.model_copy(update={"source": "shioaji_us", "is_override": False, "is_stale": False})
        return q

    def get_kbars(self, symbol: str, days: int = 120):
        return self.md.get_kbars(symbol, days=days)

    def place_order(self, req: BrokerOrderRequest) -> BrokerOrderResult:
        self._seq += 1
        oid = f"SJ-REC-{self._seq}"
        self.placed_orders.append((oid, req))
        self.order_updates[oid] = BrokerOrderUpdate(
            broker_order_id=oid,
            symbol=req.symbol,
            action=req.action,
            status="submitted",
            order_qty=req.quantity,
            filled_qty=0,
            avg_fill_price=None,
            limit_price=req.limit_price,
            deals_qty=0,
            price_is_tentative=False,
            message="Submitted",
        )
        return BrokerOrderResult(
            broker_order_id=oid,
            status="submitted",
            fill_price=None,
            notional_usd=round(req.limit_price * req.quantity, 2),
            fee_usd=0.0,
            message="Submitted",
        )

    def sync_open_orders(self, order_ids: list[str]) -> dict[str, BrokerOrderUpdate]:
        return {oid: self.order_updates[oid] for oid in order_ids if oid in self.order_updates}

    def list_all_trades(self) -> list[BrokerOrderUpdate]:
        return list(self.order_updates.values())

    def cancel_order(self, broker_order_id: str) -> tuple[bool, str]:
        if broker_order_id in self.order_updates:
            self.order_updates[broker_order_id].status = "cancelled"
        return True, "cancelled"

    def list_positions(self):
        return []

    def get_account_balance(self):
        return None

    def set_order_callback(self, callback) -> None:
        return None

    def set_sync_trigger(self, trigger) -> None:
        return None


def _make_paper_engine(tmp_path: Path) -> tuple[Database, MarketDataProvider, StrategyEngine]:
    db = Database(tmp_path / "rec.db", fixed_mode="paper")
    md = MarketDataProvider(enable_live_yahoo=False, allow_overrides=True)
    eng = StrategyEngine(db=db, market_data=md, auto_connect=True)
    s = db.get_settings()
    s.enforce_rth_in_paper = False
    s.velocity_guard_enabled = False
    db.save_settings(s)
    return db, md, eng


def _make_live_engine(tmp_path: Path) -> tuple[Database, MarketDataProvider, _StubLiveBroker, StrategyEngine]:
    db = Database(tmp_path / "rec_live.db", fixed_mode="shioaji_sim")
    md = MarketDataProvider(enable_live_yahoo=False, allow_overrides=True)
    eng = StrategyEngine(db=db, market_data=md, auto_connect=False)
    live = _StubLiveBroker(md)
    eng.broker = live  # type: ignore[assignment]
    s = db.get_settings()
    s.velocity_guard_enabled = False
    db.save_settings(s)
    eng.get_market_session = lambda settings=None: types.SimpleNamespace(  # type: ignore[method-assign]
        is_rth=True,
        can_execute_rth_now=True,
        session="rth",
        et_date_str="2026-12-03",
        next_rth_exec_iso="2026-12-03T14:35:00+00:00",
        next_rth_exec_tw="22:35",
        is_preopen_digest_window=False,
    )
    return db, md, live, eng


# 1. Bot auto-reject cooldown safe self-recovery (and strict user-pause boundary!)
def test_bot_reject_cooldown_safe_auto_recovery_and_user_pause_boundary(tmp_path: Path):
    db, md, live, eng = _make_live_engine(tmp_path)
    md.set_override("NVDA", 120.0)
    md.set_override("AVGO", 180.0)
    pools = db.get_pools()
    pools.broker_cash_usd = 50000.0
    db.save_pools(pools)

    bot = eng.create_bot(
        CreateBotRequest(
            symbol="NVDA",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=False,
        )
    )
    user_paused_bot = eng.create_bot(
        CreateBotRequest(
            symbol="AVGO",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=False,
        )
    )
    eng.toggle_bot_pause(user_paused_bot.id, paused=True)
    up = db.get_bot(user_paused_bot.id)
    assert up is not None and up.pause_reason == "user"

    # Trigger 3 rejections -> enters recoverable cooldown pause (15m)
    for _ in range(3):
        b_cur = db.get_bot(bot.id)
        assert b_cur is not None
        eng._record_bot_rejection(b_cur, "TEMP_COLLAR")
        db.save_bot(b_cur)

    b_paused = db.get_bot(bot.id)
    assert b_paused is not None
    assert b_paused.is_paused is True
    assert b_paused.pause_reason == "auto_reject_cooldown"
    assert b_paused.auto_resume_at is not None

    # Before cooldown elapses -> MUST remain paused
    eng.evaluate_all_bots()
    assert db.get_bot(bot.id).is_paused is True

    # Expire cooldown, BUT broker unhealthy -> MUST remain safely paused!
    b_paused = db.get_bot(bot.id)
    b_paused.auto_resume_at = (datetime.now(timezone.utc) - timedelta(seconds=5)).isoformat()
    db.save_bot(b_paused)
    live.healthy = False
    eng.evaluate_all_bots()
    assert db.get_bot(bot.id).is_paused is True

    # Broker healthy, BUT kill switch active -> MUST remain safely paused!
    live.healthy = True
    eng.set_emergency_kill_latch(True)
    eng.evaluate_all_bots()
    assert db.get_bot(bot.id).is_paused is True
    eng.set_emergency_kill_latch(False)

    # Broker healthy + no kill switch + tradable quote -> MUST safely auto-recover!
    evs = eng.evaluate_all_bots()
    rec_evs = [e for e in evs if e.get("event") == "bot_auto_recovered"]
    assert len(rec_evs) == 1
    assert "自動安全恢復" in (format_event_telegram_html(rec_evs[0]) or "")
    b_after = db.get_bot(bot.id)
    assert b_after is not None
    assert b_after.is_paused is False
    assert b_after.pause_reason is None
    assert b_after.consecutive_rejects == 0
    assert b_after.auto_recovery_attempts == 1

    # User-paused bot MUST NEVER be auto-resumed even if someone tampers auto_resume_at
    up_after = db.get_bot(user_paused_bot.id)
    assert up_after is not None and up_after.is_paused is True and up_after.pause_reason == "user"

    # Next rejection wave escalates cooldown to 30m (auto_recovery_attempts == 1 -> 15 * 2 = 30m)
    for _ in range(3):
        b_cur = db.get_bot(bot.id)
        eng._record_bot_rejection(b_cur, "TEMP_COLLAR_2")
        db.save_bot(b_cur)
    b_esc = db.get_bot(bot.id)
    assert b_esc is not None and b_esc.auto_resume_at is not None
    dt_esc = datetime.fromisoformat(b_esc.auto_resume_at)
    mins_ahead = (dt_esc - datetime.now(timezone.utc)).total_seconds() / 60.0
    assert 28.0 <= mins_ahead <= 31.0


# 2. Compensation queue defers (does not destroy!) orders of auto_reject_cooldown bots
def test_compensation_queue_defers_auto_cooldown_bot_instead_of_destroying(tmp_path: Path):
    db, md, eng = _make_paper_engine(tmp_path)
    md.set_override("SMH", 220.0)
    pools = db.get_pools()
    pools.broker_cash_usd = 30000.0
    db.save_pools(pools)

    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=False,
        )
    )
    b = db.get_bot(bot.id)
    b.is_paused = True
    b.status = "paused"
    b.pause_reason = "auto_reject_cooldown"
    b.auto_resume_at = (datetime.now(timezone.utc) + timedelta(minutes=15)).isoformat()
    db.save_bot(b)

    comp = QueuedCompensationOrder(
        id="comp-defer-1",
        source="bot",
        bot_id=bot.id,
        bot_name=bot.name,
        execution_mode="full_auto",
        symbol="SMH",
        action="BUY",
        leg_type="tranche",
        leg_index=1,
        cycle_count=1,
        quantity=5,
        original_trigger_price=220.0,
        budget_cap_usd=2500.0,
        reason="off-hours queue",
        status="queued",
        created_at=datetime.now(timezone.utc).isoformat(),
    )
    db.save_compensation_order(comp)

    eng.process_compensation_queue(force_simulate_open=True)
    # MUST stay queued (NOT cancelled_user!)
    after = db.get_compensation_order("comp-defer-1")
    assert after is not None and after.status == "queued"


# 3. Tier 3 trailing stop safe cooldown recovery (still blocks >8% flash crash!)
def test_tier3_trailing_stop_safe_cooldown_recovery_and_crash_guard(tmp_path: Path):
    db, md, live, eng = _make_live_engine(tmp_path)
    md.set_override("GRID", 100.0)
    pools = db.get_pools()
    pools.broker_cash_usd = 50000.0
    db.save_pools(pools)

    bot = eng.create_bot(
        CreateBotRequest(
            symbol="GRID",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[100],
            buy_drops_pct=[0],
            tp1_pct=15.0,
            tp2_pct=25.0,
            trailing_stop_pct=10.0,
            immediate_first_tranche=True,
        )
    )
    # Fill buy + TP1 + TP2 to arm Tier 3 at high $150 (stop line $135)
    for px in (None, 120.0, 150.0):
        if px is not None:
            md.set_override("GRID", px)
            eng.evaluate_all_bots()
        o = db.list_open_orders()[0]
        live.order_updates[o.broker_order_id].status = "filled"
        live.order_updates[o.broker_order_id].filled_qty = o.quantity
        live.order_updates[o.broker_order_id].avg_fill_price = px or 100.0
        eng.sync_broker_orders()

    b = db.get_bot(bot.id)
    assert b.trailing_armed is True
    # Legacy rows from the removed reprice machine (3-attempt cap, 8% anti-crash anchor, 5-min cooldown)
    b.tp_tiers[2].reprice_attempts = 99
    b.tp_tiers[2].reprice_anchor_price = 135.0
    b.tp_tiers[2].reprice_et_date = "2026-12-03"
    b.tp_tiers[2].reprice_cooldown_until = (datetime.now(timezone.utc) - timedelta(seconds=10)).isoformat()
    db.save_bot(b)

    # Wave 2 (A2): a flash crash >8% below the stop line is NOT a reason to stop protecting — the exit sells
    md.set_override("GRID", 120.0)
    placed_before = len(live.placed_orders)
    evs = eng.evaluate_all_bots()
    assert len(live.placed_orders) == placed_before + 1
    assert live.placed_orders[-1][1].action == "SELL" and live.placed_orders[-1][1].limit_price == round(120.0 * 0.995, 2)
    assert not any(e.get("event") == "trailing_stop_unfilled_alert" for e in evs)
    assert db.get_bot(bot.id).tp_tiers[2].status == "exiting"


# 4. Per-bot fault isolation in evaluate_all_bots()
def test_evaluate_all_bots_isolates_failing_bot_and_recovers(tmp_path: Path):
    db, md, eng = _make_paper_engine(tmp_path)
    md.set_override("NVDA", 100.0)
    md.set_override("AVGO", 100.0)
    pools = db.get_pools()
    pools.broker_cash_usd = 50000.0
    db.save_pools(pools)

    b_bad = eng.create_bot(
        CreateBotRequest(
            symbol="NVDA",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=5000.0,
            tranche_weights=[100],
            buy_drops_pct=[0],
            immediate_first_tranche=False,
        )
    )
    b_good = eng.create_bot(
        CreateBotRequest(
            symbol="AVGO",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=5000.0,
            tranche_weights=[100],
            buy_drops_pct=[0],
            immediate_first_tranche=False,
        )
    )

    orig_eval = eng.evaluate_bot
    fail_bad = {"on": True}

    def flaky_eval(bot, now_ts=None):
        if bot.id == b_bad.id and fail_bad["on"]:
            raise RuntimeError("simulated single-bot crash")
        return orig_eval(bot, now_ts=now_ts)

    eng.evaluate_bot = flaky_eval  # type: ignore[method-assign]

    # Tick 1: b_bad crashes, b_good MUST STILL execute and buy!
    evs1 = eng.evaluate_all_bots()
    assert any(e.get("event") == "order_filled" and (e.get("order") or {}).get("symbol") == "AVGO" for e in evs1)
    assert db.get_bot(b_good.id).total_shares > 0

    # Tick 2: 2nd consecutive failure -> emits bot_eval_error
    evs2 = eng.evaluate_all_bots()
    assert any(e.get("event") == "bot_eval_error" and e.get("bot_id") == b_bad.id for e in evs2)

    # Tick 3: b_bad stops crashing -> recovers and emits bot_eval_recovered!
    fail_bad["on"] = False
    evs3 = eng.evaluate_all_bots()
    assert any(e.get("event") == "bot_eval_recovered" and e.get("bot_id") == b_bad.id for e in evs3)
    assert db.get_bot(b_bad.id).total_shares > 0


# 5. Shioaji overflow guard, event callback disconnect detection, and idle session health probe
def test_shioaji_self_healing_overflow_event_and_idle_probe():
    md = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    broker = ShioajiUSBroker(AppSettings(shioaji_simulation=True), md)

    # A) Multi-week outage reconnect_attempts=5000 MUST NOT raise OverflowError!
    broker._reconnect_attempts = 5000
    broker._next_reconnect_mono = 0.0
    broker.connect = lambda: broker.get_status()  # type: ignore[method-assign]
    assert broker.ensure_connected() is False
    assert broker._next_reconnect_mono > time.monotonic()

    # B) Disconnect event callback immediately marks _degraded=True
    broker._connected = True
    broker._degraded = False
    broker._us_account = object()
    broker._api = types.SimpleNamespace(
        update_status=lambda *_a, **_k: (_ for _ in ()).throw(RuntimeError("socket reset")),
        list_trades=lambda: [],
        list_positions=lambda *_a: (_ for _ in ()).throw(RuntimeError("session dead")),
    )
    broker._on_shioaji_event(0, 12, "Session Disconnected", "Disconnected")
    assert broker._degraded is True
    assert broker.is_healthy() is False

    # C) Idle session probe catches silent overnight disconnect even with 0 open orders
    broker._degraded = False
    broker._connected = True
    broker._last_broker_ok_mono = time.monotonic() - 400.0
    broker._last_health_probe_mono = 0.0
    assert broker.check_session_health() is False
    assert broker._degraded is True

    # D) 3 consecutive list_positions exceptions escalate to degraded + disconnected
    broker._degraded = False
    broker._connected = True
    broker._consecutive_sync_errors = 0
    for _ in range(3):
        assert broker.list_positions() is None
    assert broker._degraded is True
    assert broker._connected is False


# 6. SQLite transient lock auto-retry BEFORE yielding transaction
def test_database_begin_immediate_transient_lock_auto_recovers():
    class FlakyConn:
        def __init__(self, fail_times: int, msg: str = "database is locked") -> None:
            self.fail_times = fail_times
            self.msg = msg
            self.calls = 0

        def execute(self, sql: str):
            self.calls += 1
            if self.calls <= self.fail_times:
                raise sqlite3.OperationalError(self.msg)
            return None

    conn_ok = FlakyConn(fail_times=2)
    Database._begin_immediate_with_retry(conn_ok, max_attempts=3)  # type: ignore[arg-type]
    assert conn_ok.calls == 3

    conn_perm = FlakyConn(fail_times=3, msg="disk I/O error")
    with pytest.raises(sqlite3.OperationalError):
        Database._begin_immediate_with_retry(conn_perm, max_attempts=3)  # type: ignore[arg-type]
    # Permanent non-lock error MUST fail immediately on attempt 1
    assert conn_perm.calls == 1


# 7. Yahoo multi-host failover promotes working host
def test_market_data_yahoo_multi_host_failover(monkeypatch: pytest.MonkeyPatch):
    md = MarketDataProvider(enable_live_yahoo=True, allow_overrides=False)
    tried_urls: list[str] = []

    def fake_get(url: str, **_kwargs):
        tried_urls.append(url)
        if "query1.finance.yahoo.com" in url:
            raise httpx.ConnectTimeout("query1 timeout")
        return types.SimpleNamespace(
            status_code=200,
            json=lambda: {
                "chart": {
                    "result": [
                        {
                            "timestamp": [1733000000, 1733086400],
                            "meta": {"regularMarketPrice": 142.5, "chartPreviousClose": 140.0},
                            "indicators": {
                                "quote": [
                                    {
                                        "open": [139.0, 141.0],
                                        "high": [141.0, 143.0],
                                        "low": [138.0, 140.5],
                                        "close": [140.0, 142.5],
                                        "volume": [1000, 1200],
                                    }
                                ]
                            },
                        }
                    ]
                }
            },
        )

    monkeypatch.setattr(httpx, "get", fake_get)
    q = md._fetch_yahoo_quote("NVDA")
    assert q is not None and q.price == 142.5 and q.source == "yahoo"
    assert len(tried_urls) == 2
    assert "query1" in tried_urls[0] and "query2" in tried_urls[1]
    assert md._preferred_yahoo_idx == 1


# 8. Telegram transient retry recovers on 429/503 and stops immediately on 401
def test_telegram_transient_retry_and_permanent_stop(monkeypatch: pytest.MonkeyPatch):
    calls: list[int] = []

    class FakeClient:
        def __init__(self, responses: list[Any]):
            self.responses = responses

        async def __aenter__(self):
            return self

        async def __aexit__(self, *args):
            return False

        async def post(self, _url: str, json=None):
            idx = len(calls)
            calls.append(idx)
            nxt = self.responses[min(idx, len(self.responses) - 1)]
            if isinstance(nxt, Exception):
                raise nxt
            return nxt

    s = AppSettings(telegram_bot_token="123:abc", telegram_chat_id="999")

    # Transient 503 + ConnectError -> 200 OK
    transient_resps = [
        types.SimpleNamespace(status_code=503, text="Service Unavailable", json=lambda: {}),
        httpx.ConnectError("network blip"),
        types.SimpleNamespace(status_code=200, text="ok", json=lambda: {"ok": True}),
    ]
    monkeypatch.setattr(httpx, "AsyncClient", lambda **_kw: FakeClient(transient_resps))
    ok, _msg = asyncio.run(send_telegram_message(s, "hello", max_attempts=3))
    assert ok is True
    assert len(calls) == 3

    # Permanent 401 -> must NOT retry
    calls.clear()
    perm_resps = [types.SimpleNamespace(status_code=401, text="Unauthorized", json=lambda: {})]
    monkeypatch.setattr(httpx, "AsyncClient", lambda **_kw: FakeClient(perm_resps))
    ok2, _msg2 = asyncio.run(send_telegram_message(s, "hello", max_attempts=3))
    assert ok2 is False
    assert len(calls) == 1


# 9. Supervisor watchdog respawns dead AND stalled monitors + dead Telegram worker
def test_monitor_watchdog_respawns_dead_and_stalled_tasks(monkeypatch: pytest.MonkeyPatch):
    async def _run():
        orig_tasks = dict(main_mod._monitor_tasks)
        orig_hb = dict(main_mod._monitor_heartbeats)
        orig_hb_mono = dict(main_mod._monitor_heartbeat_mono)
        orig_started = dict(main_mod._monitor_started_ts)
        orig_tg = main_mod._telegram_task
        orig_shutdown = main_mod._monitor_shutdown
        orig_grace = main_mod._watchdog_resume_grace_until_mono
        spawned: list[str] = []

        async def _dummy_forever():
            await asyncio.sleep(60)

        def fake_spawn_monitor(acct_id: str, force_replace: bool = False):
            spawned.append(f"mon:{acct_id}")
            t = asyncio.create_task(_dummy_forever())
            main_mod._monitor_tasks[acct_id] = t
            main_mod._touch_monitor_heartbeat(acct_id)
            return t

        def fake_spawn_tg(force_replace: bool = False):
            spawned.append("tg")
            t = asyncio.create_task(_dummy_forever())
            main_mod._telegram_task = t
            return t

        monkeypatch.setattr(main_mod, "_spawn_supervised_monitor", fake_spawn_monitor)
        monkeypatch.setattr(main_mod, "_spawn_supervised_telegram_worker", fake_spawn_tg)

        try:
            main_mod._monitor_shutdown = False
            main_mod._watchdog_resume_grace_until_mono = 0.0
            # Dead telegram task
            dead_tg = asyncio.create_task(asyncio.sleep(0))
            await dead_tg
            main_mod._telegram_task = dead_tg

            # One dead monitor (paper), one stalled monitor (shioaji_live), two healthy monitors
            dead_mon = asyncio.create_task(asyncio.sleep(0))
            await dead_mon
            stalled_mon = asyncio.create_task(_dummy_forever())
            ok_sim = asyncio.create_task(_dummy_forever())
            ok_ibkr = asyncio.create_task(_dummy_forever())

            now_ts = time.time()
            now_mono = time.monotonic()
            main_mod._monitor_tasks.clear()
            main_mod._monitor_tasks.update(
                {
                    "paper": dead_mon,
                    "shioaji_live": stalled_mon,
                    "shioaji_sim": ok_sim,
                    "ibkr": ok_ibkr,
                }
            )
            main_mod._monitor_heartbeats.clear()
            main_mod._monitor_heartbeats.update(
                {
                    "paper": now_ts,
                    "shioaji_live": now_ts - 300.0,
                    "shioaji_sim": now_ts,
                    "ibkr": now_ts,
                }
            )
            main_mod._monitor_heartbeat_mono.clear()
            main_mod._monitor_heartbeat_mono.update(
                {
                    "paper": now_mono,
                    "shioaji_live": now_mono - 300.0,  # stalled > 180s!
                    "shioaji_sim": now_mono,
                    "ibkr": now_mono,
                }
            )

            actions = await main_mod._run_monitor_watchdog_once()
            await asyncio.sleep(0)

            assert "respawned:telegram-worker" in actions
            assert "respawned_dead:paper" in actions
            assert "respawned_stalled:shioaji_live" in actions
            assert stalled_mon.cancelled() is True
            assert "tg" in spawned and "mon:paper" in spawned and "mon:shioaji_live" in spawned
            assert "mon:shioaji_sim" not in spawned
            assert "mon:ibkr" not in spawned
        finally:
            for t in list(main_mod._monitor_tasks.values()):
                if not t.done():
                    t.cancel()
            if main_mod._telegram_task is not None and not main_mod._telegram_task.done():
                main_mod._telegram_task.cancel()
            await asyncio.sleep(0)
            main_mod._monitor_tasks.clear()
            main_mod._monitor_tasks.update(orig_tasks)
            main_mod._monitor_heartbeats.clear()
            main_mod._monitor_heartbeats.update(orig_hb)
            main_mod._monitor_heartbeat_mono.clear()
            main_mod._monitor_heartbeat_mono.update(orig_hb_mono)
            main_mod._monitor_started_ts.clear()
            main_mod._monitor_started_ts.update(orig_started)
            main_mod._telegram_task = orig_tg
            main_mod._monitor_shutdown = orig_shutdown
            main_mod._watchdog_resume_grace_until_mono = orig_grace

    asyncio.run(_run())


# 10. R1-P1-1 & R1-P1-2: Explicit user pause upgrades cooldown AND late broker rejection NEVER overrides user pause!
def test_r1_p1_1_and_p1_2_user_pause_beats_cooldown_and_late_reject(tmp_path: Path):
    db, md, live, eng = _make_live_engine(tmp_path)
    md.set_override("NVDA", 120.0)
    pools = db.get_pools()
    pools.broker_cash_usd = 50000.0
    db.save_pools(pools)

    bot = eng.create_bot(
        CreateBotRequest(
            symbol="NVDA",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=False,
        )
    )
    # Put bot into auto_reject_cooldown with a deferred compensation order
    for _ in range(3):
        b = db.get_bot(bot.id)
        eng._record_bot_rejection(b, "COLLAR")
        db.save_bot(b)
    comp = QueuedCompensationOrder(
        id="comp-upgrade-1",
        source="bot",
        bot_id=bot.id,
        bot_name=bot.name,
        execution_mode="full_auto",
        symbol="NVDA",
        action="BUY",
        leg_type="tranche",
        leg_index=1,
        cycle_count=1,
        quantity=5,
        original_trigger_price=120.0,
        budget_cap_usd=2500.0,
        reason="off-hours",
        status="queued",
        created_at=datetime.now(timezone.utc).isoformat(),
    )
    db.save_compensation_order(comp)

    # P1-1: User clicks Pause (paused=True) while bot is already paused in auto_reject_cooldown -> MUST upgrade to permanent user pause & cancel deferred comp!
    upgraded = eng.toggle_bot_pause(bot.id, paused=True)
    assert upgraded is not None
    assert upgraded.is_paused is True
    assert upgraded.pause_reason == "user"
    assert upgraded.auto_resume_at is None
    assert db.get_compensation_order("comp-upgrade-1").status == "cancelled_user"

    # P1-2: Late broker rejection arrives on an already user-paused bot -> MUST NOT convert pause_reason to auto_reject_cooldown!
    b_user = db.get_bot(bot.id)
    b_user.consecutive_rejects = 2
    eng._record_bot_rejection(b_user, "LATE_REJECT")
    db.save_bot(b_user)
    b_after = db.get_bot(bot.id)
    assert b_after.is_paused is True
    assert b_after.pause_reason == "user"
    assert b_after.auto_resume_at is None


# 11. R1-P1-3 & R1-P1-4: Tier 3 preserves original crash anchor across recovery AND never goes dead after 3rd cancel!
def test_r1_p1_3_and_p1_4_tier3_anchor_never_compounds_and_never_goes_dead(tmp_path: Path):
    db, md, live, eng = _make_live_engine(tmp_path)
    md.set_override("GRID", 100.0)
    pools = db.get_pools()
    pools.broker_cash_usd = 50000.0
    db.save_pools(pools)

    bot = eng.create_bot(
        CreateBotRequest(
            symbol="GRID",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[100],
            buy_drops_pct=[0],
            tp1_pct=15.0,
            tp2_pct=25.0,
            trailing_stop_pct=10.0,
            immediate_first_tranche=True,
        )
    )
    for px in (None, 120.0, 150.0):
        if px is not None:
            md.set_override("GRID", px)
            eng.evaluate_all_bots()
        o = db.list_open_orders()[0]
        live.order_updates[o.broker_order_id].status = "filled"
        live.order_updates[o.broker_order_id].filled_qty = o.quantity
        live.order_updates[o.broker_order_id].avg_fill_price = px or 100.0
        eng.sync_broker_orders()

    # Wave 2 (A2): a legacy "dead" Tier 3 (cap reached, no cooldown) never stays dead — it exits right away
    b_dead = db.get_bot(bot.id)
    b_dead.tp_tiers[2].status = "armed"
    b_dead.tp_tiers[2].reprice_attempts = 3
    b_dead.tp_tiers[2].reprice_cooldown_until = None
    b_dead.tp_tiers[2].reprice_anchor_price = 135.0
    db.save_bot(b_dead)
    placed0 = len(live.placed_orders)
    md.set_override("GRID", 129.0)  # <= $135 stop line
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == placed0 + 1

    # Cancelled outside GridTrader, then a drop to $116 (14% below the line): re-placed, never blocked by an 8% floor
    o_rec = db.list_open_orders()[0]
    live.order_updates[o_rec.broker_order_id].status = "cancelled"
    eng.sync_broker_orders()
    md.set_override("GRID", 116.0)
    evs_crash = eng.evaluate_all_bots()
    assert len(live.placed_orders) == placed0 + 2
    assert live.placed_orders[-1][1].limit_price == round(116.0 * 0.995, 2)
    assert not any(e.get("event") == "trailing_stop_unfilled_alert" for e in evs_crash)


# 12. R1-P1-6, P2-1, P2-5, P2-6: Shioaji bad-symbol isolation, official event codes (1/2/12 down, 0/13 up), generation isolation, zero Yahoo block
def test_r1_shioaji_bad_symbol_official_event_codes_and_gen_isolation():
    md = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    broker = ShioajiUSBroker(AppSettings(shioaji_simulation=True), md)
    broker._connected = True
    broker._degraded = False
    broker._session_gen = 5
    broker._us_account = object()
    probe_calls = {"n": 0}
    sync_calls = {"n": 0}
    broker.set_sync_trigger(lambda: sync_calls.__setitem__("n", sync_calls["n"] + 1))

    class _FakeContracts:
        def get(self, sym: str, region: str = "US"):
            if sym == "ZZZZ":
                return None
            return types.SimpleNamespace(code=sym)

    broker._api = types.SimpleNamespace(
        contracts=_FakeContracts(),
        snapshots=lambda _c: (_ for _ in ()).throw(RuntimeError("snapshot glitch")),
        update_status=lambda *_a: probe_calls.__setitem__("n", probe_calls["n"] + 1),
        list_trades=lambda: [],
    )

    # P1-6: Looking up unsupported symbol ZZZZ 5 times MUST NOT degrade the broker!
    for _ in range(5):
        broker.get_quote("ZZZZ")
    assert broker.is_healthy() is True

    # P1-6 & P2-6: Even when 2 distinct symbols fail snapshots, if trade-session probe succeeds, broker stays healthy!
    broker.get_quote("NVDA")
    broker.get_quote("AVGO")
    assert probe_calls["n"] == 1
    assert broker.is_healthy() is True

    # P2-1: Event code 13 = ReconnectedNotice (NOT disconnect!), 16 = SubscribeOK (info), 1 & 12 = down!
    broker._on_shioaji_event(0, 13, "Reconnected", "ReconnectedNotice", expected_gen=5)
    assert broker.is_healthy() is True
    broker._on_shioaji_event(0, 16, "SubOK", "SubscribeOK", expected_gen=5)
    assert broker.is_healthy() is True
    # P2-6: Stale disconnect from old session gen=4 MUST be ignored!
    broker._on_shioaji_event(0, 1, "Old Down", "DownError", expected_gen=4)
    assert broker.is_healthy() is True
    # Current session gen=5 code 12 = down -> degraded, then code 13 = reconnected -> triggers sync!
    broker._on_shioaji_event(0, 12, "Reconnecting", "ReconnectingNotice", expected_gen=5)
    assert broker._degraded is True
    broker._on_shioaji_event(0, 13, "Reconnected", "ReconnectedNotice", expected_gen=5)
    time.sleep(0.05)
    assert sync_calls["n"] >= 1


# 13. R1-P2-2: evaluate_all_bots isolates sync_broker_orders errors AND surfaces them via get_last_eval_stage_errors()
def test_r1_p2_2_evaluate_all_bots_surfaces_stage_errors(tmp_path: Path):
    db, md, eng = _make_paper_engine(tmp_path)
    eng.sync_broker_orders = lambda: (_ for _ in ()).throw(RuntimeError("corrupt orders row"))  # type: ignore[method-assign]
    eng.evaluate_all_bots()
    errs = eng.get_last_eval_stage_errors()
    assert any("sync_broker_orders" in e and "corrupt orders row" in e for e in errs)


# 14. R1-P2-7 & P3-4: Telegram ReadTimeout does NOT retry (no dupes), long 429 retry_after returns full delay
def test_r1_telegram_read_timeout_no_dupe_and_429_full_retry_after(monkeypatch: pytest.MonkeyPatch):
    calls: list[int] = []

    class FakeClient:
        def __init__(self, resp_or_exc: Any):
            self.resp_or_exc = resp_or_exc

        async def __aenter__(self):
            return self

        async def __aexit__(self, *args):
            return False

        async def post(self, _url: str, json=None):
            calls.append(1)
            if isinstance(self.resp_or_exc, Exception):
                raise self.resp_or_exc
            return self.resp_or_exc

    from backend.notifier import send_telegram_message_detailed

    s = AppSettings(telegram_bot_token="123:abc", telegram_chat_id="999")

    # P3-4: ReadTimeout -> 1 attempt only, retryable=False (prevent duplicate Telegram message!)
    monkeypatch.setattr(httpx, "AsyncClient", lambda **_kw: FakeClient(httpx.ReadTimeout("read timed out")))
    ok, _msg, retryable, _ra = asyncio.run(send_telegram_message_detailed(s, "hi", max_attempts=3))
    assert ok is False and retryable is False and len(calls) == 1

    # P2-7: 429 retry_after=30 -> 1 attempt, retryable=True, retry_after=30.0 for worker requeue!
    calls.clear()
    resp_429 = types.SimpleNamespace(
        status_code=429,
        text="Too Many Requests",
        json=lambda: {"parameters": {"retry_after": 30}},
    )
    monkeypatch.setattr(httpx, "AsyncClient", lambda **_kw: FakeClient(resp_429))
    ok2, _msg2, retryable2, ra2 = asyncio.run(send_telegram_message_detailed(s, "hi", max_attempts=3))
    assert ok2 is False and retryable2 is True and ra2 == 30.0 and len(calls) == 1


# 15. R1-P1-5 & P2-3 & P3-1: Watchdog detects hung in-flight steps & ignores stall during sleep grace; spawn dedupes!
def test_r1_watchdog_hung_step_detection_sleep_grace_and_cancel_handoff(monkeypatch: pytest.MonkeyPatch):
    async def _run():
        orig_tasks = dict(main_mod._monitor_tasks)
        orig_hb_m = dict(main_mod._monitor_heartbeat_mono)
        orig_grace = main_mod._watchdog_resume_grace_until_mono
        orig_tg = main_mod._telegram_task
        orig_shutdown = main_mod._monitor_shutdown
        delivered: list[Any] = []

        async def _dummy_forever():
            await asyncio.sleep(60)

        try:
            main_mod._monitor_shutdown = False
            ok_tasks = {aid: asyncio.create_task(_dummy_forever()) for aid in ("shioaji_live", "shioaji_sim", "ibkr", "paper")}
            main_mod._monitor_tasks.clear()
            main_mod._monitor_tasks.update(ok_tasks)
            main_mod._telegram_task = asyncio.create_task(_dummy_forever())
            now_m = time.monotonic()
            for aid in ok_tasks:
                main_mod._monitor_heartbeat_mono[aid] = now_m - 300.0

            # P2-3: During sleep grace window, watchdog MUST NOT cancel monitors!
            main_mod._watchdog_resume_grace_until_mono = now_m + 60.0
            actions_grace = await main_mod._run_monitor_watchdog_once()
            assert not any(a.startswith("respawned_stalled:") for a in actions_grace)
            assert not ok_tasks["shioaji_live"].cancelled()

            # P1-5: Hung in-flight step >= 180s IS detected even when heartbeat is fresh!
            for aid in ok_tasks:
                main_mod._monitor_heartbeat_mono[aid] = now_m
            main_mod._watchdog_resume_grace_until_mono = 0.0
            hung_evt = main_mod.threading.Event()
            with main_mod._monitor_inflight_lock:
                main_mod._monitor_inflight_events[("shioaji_live", "engine")] = hung_evt
                main_mod._monitor_inflight_started[("shioaji_live", "engine")] = (now_m - 250.0, "eval_bots")
            try:
                actions_hung = await main_mod._run_monitor_watchdog_once()
                assert "hung_step:shioaji_live:eval_bots" in actions_hung
                assert main_mod._monitor_status_code.get("shioaji_live") == "hung"
            finally:
                hung_evt.set()
                with main_mod._monitor_inflight_lock:
                    main_mod._monitor_inflight_events.pop(("shioaji_live", "engine"), None)
                    main_mod._monitor_inflight_started.pop(("shioaji_live", "engine"), None)

            # P2-3: Cancelled step hands off late fill result via on_late_events!
            gate = main_mod.threading.Event()

            def slow_fill():
                gate.wait(2.0)
                return [{"event": "order_filled", "id": "late-cancel-fill"}]

            step_task = asyncio.create_task(
                main_mod._run_in_account_step(
                    "paper",
                    "test_cancel_handoff",
                    10.0,
                    slow_fill,
                    on_late_events=lambda evs: delivered.extend(evs),
                )
            )
            await asyncio.sleep(0.05)
            step_task.cancel()
            with pytest.raises(asyncio.CancelledError):
                await step_task
            gate.set()
            await asyncio.sleep(0.15)
            assert any(e.get("id") == "late-cancel-fill" for e in delivered)
        finally:
            for t in list(main_mod._monitor_tasks.values()):
                if not t.done():
                    t.cancel()
            if main_mod._telegram_task is not None and not main_mod._telegram_task.done():
                main_mod._telegram_task.cancel()
            await asyncio.sleep(0)
            main_mod._monitor_tasks.clear()
            main_mod._monitor_tasks.update(orig_tasks)
            main_mod._monitor_heartbeat_mono.clear()
            main_mod._monitor_heartbeat_mono.update(orig_hb_m)
            main_mod._watchdog_resume_grace_until_mono = orig_grace
            main_mod._telegram_task = orig_tg
            main_mod._monitor_shutdown = orig_shutdown

    asyncio.run(_run())


# 16. R2-P1-1: Real ShioajiUSBroker with empty Yahoo cache MUST NOT build live swing_high bot on static $120 placeholder!
def test_r2_p1_1_real_shioaji_empty_yahoo_cache_refuses_placeholder_52w_high(tmp_path: Path):
    from backend.models import PreviewBotRequest

    db = Database(tmp_path / "r2_52w.db", fixed_mode="shioaji_sim")
    md = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    eng = StrategyEngine(db=db, market_data=md, auto_connect=False)
    broker = ShioajiUSBroker(AppSettings(shioaji_simulation=True), md)
    broker._connected = True
    broker._degraded = False
    broker._us_account = object()
    now_ns = int(time.time() * 1e9)

    class _FakeContracts:
        def get(self, sym: str, region: str = "US"):
            return types.SimpleNamespace(code=sym)

    broker._api = types.SimpleNamespace(
        contracts=_FakeContracts(),
        snapshots=lambda _cs: [
            types.SimpleNamespace(code="TINY", close=20.0, change_rate=0.5, ts=now_ns)
        ],
    )
    eng.broker = broker

    # With empty Yahoo cache & Yahoo disabled, Shioaji quote MUST flag high_52w_is_live=False (NOT fake $120!)
    q = broker.get_quote("TINY")
    assert q.price == 20.0
    assert q.high_52w_is_live is False
    assert q.high_52w == 20.0  # NOT static $120!

    # Both create_bot AND preview_bot MUST reject uncached placeholder 52W high when reference_high is omitted!
    with pytest.raises(ValueError, match="52 週高點"):
        eng.create_bot(
            CreateBotRequest(
                symbol="TINY",
                execution_mode="full_auto",
                anchor_mode="swing_high",
                budget_usd=5000.0,
                tranche_weights=[25, 31, 44],
                buy_drops_pct=[6, 13, 21],
                immediate_first_tranche=False,
            )
        )
    with pytest.raises(ValueError, match="52 週高點"):
        eng.preview_bot(
            PreviewBotRequest(
                symbol="TINY",
                anchor_mode="swing_high",
                budget_usd=5000.0,
                tranche_weights=[25, 31, 44],
                buy_drops_pct=[6, 13, 21],
            )
        )

    # Once Yahoo cache holds a REAL live 52W quote ($25 high), Shioaji quote & create_bot succeed with $25!
    from backend.models import Quote as QuoteModel

    real_yahoo = QuoteModel(
        symbol="TINY",
        price=20.0,
        prev_close=19.8,
        change_pct=1.0,
        high_52w=25.0,
        low_52w=14.0,
        drawdown_pct=-20.0,
        timestamp=datetime.now(timezone.utc).isoformat(),
        source="yahoo",
        is_override=False,
        is_stale=False,
        high_52w_is_live=True,
    )
    md._quote_cache["TINY"] = (time.time(), real_yahoo)
    broker._snap_cache.clear()
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="TINY",
            execution_mode="full_auto",
            anchor_mode="swing_high",
            budget_usd=5000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[6, 13, 21],
            immediate_first_tranche=False,
        )
    )
    assert bot.reference_high == 25.0


# 17. R2-P1-2 & R2-P3-1: compute_tp_tiers preserves ALL Tier 3 reprice fields (including cooldown) across partial fill & rename;
#     submitted capped order with missing cooldown heals itself; PATCH update_bot resume resets resting order cap!
def test_r2_p1_2_and_p3_1_tier3_cooldown_preserved_and_patch_resume_resets_order_cap(tmp_path: Path):
    from backend.engine.calculator import compute_tp_tiers
    from backend.models import TakeProfitTierState, UpdateBotRequest

    # Direct calculator invariant: EVERY Tier 3 reprice field preserved!
    cd_iso = (datetime.now(timezone.utc) + timedelta(minutes=5)).isoformat()
    old_t3 = TakeProfitTierState(
        tier=3,
        label="t3",
        trailing_drop_pct=10.0,
        sell_ratio_pct=33.4,
        planned_shares=30,
        target_price=135.0,
        filled_shares=5,
        staged_order_id="SJ-ORD-99",
        reprice_attempts=99,
        reprice_anchor_price=135.0,
        pending_reprice=False,
        reprice_et_date="2026-12-03",
        reprice_cooldown_until=cd_iso,
        status="submitted",
    )
    rebuilt = compute_tp_tiers(
        total_shares=25,
        avg_cost=100.0,
        tp1_pct=15.0,
        tp2_pct=25.0,
        trailing_stop_pct=10.0,
        trailing_high_price=150.0,
        trailing_armed=True,
        existing_tiers=[old_t3],
    )
    new_t3 = rebuilt[2]
    assert new_t3.reprice_attempts == 99
    assert new_t3.reprice_anchor_price == 135.0
    assert new_t3.reprice_et_date == "2026-12-03"
    assert new_t3.reprice_cooldown_until == cd_iso

    # End-to-end: bot rename keeps cooldown, AND legacy submitted order capped without cooldown self-heals!
    db, md, live, eng = _make_live_engine(tmp_path)
    md.set_override("GRID", 100.0)
    pools = db.get_pools()
    pools.broker_cash_usd = 50000.0
    db.save_pools(pools)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="GRID",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[100],
            buy_drops_pct=[0],
            tp1_pct=15.0,
            tp2_pct=25.0,
            trailing_stop_pct=10.0,
            immediate_first_tranche=True,
        )
    )
    for px in (None, 120.0, 150.0):
        if px is not None:
            md.set_override("GRID", px)
            eng.evaluate_all_bots()
        o = db.list_open_orders()[0]
        live.order_updates[o.broker_order_id].status = "filled"
        live.order_updates[o.broker_order_id].filled_qty = o.quantity
        live.order_updates[o.broker_order_id].avg_fill_price = px or 100.0
        eng.sync_broker_orders()

    # Trigger Tier 3 at $134 -> resting open order
    md.set_override("GRID", 134.0)
    eng.evaluate_all_bots()
    ord_t3 = db.list_open_orders()[0]
    ord_t3.reprice_attempts = 99
    db.save_order(ord_t3)

    b = db.get_bot(bot.id)
    b.tp_tiers[2].reprice_attempts = 99
    b.tp_tiers[2].reprice_cooldown_until = cd_iso
    b.tp_tiers[2].reprice_et_date = "2026-12-03"
    db.save_bot(b)

    # Rename bot -> cooldown MUST survive!
    eng.update_bot(bot.id, UpdateBotRequest(name="Renamed GRID"))
    assert db.get_bot(bot.id).tp_tiers[2].reprice_cooldown_until == cd_iso

    # Wave 2 (A2): the re-price cadence is respected (cooldown in the future -> no cancel/replace) and, once it
    # elapses, a new real trade below the exit price is chased with no attempt cap
    placed_n = len(live.placed_orders)
    md.set_override("GRID", 128.0)
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == placed_n and db.get_order_by_id(ord_t3.id).status == "submitted"
    b2 = db.get_bot(bot.id)
    b2.tp_tiers[2].reprice_cooldown_until = None
    db.save_bot(b2)
    eng.evaluate_all_bots()
    assert db.get_order_by_id(ord_t3.id).status == "cancelled"
    assert len(live.placed_orders) == placed_n + 1 and live.placed_orders[-1][1].limit_price == round(128.0 * 0.995, 2)
    ord_t3 = db.list_open_orders()[0]

    # R2-P3-1: PATCH update_bot resume (paused -> monitoring) MUST also reset resting order reprice_attempts!
    b3 = db.get_bot(bot.id)
    b3.is_paused = True
    b3.status = "paused"
    db.save_bot(b3)
    ord_chk = db.get_order_by_id(ord_t3.id)
    ord_chk.reprice_attempts = 99
    db.save_order(ord_chk)
    eng.update_bot(bot.id, UpdateBotRequest(status="monitoring"))
    assert db.get_order_by_id(ord_t3.id).reprice_attempts == 0


# 18. R2-P2-1 & R2-P3-4: Reconnect backoff survives immediate login success until 120s stable; event 13 probes directly!
def test_r2_p2_1_and_p3_4_shioaji_backoff_persists_across_login_and_event13_probes():
    md = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    broker = ShioajiUSBroker(AppSettings(shioaji_simulation=True), md)
    login_count = {"n": 0}

    def fake_connect():
        login_count["n"] += 1
        broker._connected = True
        broker._degraded = False
        broker._us_account = object()
        broker._connected_at_mono = time.monotonic()
        broker._api = types.SimpleNamespace(
            update_status=lambda *_a: (_ for _ in ()).throw(RuntimeError("sync still broken")),
            list_trades=lambda: [],
        )
        # Note: real connect() no longer resets _next_reconnect_mono!
        return broker.get_status()

    broker.connect = fake_connect  # type: ignore[method-assign]
    # Simulate 1st reconnect succeeds login, then update_status immediately degrades it -> next 10 ticks MUST respect backoff!
    assert broker.ensure_connected() is True
    assert login_count["n"] == 1
    broker._degraded = True
    for _ in range(10):
        assert broker.ensure_connected() is False
    assert login_count["n"] == 1  # ZERO login loop!

    # R2-P3-4: Event 13 (ReconnectedNotice) directly runs _refresh_broker_trades() and clears _degraded even with 0 open orders!
    broker._connected = True
    broker._degraded = True
    broker._session_gen = 9
    probe_ran = {"ok": False}
    broker._api = types.SimpleNamespace(
        update_status=lambda *_a: probe_ran.__setitem__("ok", True),
        list_trades=lambda: [],
    )
    broker._on_shioaji_event(0, 13, "Reconnected", "ReconnectedNotice", expected_gen=9)
    time.sleep(0.1)
    assert probe_ran["ok"] is True
    assert broker._degraded is False


# 19. R2-P3-2: Yahoo HTTP 404 bad ticker lookups MUST NOT open circuit breaker!
def test_r2_p3_2_yahoo_404_does_not_open_circuit_breaker(monkeypatch: pytest.MonkeyPatch):
    md = MarketDataProvider(enable_live_yahoo=True, allow_overrides=False)
    monkeypatch.setattr(
        httpx,
        "get",
        lambda *_a, **_kw: types.SimpleNamespace(status_code=404, json=lambda: {}),
    )
    for sym in ("BAD1", "BAD2", "BAD3", "BAD4", "BAD5"):
        assert md._fetch_yahoo_quote(sym) is None
    assert md._yahoo_fail_streak == 0
    assert md._yahoo_circuit_open_until_mono == 0.0


# 20. R2-P2-2 & R2-P3-3: Supervised exit refuses to erase unsaved kill latch, recovers from marker on boot, and Sim never exits Live!
def test_r2_p2_2_and_p3_3_supervised_exit_kill_latch_safety_and_sim_isolation(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
):
    # A) Marker file round-trip on startup re-engages emergency kill latch!
    db1 = Database(tmp_path / "kl.db", fixed_mode="shioaji_live")
    md1 = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    eng1 = StrategyEngine(db=db1, market_data=md1, auto_connect=False)
    eng1.set_emergency_kill_latch(True)
    assert eng1.write_kill_latch_marker() is True
    assert eng1._kill_latch_marker_path().exists()

    # Restart engine -> MUST detect marker, engage kill_switch=True in DB, and remove marker!
    eng2 = StrategyEngine(db=db1, market_data=md1, auto_connect=False)
    assert eng2.is_kill_switch_active() is True
    assert db1.get_kill_switch_flag() is True
    assert not eng2._kill_latch_marker_path().exists()

    # B) Watchdog refuses os._exit(75) when engaged kill latch cannot persist to DB OR marker, AND Sim hang never exits Live!
    async def _run():
        orig_tasks = dict(main_mod._monitor_tasks)
        orig_hb_m = dict(main_mod._monitor_heartbeat_mono)
        orig_tg = main_mod._telegram_task
        orig_shutdown = main_mod._monitor_shutdown
        exited: list[int] = []

        async def _dummy_forever():
            await asyncio.sleep(60)

        monkeypatch.setenv("GRIDTRADER_SUPERVISED_EXIT", "1")
        monkeypatch.setattr(main_mod.os, "_exit", lambda code: exited.append(code))
        monkeypatch.setattr(main_mod, "_is_monkeypatched_single_engine", lambda: False)

        live_acct = main_mod.account_manager.get_account("shioaji_live")
        orig_latch = live_acct.engine._emergency_kill_latch
        try:
            main_mod._monitor_shutdown = False
            ok_tasks = {aid: asyncio.create_task(_dummy_forever()) for aid in ("shioaji_live", "shioaji_sim", "ibkr", "paper")}
            main_mod._monitor_tasks.clear()
            main_mod._monitor_tasks.update(ok_tasks)
            main_mod._telegram_task = asyncio.create_task(_dummy_forever())
            now_m = time.monotonic()
            for aid in ok_tasks:
                main_mod._monitor_heartbeat_mono[aid] = now_m
                main_mod._monitor_is_monitored_cache[aid] = True

            # R2-P3-3: Sim hung for 900s MUST NOT trigger os._exit(75)!
            sim_evt = main_mod.threading.Event()
            with main_mod._monitor_inflight_lock:
                main_mod._monitor_inflight_events[("shioaji_sim", "engine")] = sim_evt
                main_mod._monitor_inflight_started[("shioaji_sim", "engine")] = (now_m - 900.0, "eval_bots")
            try:
                await main_mod._run_monitor_watchdog_once()
                assert exited == []
            finally:
                sim_evt.set()
                with main_mod._monitor_inflight_lock:
                    main_mod._monitor_inflight_events.pop(("shioaji_sim", "engine"), None)
                    main_mod._monitor_inflight_started.pop(("shioaji_sim", "engine"), None)

            # R2-P2-2: Live hung for 900s with unpersistable kill latch MUST refuse os._exit(75)!
            live_acct.engine._emergency_kill_latch = True
            monkeypatch.setattr(live_acct.engine, "ensure_kill_latch_persisted", lambda: (False, False, "disk full"))
            monkeypatch.setattr(live_acct.engine, "write_kill_latch_marker", lambda: False)
            live_evt = main_mod.threading.Event()
            with main_mod._monitor_inflight_lock:
                main_mod._monitor_inflight_events[("shioaji_live", "engine")] = live_evt
                main_mod._monitor_inflight_started[("shioaji_live", "engine")] = (now_m - 900.0, "eval_bots")
            try:
                acts = await main_mod._run_monitor_watchdog_once()
                assert exited == []
                assert "supervised_exit_blocked_kill_latch:shioaji_live:eval_bots" in acts
            finally:
                live_evt.set()
                with main_mod._monitor_inflight_lock:
                    main_mod._monitor_inflight_events.pop(("shioaji_live", "engine"), None)
                    main_mod._monitor_inflight_started.pop(("shioaji_live", "engine"), None)
        finally:
            live_acct.engine._emergency_kill_latch = orig_latch
            for t in list(main_mod._monitor_tasks.values()):
                if not t.done():
                    t.cancel()
            if main_mod._telegram_task is not None and not main_mod._telegram_task.done():
                main_mod._telegram_task.cancel()
            await asyncio.sleep(0)
            main_mod._monitor_tasks.clear()
            main_mod._monitor_tasks.update(orig_tasks)
            main_mod._monitor_heartbeat_mono.clear()
            main_mod._monitor_heartbeat_mono.update(orig_hb_m)
            main_mod._telegram_task = orig_tg
            main_mod._monitor_shutdown = orig_shutdown

    asyncio.run(_run())


def test_shioaji_180_real_sdk_schema_calibration():
    """Verify real Shioaji v1.8.0 SDK schemas:
    - resp_code=200 + event_code=18 ('Session Property modification ok') / 16 MUST NOT degrade broker!
    - _on_shioaji_session_down respects session_gen isolation.
    - UsSnapshot reference / ext_close / session populate prev_close & extended_* fields.
    - OrderStatusInfo.avg_price resolves non-tentative fill price when deals list is empty.
    - IntlPosition uses market_price & filters non-USD currencies.
    - IntlAccountBalance (buying_power/balance) & IntlSettlement (net_amount) parse cleanly.
    """
    from decimal import Decimal
    from backend.brokers.shioaji_us import ShioajiUSBroker

    md = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    broker = ShioajiUSBroker(AppSettings(shioaji_simulation=False), md)
    broker._connected = True
    broker._degraded = False
    broker._session_gen = 7
    broker._us_account = object()

    # 1) Login Solace events with resp_code=200 & event_code=18/16 MUST NOT mark degraded!
    broker._on_shioaji_event(
        200, 18, "#P2P/v:bcsolace01/...", "Session Property modification ok", expected_gen=7
    )
    broker._on_shioaji_event(
        200, 16, "APISUB/V2/SYS/CONTRACT/US/STK", "Subscribe or Unsubscribe ok", expected_gen=7
    )
    assert broker._connected is True
    assert broker._degraded is False

    # 2) session_down callback ignores stale gen, degrades current gen
    broker._on_shioaji_session_down(expected_gen=6)
    assert broker._connected is True and broker._degraded is False
    broker._on_shioaji_session_down(expected_gen=7)
    assert broker._connected is False and broker._degraded is True

    # Reset healthy for schema tests
    broker._connected = True
    broker._degraded = False

    # 3) Real UsSnapshot with reference, ext_close, AfterHours session
    snap = types.SimpleNamespace(
        code="SMH",
        close=469.17,
        last_price=470.47,
        ext_close=470.47,
        reference=455.42,
        change_rate=3.02,
        ts=int(time.time() * 1e9),
        session=types.SimpleNamespace(value="AfterHours"),
    )
    q = broker._parse_snapshot_quote("SMH", snap)
    assert q is not None
    assert q.price == 469.17
    assert q.prev_close == 455.42
    assert q.extended_price == 470.47
    assert q.extended_session == "post"
    assert q.extended_hours_supported is True

    # 4) OrderStatusInfo.avg_price (Decimal) resolves authoritative fill price without deals
    tr = types.SimpleNamespace(
        contract=types.SimpleNamespace(code="SMH"),
        order=types.SimpleNamespace(
            id="US-ORD-1", action=types.SimpleNamespace(value="Buy"), quantity=Decimal("3"), price=Decimal("470.00")
        ),
        status=types.SimpleNamespace(
            id="US-ORD-1",
            status=types.SimpleNamespace(value="Filled"),
            deal_quantity=Decimal("3"),
            avg_price=Decimal("469.1234"),
            deals=[],
            msg="",
        ),
    )
    upd = broker._parse_trade_to_update(tr)
    assert upd is not None
    assert upd.filled_qty == 3
    assert upd.avg_fill_price == 469.1234
    assert upd.price_is_tentative is False

    # 5) IntlPosition (Decimal + market_price + USD filter) & IntlAccountBalance / IntlSettlement
    broker._api = types.SimpleNamespace(
        list_positions=lambda _acc: [
            types.SimpleNamespace(
                code="SMH",
                quantity=Decimal("5"),
                price=Decimal("450.25"),
                market_price=Decimal("469.17"),
                currency=types.SimpleNamespace(value="USD"),
            ),
            types.SimpleNamespace(
                code="0700",
                quantity=Decimal("100"),
                price=Decimal("400.00"),
                market_price=Decimal("410.00"),
                currency=types.SimpleNamespace(value="HKD"),
            ),
        ],
        account_balance=lambda _acc: types.SimpleNamespace(
            account_type="H",
            currency=types.SimpleNamespace(value="USD"),
            balance=Decimal("15000.50"),
            buying_power=Decimal("12000.25"),
        ),
        settlements=lambda _acc: [
            types.SimpleNamespace(
                account_type="H",
                net_amount=Decimal("-1500.00"),
                currency=types.SimpleNamespace(value="USD"),
            ),
            types.SimpleNamespace(
                account_type="H",
                net_amount=Decimal("500.00"),
                currency=types.SimpleNamespace(value="USD"),
            ),
        ],
    )
    pos = broker.list_positions()
    assert pos is not None and len(pos) == 1
    assert pos[0].symbol == "SMH"
    assert pos[0].quantity == 5
    assert pos[0].avg_price == 450.25
    assert pos[0].last_price == 469.17

    bal = broker.get_account_balance()
    assert bal is not None
    assert bal.currency == "USD"
    assert bal.available_cash_usd == 12000.25
    assert bal.total_cash_usd == 15000.50
    assert bal.pending_payable_usd == 1500.00
    assert bal.pending_receivable_usd == 500.00
    assert bal.pending_settlement_usd == -1000.00
    assert bal.settlement_verified is True


def test_shioaji_180_opus55_r1_fixes_all_5(tmp_path: Path):
    """End-to-end regression suite for all 5 Opus 5.5 Phase 7 R1 findings:
    1) P1: Regular-session UsSnapshot strips leftover ext_close AND _handle_buy/sell_trigger ignore ext_price in RTH.
    2) P2: Pre-open/non-Regular snapshot (open=0, close=prev_close) has rth_session_ready=False; valuation works,
       compensation queue waits for real RTH print instead of using yesterday's close.
    3) P2: Definite Shioaji v1.8.0 pre-send/auth/validation errors return `rejected` (TokenError marks disconnected);
       OrderOutcomeUnknownError / Timeout / ServerError remain `unknown`.
    4) P3: Fractional Decimal positions never round up or vanish; reconcile_positions reports fractional mismatches;
       fractional fills route orders to `needs_review` instead of silently truncating.
    5) P3: Halted/suspended tradable_status (2, 3) sets is_halted=True and blocks trading (0/1 remain permissive).
    """
    from decimal import Decimal
    import shioaji as sj
    from backend.brokers.base import BrokerOrderRequest
    from backend.brokers.shioaji_us import ShioajiUSBroker
    from backend.database import utc_now_iso
    from backend.models import CreateBotRequest, OrderRecord, PoolAllocation, QueuedCompensationOrder, Quote

    md = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    broker = ShioajiUSBroker(AppSettings(shioaji_simulation=False), md)
    broker._connected = True
    broker._degraded = False
    broker._api = types.SimpleNamespace(
        account_balance=lambda _acc: None,
        settlements=lambda _acc: [],
        list_positions=lambda _acc: [],
        update_status=lambda *_a, **_kw: None,
        list_trades=lambda: [],
    )
    broker._us_account = object()

    now_ns = int(time.time() * 1e9)

    # --- 1) P1: Regular session MUST NOT carry leftover pre-market ext_close ---
    snap_rth = types.SimpleNamespace(
        code="SMH",
        open=96.0,
        close=95.0,
        last_price=95.0,
        ext_close=104.0,
        reference=100.0,
        change_rate=-5.0,
        ts=now_ns,
        session=sj.UsTradingSession.Regular,
        tradable_status=1,
    )
    q_rth = broker._parse_snapshot_quote("SMH", snap_rth)
    assert q_rth is not None
    assert q_rth.price == 95.0
    assert q_rth.extended_price is None
    assert q_rth.extended_session is None
    assert q_rth.extended_hours_supported is False
    assert q_rth.rth_session_ready is True
    assert q_rth.is_halted is False

    # Even if a Quote somehow carried extended_price=104 during RTH, triggers MUST price off quote.price (95)!
    db = Database(tmp_path / "p7_r1.db", fixed_mode="shioaji_live")
    s = db.get_settings()
    s.velocity_guard_enabled = False
    s.strict_live_balance_check = False
    db.save_settings(s)
    db.save_pools(PoolAllocation(broker_cash_usd=20_000.0, skimmed_cash_pool_usd=0.0, emergency_cash_usd=0.0, sgov_parked_usd=0.0))
    eng = StrategyEngine(db=db, market_data=md, auto_connect=False)
    eng.broker = broker
    eng.get_market_session = lambda settings=None: types.SimpleNamespace(  # type: ignore[method-assign]
        is_rth=True, can_execute_rth_now=True, session="rth", label_zh="正規盤",
        et_date_str="2026-12-04", effective_et_date_str="2026-12-04", next_rth_exec_tw=""
    )
    placed_reqs: list[BrokerOrderRequest] = []
    broker.place_order = lambda req: (  # type: ignore[method-assign]
        placed_reqs.append(req)
        or types.SimpleNamespace(
            broker_order_id=f"SJ-{len(placed_reqs)}",
            status="submitted",
            fill_price=None,
            notional_usd=round(req.limit_price * req.quantity, 2),
            fee_usd=1.0,
            message="ok",
        )
    )
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            budget_usd=3000.0,
            anchor_mode="swing_high",
            reference_high=100.0,
            buy_drops_pct=[5.0, 10.0, 15.0],
            tranche_weights=[30.0, 35.0, 35.0],
            execution_mode="full_auto",
            slippage_limit_pct=0.5,
        )
    )
    polluted_rth_quote = Quote(
        symbol="SMH",
        price=95.0,
        prev_close=100.0,
        change_pct=-5.0,
        high_52w=100.0,
        low_52w=80.0,
        drawdown_pct=-5.0,
        timestamp=utc_now_iso(),
        source="shioaji_us",
        is_override=False,
        is_stale=False,
        extended_price=104.0,
        extended_session="pre",
        rth_session_ready=True,
        is_halted=False,
    )
    eng._handle_buy_trigger(bot, bot.tranches[0], polluted_rth_quote, "RTH buy test")
    assert len(placed_reqs) == 1
    assert placed_reqs[0].limit_price == round(95.0 * 1.005, 2)  # NOT 104 * 1.005!

    # Same for sell trigger (Tier 3 trailing stop)
    bot = db.get_bot(bot.id)
    assert bot is not None
    bot.total_shares = 5
    bot.avg_cost = 90.0
    bot.tp_tiers[2].planned_shares = 5
    bot.tp_tiers[2].status = "armed"
    db.save_bot(bot)
    eng._handle_sell_trigger(bot, bot.tp_tiers[2], polluted_rth_quote, "RTH trailing test")
    assert len(placed_reqs) == 2
    assert placed_reqs[1].limit_price == round(95.0 * 0.995, 2)  # NOT 104 * 0.995!

    # --- 2) P2: Pre-open / open=0 snapshot blocked in RTH execution & open compensation, still usable for valuation ---
    snap_pre = types.SimpleNamespace(
        code="GRID",
        open=0.0,
        close=100.0,
        last_price=90.0,
        ext_close=90.0,
        reference=100.0,
        change_rate=0.0,
        ts=now_ns,
        session=sj.UsTradingSession.PreMarket,
        tradable_status=1,
    )
    q_pre = broker._parse_snapshot_quote("GRID", snap_pre)
    assert q_pre is not None
    assert q_pre.extended_price == 90.0 and q_pre.extended_session == "pre"
    assert q_pre.rth_session_ready is False
    assert eng._is_quote_usable_for_valuation(q_pre) is True
    assert eng._is_quote_tradable(q_pre, require_rth_ready=False) is True
    assert eng._is_quote_tradable(q_pre, require_rth_ready=True) is False

    # Also open=0 even when session is Regular (thin ETF before first RTH print)
    snap_no_open = types.SimpleNamespace(
        code="GRID",
        open=0.0,
        close=100.0,
        last_price=100.0,
        ext_close=None,
        reference=100.0,
        change_rate=0.0,
        ts=now_ns,
        session=sj.UsTradingSession.Regular,
        tradable_status=1,
    )
    q_no_open = broker._parse_snapshot_quote("GRID", snap_no_open)
    assert q_no_open is not None and q_no_open.rth_session_ready is False
    comp = QueuedCompensationOrder(
        id="comp-rth-wait",
        source="spot",
        leg_type="spot",
        symbol="GRID",
        action="BUY",
        quantity=2,
        budget_cap_usd=250.0,
        original_trigger_price=90.0,
        max_chase_pct=3.0,
        slippage_limit_pct=0.5,
        tif="DAY",
        execution_mode="full_auto",
        reason="premarket trigger",
        queued_session="pre_market",
        scheduled_open_tw="21:32",
        created_at=utc_now_iso(),
    )
    db.save_compensation_order(comp)
    broker.get_quote = lambda sym: q_no_open  # type: ignore[method-assign]
    eng.process_compensation_queue(force_simulate_open=True)
    # MUST stay queued (NOT cancelled for +11% gap against yesterday's $100 close!)
    assert db.get_compensation_order("comp-rth-wait").status == "queued"

    # --- 3) P2: Real Shioaji v1.8.0 definite rejections vs ambiguous unknown ---
    broker_err = ShioajiUSBroker(AppSettings(shioaji_simulation=False), md)
    broker_err._connected = True
    broker_err._degraded = False
    broker_err._us_account = sj.Account(
        account_type=sj.AccountType.Intl,
        person_id="P",
        broker_id="9A9r",
        account_id="H123456",
        signed=True,
    )

    class _C:
        def get(self, sym: str, region: str = "US"):
            return types.SimpleNamespace(code=sym)

    req_sell = BrokerOrderRequest(symbol="SMH", action="SELL", quantity=2, limit_price=95.0, order_type="LMT", tif="DAY")
    for exc_obj in (
        sj.ShioajiValueError("bad qty"),
        sj.ShioajiTypeError("bad type"),
        sj.AccountNotProvideError("missing acc"),
        sj.CaExpiredError("ca expired"),
        sj.AccountNotSignError("unsigned"),
        sj.BadRequestError("bad req"),
        sj.ValidationError("invalid"),
    ):
        broker_err._connected = True
        broker_err._degraded = False
        broker_err._ca_expired_flag = False  # Wave 1 P0-3: CA-expired latch is per connection (reset on reconnect)
        called = {"n": 0}

        def _raise_def(_c, _o, _e=exc_obj, _called=called):
            _called["n"] += 1
            raise _e

        broker_err._api = types.SimpleNamespace(contracts=_C(), place_order=_raise_def)
        r = broker_err.place_order(req_sell)
        assert called["n"] == 1, f"place_order was not called for {type(exc_obj).__name__}: {r.message}"
        assert r.status == "rejected", f"{type(exc_obj).__name__} should be rejected, got {r.status}"
        if type(exc_obj).__name__ == "CaExpiredError":
            # Wave 1 P0-3: named CA-expired class (not a generic validation reject, never a reject-cooldown count)
            assert r.error_code == "ca_expired" and "CA 憑證已過期" in r.message
        else:
            assert "前置／驗證拒單" in r.message

    # AuthError / TokenError -> rejected AND marks disconnected/degraded to trigger reconnect!
    for auth_exc in (sj.TokenError("401 expired"), sj.AuthError("not authenticated")):
        broker_err._connected = True
        broker_err._degraded = False
        called_a = {"n": 0}

        def _raise_auth(_c, _o, _e=auth_exc, _called=called_a):
            _called["n"] += 1
            raise _e

        broker_err._api = types.SimpleNamespace(contracts=_C(), place_order=_raise_auth)
        r_tok = broker_err.place_order(req_sell)
        assert called_a["n"] == 1
        assert r_tok.status == "rejected"
        assert broker_err._connected is False and broker_err._degraded is True

    # Ambiguous errors MUST stay `unknown`!
    for exc_obj in (
        sj.OrderOutcomeUnknownError("uncertain"),
        sj.ShioajiTimeoutError("timeout"),
        sj.ShioajiConnectionError("conn drop"),
        sj.ServerError("500"),
        RuntimeError("unexpected"),
    ):
        broker_err._connected = True
        broker_err._degraded = False
        called_u = {"n": 0}

        def _raise_unk(_c, _o, _e=exc_obj, _called=called_u):
            _called["n"] += 1
            raise _e

        broker_err._api = types.SimpleNamespace(contracts=_C(), place_order=_raise_unk)
        r_unk = broker_err.place_order(req_sell)
        assert called_u["n"] == 1
        assert r_unk.status == "unknown", f"{type(exc_obj).__name__} MUST remain unknown, got {r_unk.status}"

    # Wave 1 P0-3: SystemMaintenance (HTTP 503) never reached the exchange -> explicit retryable rejection,
    # NOT an `unknown` leg lock; follow-up orders short-circuit during the maintenance block.
    broker_err._connected = True
    broker_err._degraded = False
    called_m = {"n": 0}

    def _raise_maint(_c, _o, _called=called_m):
        _called["n"] += 1
        raise sj.SystemMaintenance("503")

    broker_err._api = types.SimpleNamespace(contracts=_C(), place_order=_raise_maint)
    r_m = broker_err.place_order(req_sell)
    assert called_m["n"] == 1 and r_m.status == "rejected" and r_m.error_code == "system_maintenance"
    assert broker_err.place_order(req_sell).error_code == "system_maintenance" and called_m["n"] == 1
    broker_err._maintenance_block_until_mono = 0.0

    # --- 4) P3: Fractional Decimal positions & fractional fills ---
    broker._api = types.SimpleNamespace(
        list_positions=lambda _acc: [
            types.SimpleNamespace(code="AAA", quantity=Decimal("10.7"), price=Decimal("100"), market_price=Decimal("105"), currency=sj.Currency.USD),
            types.SimpleNamespace(code="BBB", quantity=Decimal("1.5"), price=Decimal("50"), market_price=Decimal("55"), currency=sj.Currency.USD),
            types.SimpleNamespace(code="CCC", quantity=Decimal("0.5"), price=Decimal("200"), market_price=Decimal("210"), currency=sj.Currency.USD),
        ],
        account_balance=lambda _acc: None,
        settlements=lambda _acc: [],
    )
    pos_list = broker.list_positions()
    assert pos_list is not None
    by_sym = {p.symbol: p for p in pos_list}
    assert by_sym["AAA"].quantity == 10 and abs(by_sym["AAA"].fractional_quantity - 0.7) < 1e-6
    assert by_sym["BBB"].quantity == 1 and abs(by_sym["BBB"].fractional_quantity - 0.5) < 1e-6
    assert by_sym["CCC"].quantity == 0 and abs(by_sym["CCC"].fractional_quantity - 0.5) < 1e-6

    recon = eng.reconcile_positions()
    mm_by_sym = {m["symbol"]: m for m in recon["mismatches"]}
    assert mm_by_sym["AAA"]["broker_shares"] == 10.7 and mm_by_sym["AAA"]["fractional_remainder"] == 0.7
    assert mm_by_sym["BBB"]["broker_shares"] == 1.5
    assert mm_by_sym["CCC"]["broker_shares"] == 0.5

    # Fractional trade fill routes to `needs_review` instead of silently truncating 2.5 -> 2!
    ord_frac = OrderRecord(
        id="ord-frac-1",
        broker_order_id="SJ-FRAC-1",
        broker_type="shioaji_live",
        symbol="SMH",
        action="BUY",
        leg_type="spot",
        order_type="LMT",
        tif="DAY",
        quantity=3,
        limit_price=100.0,
        notional_usd=300.0,
        fee_usd=0.0,
        status="submitted",
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db.save_order(ord_frac)
    tr_frac = types.SimpleNamespace(
        contract=types.SimpleNamespace(code="SMH"),
        order=types.SimpleNamespace(id="SJ-FRAC-1", action=sj.Action.Buy, quantity=Decimal("3"), price=Decimal("100.00")),
        status=types.SimpleNamespace(
            id="SJ-FRAC-1",
            status=sj.OrderStatus.Cancelled,
            deal_quantity=Decimal("2.5"),
            avg_price=Decimal("99.80"),
            deals=[types.SimpleNamespace(quantity=Decimal("2.5"), price=Decimal("99.80"))],
            msg="Cancelled after fractional fill",
        ),
    )
    upd_frac = broker._parse_trade_to_update(tr_frac)
    assert upd_frac is not None
    assert upd_frac.has_fractional_fill is True
    assert upd_frac.exact_filled_qty == 2.5
    ev_f = eng._process_single_order_update(upd_frac)
    assert ev_f is not None and ev_f["event"] == "order_needs_review"
    saved_f = db.get_order_by_id("ord-frac-1")
    assert saved_f is not None and saved_f.status == "needs_review" and saved_f.filled_quantity == 0
    # Idempotent on repeat poll
    assert eng._process_single_order_update(upd_frac) is None

    # --- 5) P3: Halted (2) / Suspended (3) tradable_status blocks trading; 0 & 1 permissive ---
    for ts_code, expected_halted in ((0, False), (1, False), (2, True), (3, True)):
        snap_h = types.SimpleNamespace(
            code="SMH",
            open=100.0,
            close=100.0,
            reference=99.0,
            change_rate=1.0,
            ts=now_ns,
            session=sj.UsTradingSession.Regular,
            tradable_status=ts_code,
        )
        qh = broker._parse_snapshot_quote("SMH", snap_h)
        assert qh is not None
        assert qh.is_halted is expected_halted
        assert eng._is_quote_tradable(qh, require_rth_ready=True) is (not expected_halted)
        assert eng._is_quote_usable_for_valuation(qh) is True


def test_shioaji_180_opus55_r2_fixes_all_5(tmp_path: Path, monkeypatch: pytest.MonkeyPatch):
    """End-to-end regression suite for all 5 Opus 5.5 Phase 7 R2 findings:
    1) P2-1: Working fractional partial fills stay open (whole shares book progressively);
             complete whole-share fill from fractional deals ([0.5, 1.0, 1.5] = 3.0) settles cleanly!
    2) P2-2: Manual resolution (`mark_filled` & `mark_cancelled`) of a terminal fractional order
             persists `acknowledged_fractional_qty` so subsequent polls NEVER undo it; already-filled
             orders with tentative price run price correction first and NEVER downgrade to `needs_review`.
    3) P2-3: Kill switch cancels both working fractional orders AND live orders parked in `needs_review`
             (while leaving already-terminal fractional `needs_review` orders untouched).
    4) P2-4: Yahoo fallback quotes during RTH require today's ET >= 09:30 fresh `regularMarketTime`
             (rejecting yesterday's close, 09:25 pre-market, and missing `regularMarketTime`).
    5) P3-1: `UsTradingSession.Unknown` relies on `open > 0` instead of killing RTH trading; held bots
             emit a rate-limited `quote_untradable_alert` if untradable for >= 5 minutes during RTH.
    """
    from decimal import Decimal
    import shioaji as sj
    from backend.brokers.base import BrokerOrderUpdate
    from backend.brokers.shioaji_us import ShioajiUSBroker
    from backend.database import utc_now_iso
    from backend.engine import strategy_engine as se_mod
    from backend.models import CreateBotRequest, OrderRecord, PoolAllocation, Quote

    md = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    broker = ShioajiUSBroker(AppSettings(shioaji_simulation=False), md)
    broker._connected = True
    broker._degraded = False
    broker._api = types.SimpleNamespace(
        account_balance=lambda _acc: None,
        settlements=lambda _acc: [],
        list_positions=lambda _acc: [],
        update_status=lambda *_a, **_kw: None,
        list_trades=lambda: [],
    )
    broker._us_account = sj.Account(
        account_type=sj.AccountType.Intl,
        person_id="P",
        broker_id="9A9r",
        account_id="H123456",
        signed=True,
    )

    db = Database(tmp_path / "p7_r2.db", fixed_mode="shioaji_live")
    s = db.get_settings()
    s.velocity_guard_enabled = False
    s.strict_live_balance_check = False
    db.save_settings(s)
    db.save_pools(PoolAllocation(broker_cash_usd=50_000.0, skimmed_cash_pool_usd=0.0, emergency_cash_usd=0.0, sgov_parked_usd=0.0))
    eng = StrategyEngine(db=db, market_data=md, auto_connect=False)
    eng.broker = broker

    # --- 1) P2-1: Working fractional deals [0.5] -> [0.5, 1.0] -> [0.5, 1.0, 1.5] = 3.0 settles cleanly ---
    ord_prog = OrderRecord(
        id="ord-r2-prog",
        broker_order_id="SJ-R2-PROG",
        broker_type="shioaji_live",
        symbol="SMH",
        action="BUY",
        leg_type="spot",
        order_type="LMT",
        tif="DAY",
        quantity=3,
        limit_price=105.0,
        notional_usd=315.0,
        fee_usd=0.0,
        status="submitted",
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db.save_order(ord_prog)

    def _mk_trade(oid: str, raw_st, deal_qty: Decimal, deals_list: list[tuple[Decimal, Decimal]]):
        return types.SimpleNamespace(
            contract=types.SimpleNamespace(code="SMH"),
            order=types.SimpleNamespace(id=oid, action=sj.Action.Buy, quantity=Decimal("3"), price=Decimal("105.00")),
            status=types.SimpleNamespace(
                id=oid,
                status=raw_st,
                deal_quantity=deal_qty,
                avg_price=None,
                deals=[types.SimpleNamespace(quantity=q, price=p) for q, p in deals_list],
                msg=str(raw_st),
            ),
        )

    # Poll 1: PartFilled 0.5 -> stays OPEN (`submitted`), NOT `needs_review`!
    u1 = broker._parse_trade_to_update(_mk_trade("SJ-R2-PROG", sj.OrderStatus.PartFilled, Decimal("0.5"), [(Decimal("0.5"), Decimal("100.00"))]))
    assert u1 is not None and u1.has_fractional_fill is True and u1.filled_qty == 0
    assert eng._process_single_order_update(u1) is None
    o1 = db.get_order_by_id("ord-r2-prog")
    assert o1 is not None and o1.status == "submitted" and o1.filled_quantity == 0

    # Poll 2: PartFilled [0.5 @ 100, 1.0 @ 101] = 1.5 -> books 1 whole share, stays OPEN (`partially_filled`)!
    u2 = broker._parse_trade_to_update(
        _mk_trade("SJ-R2-PROG", sj.OrderStatus.PartFilled, Decimal("1.5"), [(Decimal("0.5"), Decimal("100.00")), (Decimal("1.0"), Decimal("101.00"))])
    )
    assert u2 is not None and u2.has_fractional_fill is True and u2.filled_qty == 1
    ev2 = eng._process_single_order_update(u2)
    assert ev2 is not None
    o2 = db.get_order_by_id("ord-r2-prog")
    assert o2 is not None and o2.status == "partially_filled" and o2.filled_quantity == 1

    # Poll 3: Filled [0.5 @ 100, 1.0 @ 101, 1.5 @ 102] = 3.0 -> cumulative is WHOLE! Settles cleanly to `filled`!
    u3 = broker._parse_trade_to_update(
        _mk_trade(
            "SJ-R2-PROG",
            sj.OrderStatus.Filled,
            Decimal("3.0"),
            [(Decimal("0.5"), Decimal("100.00")), (Decimal("1.0"), Decimal("101.00")), (Decimal("1.5"), Decimal("102.00"))],
        )
    )
    assert u3 is not None and u3.has_fractional_fill is False and u3.filled_qty == 3
    ev3 = eng._process_single_order_update(u3)
    assert ev3 is not None
    o3 = db.get_order_by_id("ord-r2-prog")
    assert o3 is not None and o3.status == "filled" and o3.filled_quantity == 3
    assert abs(o3.cum_filled_value_usd - 304.0) < 0.01

    # --- 2) P2-2: Manual resolution (`mark_filled` & `mark_cancelled`) persists across re-polls ---
    # 2a) Terminal Cancelled @ 2.5 -> needs_review -> operator `mark_filled(2)` -> next poll @ 2.5 MUST NOT undo!
    ord_mf = OrderRecord(
        id="ord-r2-mf",
        broker_order_id="SJ-R2-MF",
        broker_type="shioaji_live",
        symbol="SMH",
        action="BUY",
        leg_type="spot",
        order_type="LMT",
        tif="DAY",
        quantity=3,
        limit_price=105.0,
        notional_usd=315.0,
        fee_usd=0.0,
        status="submitted",
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db.save_order(ord_mf)
    u_mf = broker._parse_trade_to_update(
        _mk_trade("SJ-R2-MF", sj.OrderStatus.Cancelled, Decimal("2.5"), [(Decimal("2.5"), Decimal("99.80"))])
    )
    assert u_mf is not None and u_mf.has_fractional_fill is True and u_mf.exact_filled_qty == 2.5
    ev_nr = eng._process_single_order_update(u_mf)
    assert ev_nr is not None and ev_nr["event"] == "order_needs_review"
    assert db.get_order_by_id("ord-r2-mf").last_fractional_qty == 2.5

    eng.resolve_review_order("ord-r2-mf", action="mark_filled", fill_price=99.80, filled_quantity=2, note="整股入帳2股")
    o_mf = db.get_order_by_id("ord-r2-mf")
    assert o_mf is not None and o_mf.status == "cancelled" and o_mf.filled_quantity == 2
    assert o_mf.acknowledged_fractional_qty == 2.5

    # Next broker poll still reports Cancelled @ 2.5 -> MUST stay `cancelled`!
    assert eng._process_single_order_update(u_mf) is None
    o_mf_after = db.get_order_by_id("ord-r2-mf")
    assert o_mf_after is not None and o_mf_after.status == "cancelled" and o_mf_after.filled_quantity == 2

    # If a NEW higher fractional fill (2.7) arrives later -> DOES escalate back to `needs_review`!
    u_mf_more = broker._parse_trade_to_update(
        _mk_trade("SJ-R2-MF", sj.OrderStatus.Cancelled, Decimal("2.7"), [(Decimal("2.7"), Decimal("99.80"))])
    )
    ev_more = eng._process_single_order_update(u_mf_more)
    assert ev_more is not None and ev_more["event"] == "order_needs_review"
    assert db.get_order_by_id("ord-r2-mf").last_fractional_qty == 2.7

    # And if later a clean whole 3.0 arrives -> recovers OUT of `needs_review` to `filled`!
    u_mf_whole = broker._parse_trade_to_update(
        _mk_trade("SJ-R2-MF", sj.OrderStatus.Filled, Decimal("3.0"), [(Decimal("2.7"), Decimal("99.80")), (Decimal("0.3"), Decimal("99.80"))])
    )
    assert u_mf_whole is not None and u_mf_whole.has_fractional_fill is False
    ev_whole = eng._process_single_order_update(u_mf_whole)
    assert ev_whole is not None
    o_mf_done = db.get_order_by_id("ord-r2-mf")
    assert o_mf_done is not None and o_mf_done.status == "filled" and o_mf_done.filled_quantity == 3

    # 2b) Terminal Cancelled @ 2.5 -> operator `mark_cancelled` -> next poll @ 2.5 MUST stay `cancelled`!
    ord_mc = OrderRecord(
        id="ord-r2-mc",
        broker_order_id="SJ-R2-MC",
        broker_type="shioaji_live",
        symbol="SMH",
        action="BUY",
        leg_type="spot",
        order_type="LMT",
        tif="DAY",
        quantity=3,
        limit_price=105.0,
        notional_usd=315.0,
        fee_usd=0.0,
        status="submitted",
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db.save_order(ord_mc)
    u_mc = broker._parse_trade_to_update(
        _mk_trade("SJ-R2-MC", sj.OrderStatus.Cancelled, Decimal("2.5"), [(Decimal("2.5"), Decimal("99.80"))])
    )
    assert eng._process_single_order_update(u_mc)["event"] == "order_needs_review"
    eng.resolve_review_order("ord-r2-mc", action="mark_cancelled", note="人工結案")
    assert db.get_order_by_id("ord-r2-mc").acknowledged_fractional_qty == 2.5
    assert eng._process_single_order_update(u_mc) is None
    assert db.get_order_by_id("ord-r2-mc").status == "cancelled"

    # 2c) Already fully filled (`filled_quantity == quantity == 3`) with tentative price -> runs price correction, NEVER downgrades!
    ord_tent = OrderRecord(
        id="ord-r2-tent",
        broker_order_id="SJ-R2-TENT",
        broker_type="shioaji_live",
        symbol="NVDA",
        action="BUY",
        leg_type="spot",
        order_type="LMT",
        tif="DAY",
        quantity=3,
        filled_quantity=3,
        limit_price=100.0,
        fill_price=100.0,
        cum_filled_value_usd=300.0,
        notional_usd=300.0,
        fee_usd=0.30,
        booked_fee_usd=0.30,
        tentative_fill_price=True,
        status="filled",
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db.save_order(ord_tent)
    u_tent = BrokerOrderUpdate(
        broker_order_id="SJ-R2-TENT",
        symbol="NVDA",
        action="BUY",
        status="filled",
        order_qty=3,
        filled_qty=3,
        avg_fill_price=99.20,
        limit_price=100.0,
        deals_qty=3,
        price_is_tentative=False,
        has_fractional_fill=True,  # even if flagged fractional on stale/replayed payload
        exact_filled_qty=2.5,
        message="Finalized deals",
    )
    ev_corr = eng._process_single_order_update(u_tent)
    assert ev_corr is not None and ev_corr["event"] == "order_price_corrected"
    o_tent = db.get_order_by_id("ord-r2-tent")
    assert o_tent is not None and o_tent.status == "filled" and o_tent.tentative_fill_price is False
    assert abs(float(o_tent.fill_price or 0) - 99.20) < 0.001

    # --- 3) P2-3: Kill switch cancels live `needs_review` orders with real broker IDs, skips terminal-fractional ones ---
    ord_nr_live = OrderRecord(
        id="ord-nr-live",
        broker_order_id="SJ-NR-LIVE",
        broker_type="shioaji_live",
        symbol="SMH",
        action="BUY",
        leg_type="spot",
        order_type="LMT",
        tif="DAY",
        quantity=100,
        limit_price=100.0,
        notional_usd=10_000.0,
        fee_usd=0.0,
        status="needs_review",
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    ord_nr_dead = OrderRecord(
        id="ord-nr-dead",
        broker_order_id="SJ-NR-DEAD",
        broker_type="shioaji_live",
        symbol="SMH",
        action="BUY",
        leg_type="spot",
        order_type="LMT",
        tif="DAY",
        quantity=3,
        limit_price=100.0,
        notional_usd=300.0,
        fee_usd=0.0,
        status="needs_review",
        last_fractional_qty=2.5,
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db.save_order(ord_nr_live)
    db.save_order(ord_nr_dead)

    cancelled_bids: list[str] = []
    live_map: dict[str, BrokerOrderUpdate] = {
        "SJ-NR-LIVE": BrokerOrderUpdate(
            broker_order_id="SJ-NR-LIVE", symbol="SMH", action="BUY", status="submitted",
            order_qty=100, filled_qty=0, avg_fill_price=None, limit_price=100.0, deals_qty=0,
        ),
        "SJ-NR-DEAD": BrokerOrderUpdate(
            broker_order_id="SJ-NR-DEAD", symbol="SMH", action="BUY", status="cancelled",
            order_qty=3, filled_qty=2, avg_fill_price=99.8, limit_price=100.0, deals_qty=2,
            has_fractional_fill=True, exact_filled_qty=2.5,
        ),
    }

    def _fake_cancel(bid: str):
        cancelled_bids.append(bid)
        if bid in live_map:
            live_map[bid].status = "cancelled"
        return True, "cancelled"

    broker.cancel_order = _fake_cancel  # type: ignore[method-assign]
    broker.sync_open_orders = lambda ids: {i: live_map[i] for i in ids if i in live_map}  # type: ignore[method-assign]
    broker.get_order_status = lambda bid: live_map.get(bid)  # type: ignore[method-assign]

    ks_res = eng.emergency_cancel_all_open_orders("P2-3 kill sweep test")
    assert "SJ-NR-LIVE" in cancelled_bids
    assert "SJ-NR-DEAD" not in cancelled_bids
    assert ks_res["cancelled"] >= 1 and ks_res["failed"] == 0
    assert db.get_order_by_id("ord-nr-live").status == "cancelled"
    assert db.get_order_by_id("ord-nr-dead").status == "needs_review"

    # --- 4) P2-4: Yahoo fallback during RTH blocks yesterday's close, 09:25 pre-market, and missing RMT ---
    eng.get_market_session = lambda: types.SimpleNamespace(  # type: ignore[method-assign]
        is_rth=True, can_execute_rth_now=True, session="rth", label_zh="正規盤",
        et_date_str="2026-12-04", effective_et_date_str="2026-12-04", next_rth_exec_tw=""
    )
    # Freeze engine UTC clock to 2026-12-04 09:32 ET (14:32 UTC)
    monkeypatch.setattr(se_mod, "_utc_now", lambda: datetime(2026, 12, 4, 14, 32, 0, tzinfo=timezone.utc))

    q_yest = Quote(
        symbol="GRID", price=100.0, prev_close=100.0, change_pct=0.0,
        high_52w=120.0, low_52w=80.0, drawdown_pct=-16.67,
        timestamp="2026-12-03T21:00:00+00:00",  # yesterday 16:00 ET!
        source="yahoo", is_override=False, is_stale=False, rth_session_ready=True,
    )
    q_pre_y = Quote(
        symbol="GRID", price=99.0, prev_close=100.0, change_pct=-1.0,
        high_52w=120.0, low_52w=80.0, drawdown_pct=-17.5,
        timestamp="2026-12-04T14:25:00+00:00",  # today 09:25 ET (pre-market!)
        source="yahoo", is_override=False, is_stale=False, rth_session_ready=True,
    )
    q_no_rmt = Quote(
        symbol="GRID", price=99.5, prev_close=100.0, change_pct=-0.5,
        high_52w=120.0, low_52w=80.0, drawdown_pct=-17.08,
        timestamp="2026-12-04T14:31:00+00:00",
        source="yahoo", is_override=False, is_stale=False, rth_session_ready=False,
    )
    q_fresh_rth = Quote(
        symbol="GRID", price=98.0, prev_close=100.0, change_pct=-2.0,
        high_52w=120.0, low_52w=80.0, drawdown_pct=-18.33,
        timestamp="2026-12-04T14:31:00+00:00",  # today 09:31 ET (1 min old!)
        source="yahoo", is_override=False, is_stale=False, rth_session_ready=True,
    )
    assert eng._is_quote_tradable(q_yest, require_rth_ready=True) is False
    assert eng._is_quote_tradable(q_pre_y, require_rth_ready=True) is False
    assert eng._is_quote_tradable(q_no_rmt, require_rth_ready=True) is False
    assert eng._is_quote_tradable(q_fresh_rth, require_rth_ready=True) is True
    # Valuation still accepts yesterday's Yahoo close!
    assert eng._is_quote_usable_for_valuation(q_yest) is True

    # --- 5) P3-1: UsTradingSession.Unknown relies on open > 0 AND prolonged RTH untradable alerts held bot ---
    now_ns = int(time.time() * 1e9)
    snap_unk_ok = types.SimpleNamespace(
        code="SMH", open=96.0, close=95.0, reference=100.0, change_rate=-5.0,
        ts=now_ns, session=sj.UsTradingSession.Unknown, tradable_status=1,
    )
    q_unk_ok = broker._parse_snapshot_quote("SMH", snap_unk_ok)
    assert q_unk_ok is not None and q_unk_ok.rth_session_ready is True
    assert eng._is_quote_tradable(q_unk_ok, require_rth_ready=True) is True

    snap_unk_zero = types.SimpleNamespace(
        code="SMH", open=0.0, close=100.0, reference=100.0, change_rate=0.0,
        ts=now_ns, session=sj.UsTradingSession.Unknown, tradable_status=1,
    )
    q_unk_zero = broker._parse_snapshot_quote("SMH", snap_unk_zero)
    assert q_unk_zero is not None and q_unk_zero.rth_session_ready is False
    assert eng._is_quote_tradable(q_unk_zero, require_rth_ready=True) is False

    # Held bot continuously halted during RTH for >= 5 min -> emits `quote_untradable_alert`!
    broker.get_quote = lambda sym: q_unk_ok  # type: ignore[method-assign]
    bot_held = eng.create_bot(
        CreateBotRequest(
            symbol="SMH", execution_mode="full_auto", anchor_mode="deep_dip",
            budget_usd=3000.0, tranche_weights=[30, 35, 35], buy_drops_pct=[0, 10, 20],
            tp1_pct=15.0, tp2_pct=25.0, trailing_stop_pct=8.0, skim_ratio_pct=70.0,
            immediate_first_tranche=False, reference_high=100.0,
        )
    )
    bot_held.total_shares = 10
    bot_held.avg_cost = 95.0
    db.save_bot(bot_held)

    q_halted = Quote(
        symbol="SMH", price=95.0, prev_close=100.0, change_pct=-5.0,
        high_52w=120.0, low_52w=80.0, drawdown_pct=-20.83,
        timestamp=utc_now_iso(), source="shioaji_us", is_override=False, is_stale=False,
        rth_session_ready=True, is_halted=True,
    )
    broker.get_quote = lambda sym: q_halted  # type: ignore[method-assign]
    # First tick records start timestamp without alerting immediately
    assert eng.evaluate_bot(bot_held) == []
    assert bot_held.id in eng._untradable_rth_since
    # Simulate 6 minutes elapsed -> emits alert once, rate-limited on immediate repeat tick!
    eng._untradable_rth_since[bot_held.id] = time.monotonic() - 360.0
    evs_alert = eng.evaluate_bot(bot_held)
    assert any(e.get("event") == "quote_untradable_alert" for e in evs_alert)
    assert eng.evaluate_bot(bot_held) == []  # rate-limited!
    # Once quote recovers -> clears timer!
    broker.get_quote = lambda sym: q_unk_ok  # type: ignore[method-assign]
    eng.evaluate_bot(bot_held)
    assert bot_held.id not in eng._untradable_rth_since


def test_shioaji_180_opus55_r3_fixes_all_3(tmp_path: Path, monkeypatch: pytest.MonkeyPatch):
    """End-to-end regression suite for all 3 Opus 5.5 Phase 7 R3 findings:
    1) P2-1: `quote_untradable_alert` formats cleanly for Telegram AND every `*_alert` event
             emitted by `strategy_engine.py` has a non-empty formatter in `backend/notifier.py`!
    2) P3-1: Kill switch skips prior-ET-date `needs_review` DAY/ATC orders when broker is healthy
             and a successful poll doesn't list them (reporting them in `unverifiable`, NOT `failed`),
             while still sweeping same-day / live / unhealthy-broker `needs_review` orders!
    3) P3-2: Pausing a bot clears `_untradable_rth_since` (so resume never reports inflated duration),
             and fresh-boot low `time.monotonic()` (< 900s) still fires the first alert at 5 min!
    """
    import re
    import shioaji as sj
    from backend.brokers.base import BrokerOrderUpdate
    from backend.brokers.shioaji_us import ShioajiUSBroker
    from backend.database import utc_now_iso
    from backend.engine import strategy_engine as se_mod
    from backend.models import CreateBotRequest, OrderRecord, PoolAllocation, Quote
    from backend.notifier import format_event_telegram_html

    # --- 1) P2-1: Every `*_alert` event in strategy_engine.py MUST have a non-empty Telegram formatter ---
    se_src = Path(se_mod.__file__).read_text(encoding="utf-8")
    alert_kinds = sorted(set(re.findall(r'"event":\s*"([a-z0-9_]+_alert)"', se_src)))
    assert "quote_untradable_alert" in alert_kinds
    for ak in alert_kinds:
        sample_ev = {
            "event": ak,
            "bot_name": "SMH 寬網格 #1",
            "symbol": "SMH",
            "held_shares": 10,
            "untradable_minutes": 6,
            "reason": "測試告警原因",
            "message": "測試告警訊息",
            "order": {"symbol": "SMH", "action": "SELL", "quantity": 10, "broker_order_id": "SJ-1"},
            "account_label": "實盤",
        }
        html_msg = format_event_telegram_html(sample_ev)
        assert html_msg and len(html_msg.strip()) > 0, f"Missing Telegram formatter for alert event: {ak}"
        if ak == "quote_untradable_alert":
            assert "SMH" in html_msg and "10 股" in html_msg and "6 分鐘" in html_msg

    # --- 2) P3-1: Prior-date expired DAY/ATC `needs_review` excluded from `failed`, reported in `unverifiable` ---
    md = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    broker = ShioajiUSBroker(AppSettings(shioaji_simulation=False), md)
    broker._connected = True
    broker._degraded = False
    broker._api = types.SimpleNamespace(
        account_balance=lambda _acc: None,
        settlements=lambda _acc: [],
        list_positions=lambda _acc: [],
        update_status=lambda *_a, **_kw: None,
        list_trades=lambda: [],
    )
    broker._us_account = sj.Account(
        account_type=sj.AccountType.Intl, person_id="P", broker_id="9A9r", account_id="H123456", signed=True
    )
    db = Database(tmp_path / "p7_r3.db", fixed_mode="shioaji_live")
    s = db.get_settings()
    s.velocity_guard_enabled = False
    s.strict_live_balance_check = False
    db.save_settings(s)
    db.save_pools(PoolAllocation(broker_cash_usd=50_000.0, skimmed_cash_pool_usd=0.0, emergency_cash_usd=0.0, sgov_parked_usd=0.0))
    eng = StrategyEngine(db=db, market_data=md, auto_connect=False)
    eng.broker = broker
    eng.get_market_session = lambda: types.SimpleNamespace(  # type: ignore[method-assign]
        is_rth=True, can_execute_rth_now=True, session="rth", label_zh="正規盤",
        et_date_str="2026-12-04", effective_et_date_str="2026-12-04", next_rth_exec_tw=""
    )

    ord_yest_day = OrderRecord(
        id="ord-yest-nr",
        broker_order_id="SJ-YEST-1",
        broker_type="shioaji_live",
        symbol="SMH",
        action="BUY",
        leg_type="spot",
        order_type="LMT",
        tif="DAY",
        quantity=5,
        limit_price=100.0,
        notional_usd=500.0,
        fee_usd=0.0,
        status="needs_review",
        submitted_et_date="2026-12-03",
        effective_et_date="2026-12-03",
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    ord_today_nr = OrderRecord(
        id="ord-today-nr",
        broker_order_id="SJ-TODAY-1",
        broker_type="shioaji_live",
        symbol="SMH",
        action="BUY",
        leg_type="spot",
        order_type="LMT",
        tif="DAY",
        quantity=5,
        limit_price=100.0,
        notional_usd=500.0,
        fee_usd=0.0,
        status="needs_review",
        submitted_et_date="2026-12-04",
        effective_et_date="2026-12-04",
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db.save_order(ord_yest_day)
    db.save_order(ord_today_nr)

    cancel_calls: list[str] = []
    live_orders: dict[str, BrokerOrderUpdate] = {
        "SJ-TODAY-1": BrokerOrderUpdate(
            broker_order_id="SJ-TODAY-1", symbol="SMH", action="BUY", status="submitted",
            order_qty=5, filled_qty=0, avg_fill_price=None, limit_price=100.0, deals_qty=0,
        )
    }

    def _cxl(bid: str):
        cancel_calls.append(bid)
        if bid in live_orders:
            live_orders[bid].status = "cancelled"
            return True, "cancelled"
        return False, "not found"

    broker.cancel_order = _cxl  # type: ignore[method-assign]
    broker.sync_open_orders = lambda ids: {i: live_orders[i] for i in ids if i in live_orders}  # type: ignore[method-assign]
    broker.get_order_status = lambda bid: live_orders.get(bid)  # type: ignore[method-assign]

    ks = eng.emergency_cancel_all_open_orders("R3 P3-1 kill sweep")
    assert "SJ-TODAY-1" in cancel_calls
    assert "SJ-YEST-1" not in cancel_calls
    assert ks["cancelled"] == 1 and ks["failed"] == 0
    assert any(u["order_id"] == "SJ-YEST-1" for u in ks["unverifiable"])
    assert db.get_order_by_id("ord-yest-nr").status == "needs_review"  # NOT mutated to cancel_pending!

    # If broker is UNHEALTHY, prior-date `needs_review` is NOT blindly trusted as dead — still swept/reported!
    broker._degraded = True
    ks_unhealthy = eng.emergency_cancel_all_open_orders("R3 P3-1 unhealthy kill sweep")
    assert "SJ-YEST-1" in cancel_calls
    assert ks_unhealthy["failed"] >= 1
    assert ks_unhealthy["unverifiable"] == []

    # --- 3) P3-2: Pause clears untradable timer AND fresh-boot monotonic < 900s still fires first alert at 5 min ---
    broker._degraded = False
    q_ok = Quote(
        symbol="SMH", price=95.0, prev_close=100.0, change_pct=-5.0,
        high_52w=120.0, low_52w=80.0, drawdown_pct=-20.83,
        timestamp=utc_now_iso(), source="shioaji_us", is_override=False, is_stale=False,
        rth_session_ready=True, is_halted=False,
    )
    q_halted = Quote(
        symbol="SMH", price=95.0, prev_close=100.0, change_pct=-5.0,
        high_52w=120.0, low_52w=80.0, drawdown_pct=-20.83,
        timestamp=utc_now_iso(), source="shioaji_us", is_override=False, is_stale=False,
        rth_session_ready=True, is_halted=True,
    )
    broker.get_quote = lambda sym: q_ok  # type: ignore[method-assign]
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH", execution_mode="full_auto", anchor_mode="deep_dip",
            budget_usd=3000.0, tranche_weights=[30, 35, 35], buy_drops_pct=[0, 10, 20],
            tp1_pct=15.0, tp2_pct=25.0, trailing_stop_pct=8.0, skim_ratio_pct=70.0,
            immediate_first_tranche=False, reference_high=100.0,
        )
    )
    bot.total_shares = 10
    bot.avg_cost = 95.0
    db.save_bot(bot)

    # Simulate freshly rebooted VPS (`time.monotonic()` starts at 10.0s, well below 900s!)
    fake_mono = {"t": 10.0}
    monkeypatch.setattr(se_mod.time, "monotonic", lambda: fake_mono["t"])
    broker.get_quote = lambda sym: q_halted  # type: ignore[method-assign]

    # T = 10s: starts timer, no alert yet
    assert eng.evaluate_bot(bot) == []
    assert eng._untradable_rth_since[bot.id] == 10.0

    # Pause & resume later -> timer MUST be cleared on pause, so first tick after resume does NOT alert!
    eng.toggle_bot_pause(bot.id, paused=True)
    assert bot.id not in eng._untradable_rth_since
    fake_mono["t"] = 100.0  # still freshly booted (< 900s!)
    eng.toggle_bot_pause(bot.id, paused=False)
    assert eng.evaluate_bot(db.get_bot(bot.id)) == []  # restarts fresh at T = 100s!
    assert eng._untradable_rth_since[bot.id] == 100.0

    # T = 405s (305s after resume, STILL < 900s since boot!) -> MUST fire first alert immediately!
    fake_mono["t"] = 405.0
    evs_first = eng.evaluate_bot(db.get_bot(bot.id))
    alert_evs = [e for e in evs_first if e.get("event") == "quote_untradable_alert"]
    assert len(alert_evs) == 1
    assert alert_evs[0]["untradable_minutes"] == 5
    html_out = format_event_telegram_html(alert_evs[0])
    assert html_out and "SMH" in html_out and "5 分鐘" in html_out

    # T = 500s (95s later, < 900s cooldown) -> rate-limited!
    fake_mono["t"] = 500.0
    assert eng.evaluate_bot(db.get_bot(bot.id)) == []






