"""Regressions for silent conservative TW monthly-rebate T+2 fee reconciliation & RTH stale snapshot TTL."""

from __future__ import annotations

import json
import time
from datetime import datetime, timezone
from pathlib import Path
from unittest.mock import patch

from backend.brokers.base import BrokerAccountBalance, BrokerConnectionStatus, BrokerOrderRequest, BrokerOrderResult, BrokerPosition
from backend.brokers.shioaji_tw import ShioajiTWBroker
from backend.database import Database
from backend.brokers.paper import MarketDataProvider
from backend.engine.strategy_engine import StrategyEngine
from backend.models import AppSettings, Quote
from backend.tests.live_identity import SyntheticBrokerAdapter


class _FakeTwLiveBroker(SyntheticBrokerAdapter):
    broker_type = "shioaji_tw_live"
    supports_live_balance_check = True

    def __init__(self, balance: BrokerAccountBalance) -> None:
        self._balance = balance
        self._positions: list[BrokerPosition] = []

    def connect(self) -> BrokerConnectionStatus:
        return self.get_status()

    def disconnect(self) -> None:
        return None

    def get_status(self) -> BrokerConnectionStatus:
        return BrokerConnectionStatus(mode="shioaji_tw_live", connected=True, message="ok")

    def get_quote(self, symbol: str) -> Quote:
        return Quote(
            symbol=symbol, price=95.0, prev_close=96.4, change_pct=-1.45,
            high_52w=110.0, low_52w=80.0, drawdown_pct=-13.6,
            timestamp=datetime.now(timezone.utc).isoformat(), source="shioaji_tw",
            rth_session_ready=True,
        )

    def get_kbars(self, symbol: str, days: int = 120):
        return []

    def place_order(self, req: BrokerOrderRequest) -> BrokerOrderResult:
        raise NotImplementedError

    def cancel_order(self, broker_order_id: str) -> tuple[bool, str]:
        return True, "ok"

    def list_positions(self) -> list[BrokerPosition]:
        return list(self._positions)

    def get_account_balance(self) -> BrokerAccountBalance:
        return self._balance


def _seed_live_tw_fills(db: Database, created_iso: str) -> None:
    """Seed the exact 7 real-money TW fills from 2026-12-07 (discounted total NT$38,293.50 vs statutory NT$38,335)."""
    fills = [
        ("ord-1", "3231", 27, 160.0, 4320.0, 1.0),
        ("ord-2", "2317", 33, 219.5, 7243.5, 2.0),
        ("ord-3", "2308", 4, 1135.0, 4540.0, 1.0),
        ("ord-4", "2345", 2, 1500.0, 3000.0, 1.0),
        ("ord-5", "2382", 27, 260.0, 7020.0, 2.0),
        ("ord-6", "0050", 25, 95.0, 2375.0, 1.0),
        ("ord-7", "0050", 103, 95.0, 9785.0, 2.0),
    ]
    for i, (oid, sym, qty, px, notional, fee) in enumerate(fills, 1):
        db.record_order_fill(
            order_id=oid,
            broker_order_id=f"brk-{i}",
            symbol=sym,
            action="BUY",
            delta_qty=qty,
            cum_filled_qty=qty,
            fill_price=px,
            notional_usd=notional,
            fee_usd=fee,
            created_at=created_iso,
        )


def _make_tw_live_engine(tmp_path: Path, bal: BrokerAccountBalance) -> tuple[Database, StrategyEngine, _FakeTwLiveBroker]:
    db = Database(tmp_path / "grid_trader.db", fixed_mode="shioaji_tw_live")
    s = db.get_settings()
    s.auto_sync_broker_cash = False  # Real live default: silent TW monthly-rebate fee cap works without arbitrary auto-sync!
    s.cash_reconcile_tolerance_usd = 1.0
    s.tw_fee_discount = 0.2
    db.save_settings(s)
    pools = db.get_pools()
    pools.total_capital_usd = 100000.0
    pools.broker_cash_usd = 61706.5
    pools.emergency_cash_usd = 0.0
    pools.skimmed_cash_pool_usd = 0.0
    pools.sgov_parked_usd = 0.0
    db.save_pools(pools, confirm_balance=True)
    broker = _FakeTwLiveBroker(bal)
    eng = StrategyEngine(db, MarketDataProvider(enable_live_yahoo=False, allow_overrides=False), auto_connect=False)
    broker.attach(eng)
    return db, eng, broker


def test_tw_monthly_rebate_fee_gap_silently_aligns_downward_and_blocks_withdrawals(tmp_path: Path) -> None:
    now_iso = datetime.now(timezone.utc).isoformat()
    # Exact SinoPac 2026-12-07 numbers: bank=100,000, T+2 payable=-38,335 => eff=61,665 vs local=61,706.5 (-41.50 TWD)
    bal = BrokerAccountBalance(
        currency="TWD",
        available_cash_usd=100000.0,
        total_cash_usd=100000.0,
        pending_settlement_usd=-38335.0,
        pending_payable_usd=38335.0,
        pending_receivable_usd=0.0,
        settlement_verified=True,
    )
    db, eng, broker = _make_tw_live_engine(tmp_path, bal)
    _seed_live_tw_fills(db, now_iso)

    # 1) First reconcile silently aligns 61,706.5 -> 61,665.0 with ZERO mismatch warning (and silent Telegram flag)
    recon = eng.reconcile_positions()
    assert recon["status"] == "matched"
    assert recon["cash"]["status"] == "synced"
    assert recon["cash"]["auto_synced"] is True
    assert recon["cash"]["fee_rebate_adjusted"] is True
    assert db.get_pools().broker_cash_usd == 61665.0
    absorbed = json.loads(db.get_kv("tw_fee_rebate_absorbed") or "{}")
    assert sum(absorbed.values()) == 41.5

    # 2) Subsequent NT$40 external bank withdrawal (exceeds remaining NT$7.50 cap) MUST NOT be absorbed
    broker._balance = BrokerAccountBalance(
        currency="TWD",
        available_cash_usd=99960.0,
        total_cash_usd=99960.0,
        pending_settlement_usd=-38335.0,
        pending_payable_usd=38335.0,
        pending_receivable_usd=0.0,
        settlement_verified=True,
    )
    recon2 = eng.reconcile_positions()
    assert recon2["status"] == "mismatch"
    assert recon2["cash"]["status"] == "mismatch"
    assert db.get_pools().broker_cash_usd == 61665.0  # untouched!


def test_tw_external_withdrawal_during_t2_never_absorbed(tmp_path: Path) -> None:
    now_iso = datetime.now(timezone.utc).isoformat()
    # External NT$500 withdrawal during T+2 -> shortfall 541.50 > cap 49.00 -> MUST flag mismatch
    bal = BrokerAccountBalance(
        currency="TWD",
        available_cash_usd=99500.0,
        total_cash_usd=99500.0,
        pending_settlement_usd=-38335.0,
        pending_payable_usd=38335.0,
        pending_receivable_usd=0.0,
        settlement_verified=True,
    )
    db, eng, _ = _make_tw_live_engine(tmp_path, bal)
    _seed_live_tw_fills(db, now_iso)
    recon = eng.reconcile_positions()
    assert recon["status"] == "mismatch"
    assert recon["cash"]["status"] == "mismatch"
    assert db.get_pools().broker_cash_usd == 61706.5


def test_tw_surplus_during_t2_never_auto_syncs_upward(tmp_path: Path) -> None:
    now_iso = datetime.now(timezone.utc).isoformat()
    # Broker reports higher effective balance (+30 TWD) while T+2 unsettled -> NEVER auto-sync upward
    bal = BrokerAccountBalance(
        currency="TWD",
        available_cash_usd=100030.0,
        total_cash_usd=100030.0,
        pending_settlement_usd=-38293.5,
        pending_payable_usd=38293.5,
        pending_receivable_usd=0.0,
        settlement_verified=True,
    )
    db, eng, _ = _make_tw_live_engine(tmp_path, bal)
    _seed_live_tw_fills(db, now_iso)
    recon = eng.reconcile_positions()
    assert recon["status"] == "mismatch"
    assert db.get_pools().broker_cash_usd == 61706.5


def test_tw_stale_snapshot_ttl_short_during_rth_long_offhours() -> None:
    s = AppSettings()
    md = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    brk = ShioajiTWBroker(s, md)
    brk._subscribed_symbols["0050"] = object()
    stale_q = Quote(
        symbol="0050", price=96.4, prev_close=96.4, change_pct=0.0,
        high_52w=100.0, low_52w=80.0, drawdown_pct=-3.6,
        timestamp="2026-12-04T05:30:00+00:00", source="shioaji_tw",
        is_stale=True, rth_session_ready=True,
    )
    brk._snap_cache["0050"] = (time.monotonic(), stale_q)

    # Monday 09:01 CST (active TW RTH) -> short snapshot TTL (not 180s)
    rth_dt = datetime(2026, 12, 7, 9, 1, 0, tzinfo=timezone.utc).replace(tzinfo=None)
    from backend.engine.market_hours import TW_TZ
    rth_tw = rth_dt.replace(tzinfo=TW_TZ)
    off_tw = datetime(2026, 12, 7, 8, 50, 0, tzinfo=TW_TZ)

    class _FakeDT(datetime):
        cur = rth_tw
        @classmethod
        def now(cls, tz=None):
            return cls.cur

    with patch("backend.brokers.shioaji_tw.datetime", _FakeDT):
        assert brk._effective_snap_ttl("0050") == brk._snap_ttl_sec
        _FakeDT.cur = off_tw
        assert brk._effective_snap_ttl("0050") == brk._offhours_subscribed_snap_ttl_sec


def test_tw_corrupt_fee_rebate_kv_fails_closed(tmp_path: Path) -> None:
    now_iso = datetime.now(timezone.utc).isoformat()
    bal = BrokerAccountBalance(
        currency="TWD",
        available_cash_usd=100000.0,
        total_cash_usd=100000.0,
        pending_settlement_usd=-38335.0,
        pending_payable_usd=38335.0,
        pending_receivable_usd=0.0,
        settlement_verified=True,
    )
    db, eng, _ = _make_tw_live_engine(tmp_path, bal)
    _seed_live_tw_fills(db, now_iso)
    db.set_kv("tw_fee_rebate_absorbed", "{corrupt-json")
    recon = eng.reconcile_positions()
    assert recon["status"] == "mismatch"
    assert db.get_pools().broker_cash_usd == 61706.5
