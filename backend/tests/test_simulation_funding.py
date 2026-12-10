"""Simulation accounts are usable out of the box; real-money accounts never receive simulated cash.

Covers default pools, self-funding of blank Shioaji simulation ledgers created before they had starting cash,
the buy cash gate / reconciliation when Shioaji `simulation=True` reports 0 or fails, and the live counterparts.
"""

from __future__ import annotations

from pathlib import Path
from types import SimpleNamespace
from typing import Any, Optional

import pytest
from fastapi.testclient import TestClient

from backend import main as main_mod
from backend.brokers.base import BrokerAccountBalance
from backend.brokers.paper import MarketDataProvider
from backend.brokers.shioaji_tw import ShioajiTWBroker
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.database import Database, account_currency, utc_now_iso
from backend.engine.account_manager import AccountManager
from backend.engine.strategy_engine import StrategyEngine
from backend.models import AppSettings, ManualPosition, PoolAllocation, PoolPatchRequest, SpotOrderRequest
from backend.tests.test_anti_default_guard import StrictLiveBroker
from backend.tests.test_multi_account import _bind_main_account_manager, _restore_main_account_manager

# account -> (broker_cash, emergency, total_capital)
SIM_DEFAULTS = {
    "shioaji_sim": (53_962.0, 23_127.0, 77_089.0),
    "shioaji_tw_sim": (700_000.0, 300_000.0, 1_000_000.0),
}
REAL_MONEY = ("shioaji_live", "shioaji_tw_live", "ibkr")


def _cash(p: PoolAllocation) -> tuple[float, float, float]:
    return (p.broker_cash_usd, p.emergency_cash_usd, p.total_capital_usd)


def _write_raw_pools(db: Database, pools: PoolAllocation) -> None:
    """Store a pools row exactly as an older build left it, bypassing save_pools()."""
    with db._tx() as conn:
        conn.execute(
            """
            INSERT INTO kv_store(key, value, updated_at) VALUES ('pools', ?, ?)
            ON CONFLICT(key) DO UPDATE SET value = excluded.value
            """,
            (pools.model_dump_json(), utc_now_iso()),
        )


def _placeholder(emergency: float, confirmed: Optional[bool]) -> PoolAllocation:
    return PoolAllocation(
        total_capital_usd=0.0,
        emergency_cash_usd=emergency,
        broker_cash_usd=0.0,
        balance_confirmed=confirmed,
    )


def _engine_with_broker(
    tmp_path: Path, acct_id: str, balance: Optional[float], *, raises: bool = False
) -> tuple[StrategyEngine, StrictLiveBroker]:
    """Engine whose connected broker claims an authoritative balance of `balance` (worst-case broker API)."""
    eng = AccountManager(db_path=tmp_path / "grid.db", enable_live_yahoo=False).get_account(acct_id).engine
    s = eng.db.get_settings()
    s.velocity_guard_enabled = False
    s.auto_sync_broker_cash = True
    eng.db.save_settings(s)
    assert s.strict_live_balance_check is True and s.block_buy_on_cash_mismatch is True
    bal = (
        BrokerAccountBalance(
            currency=account_currency(acct_id), available_cash_usd=balance, total_cash_usd=balance
        )
        if balance is not None
        else None
    )
    broker = StrictLiveBroker({}, balance=bal)
    broker.broker_type = acct_id  # type: ignore[assignment]
    broker.balance_raises = raises
    eng.broker = broker
    eng._must_queue_for_rth = lambda _s=None: False  # type: ignore[method-assign]
    return eng, broker


# ---------- Default pools ----------


@pytest.mark.parametrize("acct_id", list(SIM_DEFAULTS))
def test_new_shioaji_sim_accounts_start_funded(tmp_path: Path, acct_id: str) -> None:
    p = Database(tmp_path / "grid.db", fixed_mode=acct_id).get_pools()
    assert _cash(p) == SIM_DEFAULTS[acct_id]
    assert p.balance_confirmed is True


@pytest.mark.parametrize("acct_id", REAL_MONEY)
def test_real_money_accounts_always_start_at_zero_unconfirmed(tmp_path: Path, acct_id: str) -> None:
    by_get = Database(tmp_path / "a.db", fixed_mode=acct_id).get_pools()
    by_snapshot = Database(tmp_path / "b.db", fixed_mode=acct_id).get_portfolio_valuation_snapshot()[0]
    for p in (by_get, by_snapshot):
        assert _cash(p) == (0.0, 0.0, 0.0)
        assert p.balance_confirmed is False


# ---------- Self-funding of ledgers that already exist on disk ----------


@pytest.mark.parametrize("via_snapshot", [False, True])
@pytest.mark.parametrize("acct_id", list(SIM_DEFAULTS))
@pytest.mark.parametrize("emergency,confirmed", [(0.0, False), (23_127.0, None), (23_127.0, False)])
def test_existing_blank_sim_ledger_is_funded_once(
    tmp_path: Path, acct_id: str, emergency: float, confirmed: Optional[bool], via_snapshot: bool
) -> None:
    path = tmp_path / "grid.db"
    old = _placeholder(emergency, confirmed)
    old.core_stock_target_pct = 35.0
    _write_raw_pools(Database(path, fixed_mode=acct_id), old)

    db = Database(path, fixed_mode=acct_id)
    p = db.get_portfolio_valuation_snapshot()[0] if via_snapshot else db.get_pools()
    assert _cash(p) == SIM_DEFAULTS[acct_id]
    assert p.balance_confirmed is True
    assert p.core_stock_target_pct == 35.0
    # Persisted, and repeated reads / restarts do not rewrite it.
    assert Database(path, fixed_mode=acct_id).get_pools() == p


@pytest.mark.parametrize("acct_id", REAL_MONEY)
@pytest.mark.parametrize("emergency,confirmed", [(0.0, False), (23_127.0, None), (23_127.0, False)])
def test_existing_blank_real_money_ledger_is_never_funded(
    tmp_path: Path, acct_id: str, emergency: float, confirmed: Optional[bool]
) -> None:
    db = Database(tmp_path / "grid.db", fixed_mode=acct_id)
    old = _placeholder(emergency, confirmed)
    _write_raw_pools(db, old)
    assert db.get_pools() == old
    assert db.get_portfolio_valuation_snapshot()[0] == old


def test_sim_ledger_with_any_activity_or_nonzero_balance_is_left_alone(tmp_path: Path) -> None:
    held = Database(tmp_path / "held.db", fixed_mode="shioaji_tw_sim")
    _write_raw_pools(held, _placeholder(0.0, False))
    held.save_manual_position(ManualPosition(symbol="2330", shares=1, avg_cost=1000.0, total_cost_basis=1000.0))
    assert held.get_pools().broker_cash_usd == 0.0

    # A corrupt row still counts as activity.
    corrupt = Database(tmp_path / "corrupt.db", fixed_mode="shioaji_tw_sim")
    _write_raw_pools(corrupt, _placeholder(0.0, False))
    with corrupt._tx() as conn:
        conn.execute(
            "INSERT INTO manual_positions(symbol, data, updated_at) VALUES ('2330', '{bad', ?)", (utc_now_iso(),)
        )
    assert corrupt.get_pools().broker_cash_usd == 0.0

    custom = Database(tmp_path / "custom.db", fixed_mode="shioaji_sim")
    _write_raw_pools(custom, _placeholder(5_000.0, None))
    assert custom.get_pools().emergency_cash_usd == 5_000.0


@pytest.mark.parametrize("acct_id", list(SIM_DEFAULTS))
@pytest.mark.parametrize("amount", [0.0, 123_456.0])
def test_user_edited_sim_cash_is_never_overwritten(tmp_path: Path, acct_id: str, amount: float) -> None:
    path = tmp_path / "grid.db"
    eng = AccountManager(db_path=path, enable_live_yahoo=False).get_account(acct_id).engine
    eng.patch_pools(
        PoolPatchRequest(
            broker_cash_usd=amount,
            emergency_cash_usd=0.0,
            total_capital_usd=amount,
            expected_version=eng.db.get_pools().version,
        )
    )
    reopened = AccountManager(db_path=path, enable_live_yahoo=False).get_account(acct_id)
    assert _cash(reopened.db.get_pools()) == (amount, 0.0, amount)
    assert reopened.engine.get_dashboard_snapshot()["summary"]["balance_unconfirmed"] is False


# ---------- Buy gate and reconciliation ----------


@pytest.mark.parametrize("acct_id,symbol,price", [("shioaji_sim", "SMH", 100.0), ("shioaji_tw_sim", "2330", 100.0)])
@pytest.mark.parametrize("balance,raises", [(0.0, False), (None, False), (None, True), (9_999_999.0, False)])
def test_sim_buys_use_local_cash_whatever_the_broker_reports(
    tmp_path: Path, acct_id: str, symbol: str, price: float, balance: Optional[float], raises: bool
) -> None:
    eng, broker = _engine_with_broker(tmp_path, acct_id, balance, raises=raises)
    cash = SIM_DEFAULTS[acct_id][0]

    eng.reconcile_positions()
    assert eng.db.get_pools().broker_cash_usd == cash
    assert eng._last_reconciliation["cash"]["status"] != "mismatch"

    assert eng._evaluate_buy_cash_gate(cash / 2, force_refresh_broker=True)["allowed"] is True
    # Simulated cash is still a real limit, even if the broker claims more.
    over = eng._evaluate_buy_cash_gate(cash + 1.0, force_refresh_broker=True)
    assert over["allowed"] is False and over["block_code"] == "insufficient_cash"

    guard = eng.get_dashboard_snapshot()["anti_default_guard"]
    assert guard["effective_free_cash_usd"] == cash
    assert guard["cash_block_active"] is False

    eng.place_spot_order(SpotOrderRequest(symbol=symbol, action="BUY", quantity=1, limit_price=price, tif=eng._default_tif()))
    assert len(broker.placed_orders) == 1
    assert broker.balance_query_count == 0


@pytest.mark.parametrize("acct_id", list(SIM_DEFAULTS))
def test_broker_cash_sync_cannot_wipe_simulated_cash(tmp_path: Path, acct_id: str) -> None:
    eng, _ = _engine_with_broker(tmp_path, acct_id, 0.0)
    with pytest.raises(ValueError, match="模擬"):
        eng.apply_broker_cash_sync()
    with pytest.raises(ValueError, match="模擬"):
        eng.sync_broker_balance_to_pools()
    assert _cash(eng.db.get_pools()) == SIM_DEFAULTS[acct_id]


@pytest.mark.parametrize("acct_id", ["shioaji_live", "shioaji_tw_live"])
@pytest.mark.parametrize(
    "balance,raises,code",
    [(0.0, False, "cash_mismatch"), (None, False, "balance_unavailable"), (None, True, "balance_unavailable")],
)
def test_live_buys_stay_blocked_when_broker_cash_is_zero_or_unverifiable(
    tmp_path: Path, acct_id: str, balance: Optional[float], raises: bool, code: str
) -> None:
    eng, broker = _engine_with_broker(tmp_path, acct_id, balance, raises=raises)
    eng.db.save_pools(PoolAllocation(broker_cash_usd=50_000.0, emergency_cash_usd=0.0), confirm_balance=True)
    gate = eng._evaluate_buy_cash_gate(100.0, force_refresh_broker=True)
    assert gate["allowed"] is False and gate["block_code"] == code
    assert broker.balance_query_count >= 1


def test_simulation_ledger_with_live_broker_keeps_strict_guard(tmp_path: Path) -> None:
    """Both sides must be simulation before the live balance check is skipped."""
    eng, broker = _engine_with_broker(tmp_path, "shioaji_sim", None)
    broker.broker_type = "shioaji_live"
    assert eng._evaluate_buy_cash_gate(100.0)["block_code"] == "balance_unavailable"

    eng2, broker2 = _engine_with_broker(tmp_path / "x", "shioaji_live", None)
    broker2.broker_type = "shioaji_sim"
    eng2.db.save_pools(PoolAllocation(broker_cash_usd=50_000.0), confirm_balance=True)
    assert eng2._evaluate_buy_cash_gate(100.0)["block_code"] == "balance_unavailable"


def test_shioaji_adapters_ignore_balance_only_in_simulation() -> None:
    calls: list[Any] = []

    def account_balance(*args: Any, **kwargs: Any) -> Any:
        calls.append(args)
        return SimpleNamespace(currency="USD", balance=0.0, buying_power=0.0, acc_balance=0.0, errmsg="")

    api = SimpleNamespace(account_balance=account_balance, settlements=lambda *_a, **_k: [])
    cases = (
        (ShioajiUSBroker, "_us_account", "shioaji_sim", "shioaji_live"),
        (ShioajiTWBroker, "_tw_account", "shioaji_tw_sim", "shioaji_tw_live"),
    )
    for cls, acct_attr, sim_id, live_id in cases:
        for acct_id, simulation in ((sim_id, True), (live_id, False)):
            b = cls(AppSettings(broker_type=acct_id, shioaji_simulation=simulation), MarketDataProvider())
            b._api, b._connected = api, True
            setattr(b, acct_attr, object())
            calls.clear()
            bal = b.get_account_balance()
            if simulation:
                assert bal is None and calls == []
            else:
                assert bal is not None and bal.available_cash_usd == 0.0 and len(calls) == 1


# ---------- API surface used by the wallet / account switcher ----------


def test_api_shows_funded_sims_and_unconfirmed_live(tmp_path: Path) -> None:
    am = AccountManager(db_path=tmp_path / "grid.db", enable_live_yahoo=False)
    for acct_id in ("shioaji_sim", "shioaji_tw_sim"):
        _write_raw_pools(am.get_account(acct_id).db, _placeholder(0.0, False))
    orig = _bind_main_account_manager(main_mod, am)
    try:
        client = TestClient(main_mod.app)
        by_id = {a["account_id"]: a for a in client.get("/api/accounts").json()["accounts"]}
        for acct_id, (cash, _, _) in SIM_DEFAULTS.items():
            assert by_id[acct_id]["broker_cash_native"] == cash
            assert by_id[acct_id]["balance_unconfirmed"] is False

            hdr = {"X-Account-Id": acct_id}
            dash = client.get("/api/dashboard", headers=hdr).json()
            assert dash["summary"]["available_broker_cash_usd"] == cash
            assert dash["summary"]["balance_unconfirmed"] is False
            res = client.patch(
                "/api/pools",
                headers=hdr,
                json={"broker_cash_usd": cash + 1_000.0, "expected_version": dash["pools"]["version"]},
            )
            assert res.status_code == 200 and res.json()["broker_cash_usd"] == cash + 1_000.0
        for acct_id in ("shioaji_live", "shioaji_tw_live"):
            assert by_id[acct_id]["broker_cash_native"] == 0.0
            assert by_id[acct_id]["balance_unconfirmed"] is True
    finally:
        _restore_main_account_manager(main_mod, orig)
