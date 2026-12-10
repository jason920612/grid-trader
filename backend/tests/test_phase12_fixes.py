"""Phase 12 regression tests:
1. Live SinoPac bank balance sync (`sync_broker_balance_to_pools` + `POST /api/pools/sync-broker-balance`)
   for both TW (`100,000 TWD`) and US (`907.74 USD`), with fail-closed guards (paper, currency mismatch,
   unverified settlements, open/needs_review orders, pending payables & skimmed pool deduction).
2. Brand-new empty unconfirmed live account auto-initialization on first verified bank balance read
   (while NEVER silently touching legacy `balance_confirmed=None` `$23,127` accounts).
3. Shioaji v1.8.0 `account_balance(account, currency="USD")` & TW `AccountBalance` without `.status` + errmsg guard,
   plus clear H-account diagnostic when API key only returns TW Stock (S) account.
4. Explicit `confirm_cross_tier=True` on `POST /api/accounts/copy-shioaji-credentials` keeping target simulation
   mode strictly pinned while default (`confirm_cross_tier=False`) remains rejected.
"""

from __future__ import annotations

from dataclasses import dataclass
from datetime import datetime, timedelta, timezone
from decimal import Decimal
from pathlib import Path
from types import SimpleNamespace
from typing import Any

import pytest
from fastapi.testclient import TestClient

from backend import main as main_mod
from backend.brokers.base import BrokerAccountBalance, BrokerConnectionStatus, BrokerOrderResult
from backend.brokers.paper import MarketDataProvider
from backend.brokers.shioaji_tw import ShioajiTWBroker
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.engine.account_manager import AccountManager
from backend.engine.market_hours import MarketSessionInfo
from backend.models import AppSettings, CreateBotRequest, OrderRecord, Quote, SpotOrderRequest


@dataclass
class _MockTWBalance:
    acc_balance: int
    date: str = "2026-12-04 22:45:17"
    errmsg: str = ""


@dataclass
class _MockIntlBalance:
    account_type: str = "H"
    currency: str = "USD"
    balance: Decimal = Decimal("907.74")
    buying_power: Decimal = Decimal("907.74")


def test_brand_new_empty_live_tw_auto_initializes_from_sinopac_100k_twd_while_legacy_preserved(
    tmp_path: Path,
) -> None:
    mgr = AccountManager(db_path=tmp_path / "p12_autoinit.db", enable_live_yahoo=False)

    # 1) Brand-new empty unconfirmed `shioaji_tw_live`: starts at 0.0 / balance_confirmed=False
    tw_ctx = mgr.get_account("shioaji_tw_live")
    tw_pools = tw_ctx.db.get_pools()
    assert tw_pools.broker_cash_usd == 0.0
    assert tw_pools.emergency_cash_usd == 0.0
    assert tw_pools.balance_confirmed is False

    tw_eng = tw_ctx.engine
    tw_eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]
    tw_eng.broker.list_positions = lambda: []  # type: ignore[method-assign]
    tw_eng.broker.get_account_balance = lambda: BrokerAccountBalance(  # type: ignore[method-assign]
        currency="TWD",
        available_cash_usd=100_000.0,
        total_cash_usd=100_000.0,
        pending_settlement_usd=0.0,
        pending_payable_usd=0.0,
        pending_receivable_usd=0.0,
        settlement_verified=True,
        message="OK",
    )

    rec = tw_eng.reconcile_positions()
    assert rec["cash"]["auto_synced"] is True
    assert rec["cash"]["broker_available_cash_usd"] == 100_000.0
    updated_tw_pools = tw_ctx.db.get_pools()
    assert updated_tw_pools.broker_cash_usd == 100_000.0
    assert updated_tw_pools.balance_confirmed is True
    assert updated_tw_pools.total_capital_usd >= 100_000.0

    # 2) Legacy unconfirmed `shioaji_live` (emergency_cash_usd=23127.0, balance_confirmed=False/None) MUST NOT auto-sync!
    us_ctx = mgr.get_account("shioaji_live")
    us_p = us_ctx.db.get_pools()
    us_p.broker_cash_usd = 0.0
    us_p.emergency_cash_usd = 23_127.0
    us_ctx.db.save_pools(us_p, confirm_balance=False)
    assert us_ctx.db.get_pools().balance_confirmed is False

    us_eng = us_ctx.engine
    us_eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]
    us_eng.broker.list_positions = lambda: []  # type: ignore[method-assign]
    us_eng.broker.get_account_balance = lambda: BrokerAccountBalance(  # type: ignore[method-assign]
        currency="USD",
        available_cash_usd=907.74,
        total_cash_usd=907.74,
        pending_settlement_usd=0.0,
        pending_payable_usd=0.0,
        pending_receivable_usd=0.0,
        settlement_verified=True,
        message="OK",
    )
    us_rec = us_eng.reconcile_positions()
    assert us_rec["cash"]["auto_synced"] is False
    assert us_rec["cash"]["broker_available_cash_usd"] == pytest.approx(907.74, abs=0.01)
    assert us_ctx.db.get_pools().broker_cash_usd == 0.0
    assert us_ctx.db.get_pools().emergency_cash_usd == 23_127.0
    assert us_ctx.db.get_pools().balance_confirmed is False


def test_sync_broker_balance_endpoint_and_fail_closed_guards(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    mgr = AccountManager(db_path=tmp_path / "p12_sync.db", enable_live_yahoo=False)
    monkeypatch.setattr(main_mod, "account_manager", mgr)
    monkeypatch.setattr(main_mod, "db", mgr.get_active_account().db)
    monkeypatch.setattr(main_mod, "engine", mgr.get_active_account().engine)
    monkeypatch.setattr(main_mod, "market_data", mgr.get_active_account().market_data)
    main_mod._cache_global_settings(mgr.config_db.get_settings())
    client = TestClient(main_mod.app)

    # Paper account rejected
    r_paper = client.post("/api/pools/sync-broker-balance", headers={"X-Account-Id": "paper"})
    assert r_paper.status_code == 400
    assert "紙上模擬" in r_paper.json()["detail"]

    # Live US account syncs 907.74 USD cleanly
    us_eng = mgr.get_account("shioaji_live").engine
    us_eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]
    us_eng.broker.list_positions = lambda: []  # type: ignore[method-assign]
    bal_box: dict[str, Any] = {
        "bal": BrokerAccountBalance(
            currency="USD",
            available_cash_usd=907.74,
            total_cash_usd=907.74,
            pending_settlement_usd=0.0,
            pending_payable_usd=0.0,
            pending_receivable_usd=0.0,
            settlement_verified=True,
            message="OK",
        )
    }
    us_eng.broker.get_account_balance = lambda: bal_box["bal"]  # type: ignore[method-assign]

    r_ok = client.post("/api/pools/sync-broker-balance", headers={"X-Account-Id": "shioaji_live"})
    assert r_ok.status_code == 200
    body = r_ok.json()
    assert body["ok"] is True
    assert body["new_broker_cash_usd"] == pytest.approx(907.74, abs=0.01)
    assert body["pools"]["broker_cash_usd"] == pytest.approx(907.74, abs=0.01)
    assert body["pools"]["balance_confirmed"] is True

    # Fail-closed on currency mismatch (TWD returned on US account!)
    bal_box["bal"] = BrokerAccountBalance(
        currency="TWD",
        available_cash_usd=100_000.0,
        total_cash_usd=100_000.0,
        settlement_verified=True,
    )
    r_ccy = client.post("/api/pools/sync-broker-balance", headers={"X-Account-Id": "shioaji_live"})
    assert r_ccy.status_code == 400
    assert "幣別" in r_ccy.json()["detail"]

    # Fail-closed on unverified settlements
    bal_box["bal"] = BrokerAccountBalance(
        currency="USD",
        available_cash_usd=907.74,
        total_cash_usd=907.74,
        settlement_verified=False,
    )
    r_unv = client.post("/api/pools/sync-broker-balance", headers={"X-Account-Id": "shioaji_live"})
    assert r_unv.status_code == 400
    assert "settlements" in r_unv.json()["detail"]

    # Fail-closed when an open order exists
    bal_box["bal"] = BrokerAccountBalance(
        currency="USD",
        available_cash_usd=907.74,
        total_cash_usd=907.74,
        settlement_verified=True,
    )
    us_eng.db.save_order(
        OrderRecord(
            id="ord-open-sync-1",
            broker_order_id="SJ-OPEN-1",
            broker_type="shioaji_live",
            bot_id="manual-spot",
            bot_name="手動現股",
            leg_type="spot",
            leg_index=0,
            symbol="SMH",
            action="BUY",
            order_type="LMT",
            tif="DAY",
            quantity=1,
            limit_price=200.0,
            notional_usd=200.0,
            fee_usd=0.0,
            status="submitted",
            created_at="2026-12-04T14:00:00+00:00",
        )
    )
    r_open = client.post("/api/pools/sync-broker-balance", headers={"X-Account-Id": "shioaji_live"})
    assert r_open.status_code == 400
    assert "在途掛單" in r_open.json()["detail"]


def test_shioaji_v180_balance_parsing_and_missing_h_account_diagnostic() -> None:
    md = MarketDataProvider(enable_live_yahoo=False)

    # 1) TW Shioaji v1.8.0 `AccountBalance(acc_balance=100000, date=..., errmsg='')` without `.status`
    tw_settings = AppSettings(broker_type="shioaji_tw_live", shioaji_simulation=False)
    tw_broker = ShioajiTWBroker(tw_settings, md)
    tw_broker._connected = True
    tw_broker._tw_account = SimpleNamespace(account_id="0700017", account_type="S", signed=True)
    tw_broker._api = SimpleNamespace(
        account_balance=lambda acct: _MockTWBalance(acc_balance=100000, errmsg=""),
        settlements=lambda acct: [
            SimpleNamespace(date="2026-12-04", amount=0, T=0),
            SimpleNamespace(date="2026-12-07", amount=0, T=1),
            SimpleNamespace(date="2026-12-08", amount=0, T=2),
        ],
    )
    tw_bal = tw_broker.get_account_balance()
    assert tw_bal is not None
    assert tw_bal.currency == "TWD"
    assert tw_bal.available_cash_usd == 100_000.0
    assert tw_bal.settlement_verified is True

    # Non-empty errmsg with 0 balance fails closed
    tw_broker._api = SimpleNamespace(
        account_balance=lambda acct: _MockTWBalance(acc_balance=0, errmsg="查詢逾時"),
        settlements=lambda acct: [],
    )
    assert tw_broker.get_account_balance() is None

    # 2) US Shioaji v1.8.0 passes `currency="USD"` and parses `IntlAccountBalance(907.74)`
    us_settings = AppSettings(broker_type="shioaji_live", shioaji_simulation=False)
    us_broker = ShioajiUSBroker(us_settings, md)
    us_broker._connected = True
    us_broker._us_account = SimpleNamespace(account_id="H001", account_type="H", signed=True)
    seen_ccy: list[Any] = []

    def _mock_us_bal(acct: Any, currency: Any = None) -> _MockIntlBalance:
        seen_ccy.append(currency)
        return _MockIntlBalance(currency="USD", balance=Decimal("907.74"), buying_power=Decimal("907.74"))

    us_broker._api = SimpleNamespace(
        account_balance=_mock_us_bal,
        settlements=lambda acct: [],
    )
    us_bal = us_broker.get_account_balance()
    assert seen_ccy == ["USD"]
    assert us_bal is not None
    assert us_bal.currency == "USD"
    assert us_bal.available_cash_usd == pytest.approx(907.74, abs=0.01)

    # 3) US login with ONLY TW Stock (S) account returns clear diagnostic about enabling 複委託 H account
    us_settings_conn = AppSettings(
        broker_type="shioaji_live",
        shioaji_simulation=False,
        shioaji_api_key="dummy-k",
        shioaji_secret_key="dummy-s",
        shioaji_ca_path="/tmp/fake.pfx",
        shioaji_ca_password="pw",
    )
    us_broker2 = ShioajiUSBroker(us_settings_conn, md)

    class _OnlyStockApi:
        def __init__(self, simulation: bool = False) -> None:
            self.simulation = simulation

        def login(self, api_key: str, secret_key: str) -> list[Any]:
            return [SimpleNamespace(account_id="0700017", account_type="S", signed=True)]

        def activate_ca(self, **kwargs: Any) -> bool:
            return True

        def logout(self) -> None:
            pass

    us_broker2._import_shioaji = lambda: SimpleNamespace(Shioaji=_OnlyStockApi)  # type: ignore[method-assign]
    st: BrokerConnectionStatus = us_broker2.connect()
    assert st.connected is False
    assert "台股 S 帳戶" in st.message
    assert "複委託" in st.message


def test_copy_shioaji_credentials_explicit_cross_tier_preserves_target_live_mode(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    mgr = AccountManager(db_path=tmp_path / "p12_copy.db", enable_live_yahoo=False)
    monkeypatch.setattr(main_mod, "account_manager", mgr)
    monkeypatch.setattr(main_mod, "db", mgr.get_active_account().db)
    monkeypatch.setattr(main_mod, "engine", mgr.get_active_account().engine)
    monkeypatch.setattr(main_mod, "market_data", mgr.get_active_account().market_data)
    main_mod._cache_global_settings(mgr.config_db.get_settings())
    client = TestClient(main_mod.app)

    # Save credentials only on shioaji_sim
    sim_db = mgr.get_account("shioaji_sim").db
    sim_s = sim_db.get_settings()
    sim_s.shioaji_api_key = "TEST-KEY-123"
    sim_s.shioaji_secret_key = "TEST-SEC-456"
    sim_s.shioaji_ca_path = "/home/trader/grid-trader/certs/Sinopac.pfx"
    sim_s.shioaji_ca_password = "CA-PW"
    sim_s.shioaji_person_id = "A123456789"
    sim_db.save_settings(sim_s)

    # Default (confirm_cross_tier=False) STILL strictly rejected!
    r_reject = client.post(
        "/api/accounts/copy-shioaji-credentials",
        json={"source_account_id": "shioaji_sim", "target_account_id": "shioaji_tw_live"},
    )
    assert r_reject.status_code == 400

    # Explicit confirm_cross_tier=True succeeds AND keeps shioaji_tw_live simulation=False!
    r_ok = client.post(
        "/api/accounts/copy-shioaji-credentials",
        json={
            "source_account_id": "shioaji_sim",
            "target_account_id": "shioaji_tw_live",
            "confirm_cross_tier": True,
        },
    )
    assert r_ok.status_code == 200
    tw_live_s = mgr.get_account("shioaji_tw_live").db.get_settings()
    assert tw_live_s.shioaji_api_key == "TEST-KEY-123"
    assert tw_live_s.shioaji_secret_key == "TEST-SEC-456"
    assert tw_live_s.shioaji_ca_path == "/home/trader/grid-trader/certs/Sinopac.pfx"
    assert tw_live_s.shioaji_simulation is False


def test_sync_broker_balance_refuses_payables_receivables_and_holiday_delayed_unposted_buys(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """Phase 12 Round 1 P1-1 & P2-4 regression:
    - Refuses sync when ANY unsettled payable (e.g. 30k external trade) + unposted local buy (40k) exist.
    - Refuses UPWARD sync when a local BUY fill is past nominal T+2 settlement date (5 days ago)
      but still within +1 business day / +10 calendar days Taiwan holiday margin (while allowing DOWNWARD sync).
    - Refuses sync when ANY pending receivable (e.g. +20k unsettled sale) exists so proceeds are never erased.
    - Deducts confirmed skimmed_cash_pool_usd cleanly when zero payables/receivables/unposted buys exist.
    """
    mgr = AccountManager(db_path=tmp_path / "p12_p1_guards.db", enable_live_yahoo=False)
    monkeypatch.setattr(main_mod, "account_manager", mgr)
    monkeypatch.setattr(main_mod, "db", mgr.get_active_account().db)
    monkeypatch.setattr(main_mod, "engine", mgr.get_active_account().engine)
    monkeypatch.setattr(main_mod, "market_data", mgr.get_active_account().market_data)
    main_mod._cache_global_settings(mgr.config_db.get_settings())
    client = TestClient(main_mod.app)

    tw_ctx = mgr.get_account("shioaji_tw_live")
    tw_eng = tw_ctx.engine
    tw_eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]
    tw_eng.broker.list_positions = lambda: []  # type: ignore[method-assign]

    # Seed confirmed pools: 50,000 TWD local cash (after a 50,000 BUY from an initial 100,000)
    p0 = tw_ctx.db.get_pools()
    p0.broker_cash_usd = 50_000.0
    p0.emergency_cash_usd = 0.0
    p0.sgov_parked_usd = 0.0
    p0.skimmed_cash_pool_usd = 0.0
    tw_ctx.db.save_pools(p0, confirm_balance=True)

    # Record a local BUY fill 5 calendar days ago (past nominal T+2, inside +10d holiday posting margin)
    five_days_ago = (datetime.now(timezone.utc) - timedelta(days=5)).isoformat()
    tw_ctx.db.record_order_fill(
        order_id="ord-tw-buy-holiday-1",
        broker_order_id="SJ-TW-HOL-1",
        symbol="2330",
        action="BUY",
        delta_qty=50,
        cum_filled_qty=50,
        fill_price=1000.0,
        notional_usd=50_000.0,
        fee_usd=0.0,
        created_at=five_days_ago,
    )

    # Case A: Payable (30k external trade) + separate unposted local buy -> strictly refused!
    bal_box: dict[str, Any] = {
        "bal": BrokerAccountBalance(
            currency="TWD",
            available_cash_usd=100_000.0,
            total_cash_usd=100_000.0,
            pending_settlement_usd=-30_000.0,
            pending_payable_usd=30_000.0,
            pending_receivable_usd=0.0,
            settlement_verified=True,
            message="OK",
        )
    }
    tw_eng.broker.get_account_balance = lambda: bal_box["bal"]  # type: ignore[method-assign]
    r_pay = client.post("/api/pools/sync-broker-balance", headers={"X-Account-Id": "shioaji_tw_live"})
    assert r_pay.status_code == 400
    assert "未交割款" in r_pay.json()["detail"]
    assert tw_ctx.db.get_pools().broker_cash_usd == 50_000.0

    # Case B: Pending receivable (+20k unsettled sale) -> strictly refused (never erases sale proceeds)!
    bal_box["bal"] = BrokerAccountBalance(
        currency="TWD",
        available_cash_usd=100_000.0,
        total_cash_usd=100_000.0,
        pending_settlement_usd=20_000.0,
        pending_payable_usd=0.0,
        pending_receivable_usd=20_000.0,
        settlement_verified=True,
        message="OK",
    )
    r_recv = client.post("/api/pools/sync-broker-balance", headers={"X-Account-Id": "shioaji_tw_live"})
    assert r_recv.status_code == 400
    assert "未交割款" in r_recv.json()["detail"]
    assert tw_ctx.db.get_pools().broker_cash_usd == 50_000.0

    # Case C: Holiday-delayed debit — settlements() shows 0, bank STILL shows 100k, buy fill was 5 days ago
    # -> UPWARD sync (50k -> 100k) MUST be refused!
    bal_box["bal"] = BrokerAccountBalance(
        currency="TWD",
        available_cash_usd=100_000.0,
        total_cash_usd=100_000.0,
        pending_settlement_usd=0.0,
        pending_payable_usd=0.0,
        pending_receivable_usd=0.0,
        settlement_verified=True,
        message="OK",
    )
    r_hol = client.post("/api/pools/sync-broker-balance", headers={"X-Account-Id": "shioaji_tw_live"})
    assert r_hol.status_code == 400
    assert "交割寬限期" in r_hol.json()["detail"]
    assert tw_ctx.db.get_pools().broker_cash_usd == 50_000.0

    # Case D: DOWNWARD sync (e.g., user withdrew 20k -> bank shows 30k < local 50k) IS allowed even within margin!
    bal_box["bal"] = BrokerAccountBalance(
        currency="TWD",
        available_cash_usd=30_000.0,
        total_cash_usd=30_000.0,
        pending_settlement_usd=0.0,
        pending_payable_usd=0.0,
        pending_receivable_usd=0.0,
        settlement_verified=True,
        message="OK",
    )
    r_down = client.post("/api/pools/sync-broker-balance", headers={"X-Account-Id": "shioaji_tw_live"})
    assert r_down.status_code == 200
    assert tw_ctx.db.get_pools().broker_cash_usd == 30_000.0

    # Case E: Clean account with confirmed skimmed_cash_pool_usd=5,000 deducts skimmed pool cleanly (100k - 5k = 95k)
    us_ctx = mgr.get_account("shioaji_live")
    us_eng = us_ctx.engine
    us_eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]
    us_eng.broker.list_positions = lambda: []  # type: ignore[method-assign]
    p_us = us_ctx.db.get_pools()
    p_us.broker_cash_usd = 0.0
    p_us.emergency_cash_usd = 0.0
    p_us.sgov_parked_usd = 0.0
    p_us.skimmed_cash_pool_usd = 500.0
    us_ctx.db.save_pools(p_us, confirm_balance=True)
    us_eng.broker.get_account_balance = lambda: BrokerAccountBalance(  # type: ignore[method-assign]
        currency="USD",
        available_cash_usd=1_407.74,
        total_cash_usd=1_407.74,
        pending_settlement_usd=0.0,
        pending_payable_usd=0.0,
        pending_receivable_usd=0.0,
        settlement_verified=True,
        message="OK",
    )
    r_skim = client.post("/api/pools/sync-broker-balance", headers={"X-Account-Id": "shioaji_live"})
    assert r_skim.status_code == 200
    assert r_skim.json()["new_broker_cash_usd"] == pytest.approx(907.74, abs=0.01)
    assert us_ctx.db.get_pools().broker_cash_usd == pytest.approx(907.74, abs=0.01)
    assert r_skim.json()["reconciliation"]["cash"]["status"] == "matched"


def test_manual_sync_does_not_confirm_legacy_emergency_placeholder_and_rejected_sync_keeps_cache_clean(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """Phase 12 Round 1 P2-3 & P3-8 regression:
    - Manual sync on a legacy unconfirmed `$23,127` account updates `broker_cash_usd` to `907.74`
      WITHOUT confirming `balance_confirmed=True` (legacy `$23,127` emergency cash remains unconfirmed!).
    - A rejected sync (open order present) MUST NOT overwrite `_live_balance_cache`.
    """
    mgr = AccountManager(db_path=tmp_path / "p12_legacy_cache.db", enable_live_yahoo=False)
    monkeypatch.setattr(main_mod, "account_manager", mgr)
    monkeypatch.setattr(main_mod, "db", mgr.get_active_account().db)
    monkeypatch.setattr(main_mod, "engine", mgr.get_active_account().engine)
    monkeypatch.setattr(main_mod, "market_data", mgr.get_active_account().market_data)
    main_mod._cache_global_settings(mgr.config_db.get_settings())
    client = TestClient(main_mod.app)

    us_ctx = mgr.get_account("shioaji_live")
    p_leg = us_ctx.db.get_pools()
    p_leg.broker_cash_usd = 0.0
    p_leg.emergency_cash_usd = 23_127.0
    p_leg.sgov_parked_usd = 0.0
    us_ctx.db.save_pools(p_leg, confirm_balance=False)
    assert us_ctx.db.get_pools().balance_confirmed is False

    us_eng = us_ctx.engine
    us_eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]
    us_eng.broker.list_positions = lambda: []  # type: ignore[method-assign]
    us_eng.broker.get_account_balance = lambda: BrokerAccountBalance(  # type: ignore[method-assign]
        currency="USD",
        available_cash_usd=907.74,
        total_cash_usd=907.74,
        pending_settlement_usd=0.0,
        pending_payable_usd=0.0,
        pending_receivable_usd=0.0,
        settlement_verified=True,
        message="OK",
    )

    r_leg = client.post("/api/pools/sync-broker-balance", headers={"X-Account-Id": "shioaji_live"})
    assert r_leg.status_code == 200
    body = r_leg.json()
    assert body["new_broker_cash_usd"] == pytest.approx(907.74, abs=0.01)
    assert "其餘預備金" in body["message"]
    saved_leg = us_ctx.db.get_pools()
    assert saved_leg.broker_cash_usd == pytest.approx(907.74, abs=0.01)
    assert saved_leg.emergency_cash_usd == pytest.approx(23_127.0, abs=0.01)
    assert saved_leg.balance_confirmed is False

    # Now place an open order and verify a rejected sync does NOT pollute `_live_balance_cache`!
    us_eng._invalidate_live_balance_cache(clear_post_snap=True)
    assert us_eng._live_balance_cache is None
    us_eng.db.save_order(
        OrderRecord(
            id="ord-open-cache-1",
            broker_order_id="SJ-CACHE-1",
            broker_type="shioaji_live",
            bot_id="manual-spot",
            bot_name="手動現股",
            leg_type="spot",
            leg_index=0,
            symbol="SMH",
            action="BUY",
            order_type="LMT",
            tif="DAY",
            quantity=1,
            limit_price=200.0,
            notional_usd=200.0,
            fee_usd=0.0,
            status="submitted",
            created_at="2026-12-04T14:00:00+00:00",
        )
    )
    us_eng.broker.get_account_balance = lambda: BrokerAccountBalance(  # type: ignore[method-assign]
        currency="USD",
        available_cash_usd=99_999.0,
        total_cash_usd=99_999.0,
        settlement_verified=True,
    )
    r_rej = client.post("/api/pools/sync-broker-balance", headers={"X-Account-Id": "shioaji_live"})
    assert r_rej.status_code == 400
    assert us_eng._live_balance_cache is None


def test_positive_balance_with_errmsg_rejected_and_corrupt_bot_row_blocks_auto_init(
    tmp_path: Path,
) -> None:
    """Phase 12 Round 1 P3-10 & P3-11 regression:
    - Non-empty `errmsg` MUST return None even when TW or US balance is positive!
    - A corrupt bot row in a zero-cash unconfirmed live account MUST NOT crash `reconcile_positions()`
      and MUST prevent brand-new auto-init!
    - `reload_broker()` MUST NOT synchronously run `reconcile_positions()`.
    """
    md = MarketDataProvider(enable_live_yahoo=False)

    # P3-11 TW: positive acc_balance with non-empty errmsg -> fails closed (None)
    tw_broker = ShioajiTWBroker(AppSettings(broker_type="shioaji_tw_live", shioaji_simulation=False), md)
    tw_broker._connected = True
    tw_broker._tw_account = SimpleNamespace(account_id="0700017", account_type="S", signed=True)
    tw_broker._api = SimpleNamespace(
        account_balance=lambda acct: _MockTWBalance(acc_balance=100000, errmsg="系統部分異常"),
        settlements=lambda acct: [],
    )
    assert tw_broker.get_account_balance() is None

    # P3-11 US: positive balance with non-empty errmsg -> fails closed (None)
    us_broker = ShioajiUSBroker(AppSettings(broker_type="shioaji_live", shioaji_simulation=False), md)
    us_broker._connected = True
    us_broker._us_account = SimpleNamespace(account_id="H001", account_type="H", signed=True)
    us_broker._api = SimpleNamespace(
        account_balance=lambda acct, currency=None: SimpleNamespace(
            account_type="H",
            currency="USD",
            balance=Decimal("907.74"),
            buying_power=Decimal("907.74"),
            errmsg="查詢權限錯誤",
        ),
        settlements=lambda acct: [],
    )
    assert us_broker.get_account_balance() is None

    # P3-10: Corrupt bot row in brand-new zero-cash live account -> reconcile succeeds, auto_synced=False!
    mgr = AccountManager(db_path=tmp_path / "p12_corrupt_bot.db", enable_live_yahoo=False)
    tw_ctx = mgr.get_account("shioaji_tw_live")
    with tw_ctx.db._tx() as conn:
        conn.execute(
            "INSERT INTO bots (id, symbol, status, data, created_at, updated_at) VALUES (?, ?, ?, ?, ?, ?)",
            ("corrupt-1", "2330", "active", "{not-valid-json", "2026-12-04T00:00:00Z", "2026-12-04T00:00:00Z"),
        )
    tw_eng = tw_ctx.engine
    tw_eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]
    tw_eng.broker.list_positions = lambda: []  # type: ignore[method-assign]
    tw_eng.broker.get_account_balance = lambda: BrokerAccountBalance(  # type: ignore[method-assign]
        currency="TWD",
        available_cash_usd=100_000.0,
        total_cash_usd=100_000.0,
        pending_settlement_usd=0.0,
        pending_payable_usd=0.0,
        pending_receivable_usd=0.0,
        settlement_verified=True,
        message="OK",
    )
    rec = tw_eng.reconcile_positions()
    assert rec["cash"]["auto_synced"] is False
    assert tw_ctx.db.get_pools().broker_cash_usd == 0.0
    assert tw_ctx.db.get_pools().balance_confirmed is False

    # P3-9: Real auto_connect=True reload_broker() MUST NOT call reconcile_positions() synchronously!
    called_rec = {"n": 0}
    orig_rec = tw_eng.reconcile_positions

    def _spy_rec() -> dict[str, Any]:
        called_rec["n"] += 1
        return orig_rec()

    class _MockConnectedBroker:
        def set_order_callback(self, cb: Any) -> None:
            pass

        def set_sync_trigger(self, cb: Any) -> None:
            pass

        def connect(self) -> BrokerConnectionStatus:
            return BrokerConnectionStatus(
                broker_type="shioaji_tw_live",
                connected=True,
                account_id="07***17",
                mode_label="永豐台股實盤",
                market="TW",
                currency="TWD",
                message="connected",
            )

        def get_status(self) -> BrokerConnectionStatus:
            return self.connect()

        def disconnect(self) -> None:
            pass

        def is_healthy(self) -> bool:
            return True

    tw_eng.reconcile_positions = _spy_rec  # type: ignore[method-assign]
    tw_eng._build_broker = lambda _s: _MockConnectedBroker()  # type: ignore[method-assign]
    st_reload = tw_eng.reload_broker(auto_connect=True)
    assert st_reload["connected"] is True
    assert called_rec["n"] == 0


def test_r2_downward_sync_refuses_same_day_buys_sells_and_bal_cache_gen_race(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """Phase 12 Round 2 P1-1 regression:
    1) Downward sync with same-day unposted BUY (local 50k, bank 45k, 50k unposted buy):
       MUST refuse sync AND keep anti-default BUY gate blocked for NT$20,000!
    2) Downward sync with same-day unposted SELL (local 120k, bank 100k, 20k unposted sell):
       MUST refuse sync AND leave local cash intact at 120k!
    3) Balance-cache generation change between fetch and lock:
       MUST refuse pool write (400) AND leave local pools unchanged!
    """
    mgr = AccountManager(db_path=tmp_path / "p12_r2_p1.db", enable_live_yahoo=False)
    monkeypatch.setattr(main_mod, "account_manager", mgr)
    monkeypatch.setattr(main_mod, "db", mgr.get_active_account().db)
    monkeypatch.setattr(main_mod, "engine", mgr.get_active_account().engine)
    monkeypatch.setattr(main_mod, "market_data", mgr.get_active_account().market_data)
    main_mod._cache_global_settings(mgr.config_db.get_settings())
    client = TestClient(main_mod.app)

    # 1) Same-day unposted BUY: local 50k, bank 45k, unposted 50k BUY fill -> downward sync refused & gate stays blocked!
    tw_ctx = mgr.get_account("shioaji_tw_live")
    tw_eng = tw_ctx.engine
    tw_eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]
    tw_eng.broker.list_positions = lambda: []  # type: ignore[method-assign]

    p_buy = tw_ctx.db.get_pools()
    p_buy.broker_cash_usd = 50_000.0
    p_buy.emergency_cash_usd = 0.0
    p_buy.sgov_parked_usd = 0.0
    p_buy.skimmed_cash_pool_usd = 0.0
    tw_ctx.db.save_pools(p_buy, confirm_balance=True)

    now_iso = datetime.now(timezone.utc).isoformat()
    tw_ctx.db.record_order_fill(
        order_id="ord-tw-sameday-buy-1",
        broker_order_id="SJ-SD-BUY-1",
        symbol="2330",
        action="BUY",
        delta_qty=50,
        cum_filled_qty=50,
        fill_price=1000.0,
        notional_usd=50_000.0,
        fee_usd=0.0,
        created_at=now_iso,
    )

    tw_eng.broker.get_account_balance = lambda: BrokerAccountBalance(  # type: ignore[method-assign]
        currency="TWD",
        available_cash_usd=45_000.0,
        total_cash_usd=45_000.0,
        pending_settlement_usd=0.0,
        pending_payable_usd=0.0,
        pending_receivable_usd=0.0,
        settlement_verified=True,
        message="OK",
    )

    gate_before = tw_eng._evaluate_buy_cash_gate(required_net_usd=20_000.0, symbol="2330", notify_on_block=False)
    assert gate_before["allowed"] is False

    r_sd_buy = client.post("/api/pools/sync-broker-balance", headers={"X-Account-Id": "shioaji_tw_live"})
    assert r_sd_buy.status_code == 400
    assert "未完成" in r_sd_buy.json()["detail"]
    assert tw_ctx.db.get_pools().broker_cash_usd == 50_000.0

    gate_after = tw_eng._evaluate_buy_cash_gate(required_net_usd=20_000.0, symbol="2330", notify_on_block=False)
    assert gate_after["allowed"] is False

    # 2) Same-day unposted SELL: local 120k, bank 100k, unposted 20k SELL fill -> downward sync refused!
    us_ctx = mgr.get_account("shioaji_live")
    us_eng = us_ctx.engine
    us_eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]
    us_eng.broker.list_positions = lambda: []  # type: ignore[method-assign]

    p_sell = us_ctx.db.get_pools()
    p_sell.broker_cash_usd = 120_000.0
    p_sell.emergency_cash_usd = 0.0
    p_sell.sgov_parked_usd = 0.0
    p_sell.skimmed_cash_pool_usd = 0.0
    us_ctx.db.save_pools(p_sell, confirm_balance=True)

    us_ctx.db.record_order_fill(
        order_id="ord-us-sameday-sell-1",
        broker_order_id="SJ-SD-SELL-1",
        symbol="SMH",
        action="SELL",
        delta_qty=100,
        cum_filled_qty=100,
        fill_price=200.0,
        notional_usd=20_000.0,
        fee_usd=0.0,
        created_at=now_iso,
    )
    us_eng.broker.get_account_balance = lambda: BrokerAccountBalance(  # type: ignore[method-assign]
        currency="USD",
        available_cash_usd=100_000.0,
        total_cash_usd=100_000.0,
        pending_settlement_usd=0.0,
        pending_payable_usd=0.0,
        pending_receivable_usd=0.0,
        settlement_verified=True,
        message="OK",
    )
    r_sd_sell = client.post("/api/pools/sync-broker-balance", headers={"X-Account-Id": "shioaji_live"})
    assert r_sd_sell.status_code == 400
    assert "未完成" in r_sd_sell.json()["detail"]
    assert us_ctx.db.get_pools().broker_cash_usd == 120_000.0

    # 3) Concurrent `_bal_cache_gen` bump between balance fetch and acquiring `_mutation_lock` -> refused!
    mgr2 = AccountManager(db_path=tmp_path / "p12_r2_gen.db", enable_live_yahoo=False)
    monkeypatch.setattr(main_mod, "account_manager", mgr2)
    monkeypatch.setattr(main_mod, "db", mgr2.get_active_account().db)
    monkeypatch.setattr(main_mod, "engine", mgr2.get_active_account().engine)
    monkeypatch.setattr(main_mod, "market_data", mgr2.get_active_account().market_data)
    main_mod._cache_global_settings(mgr2.config_db.get_settings())
    client2 = TestClient(main_mod.app)

    tw2_ctx = mgr2.get_account("shioaji_tw_live")
    tw2_eng = tw2_ctx.engine
    tw2_eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]
    tw2_eng.broker.list_positions = lambda: []  # type: ignore[method-assign]

    def _racy_fetch() -> BrokerAccountBalance:
        # Simulate a concurrent order fill invalidating balance cache mid-fetch
        tw2_eng._invalidate_live_balance_cache()
        return BrokerAccountBalance(
            currency="TWD",
            available_cash_usd=100_000.0,
            total_cash_usd=100_000.0,
            pending_settlement_usd=0.0,
            pending_payable_usd=0.0,
            pending_receivable_usd=0.0,
            settlement_verified=True,
            message="OK",
        )

    tw2_eng.broker.get_account_balance = _racy_fetch  # type: ignore[method-assign]
    r_race = client2.post("/api/pools/sync-broker-balance", headers={"X-Account-Id": "shioaji_tw_live"})
    assert r_race.status_code == 400
    assert "已變動" in r_race.json()["detail"]
    assert tw2_ctx.db.get_pools().broker_cash_usd == 0.0
    assert tw2_ctx.db.get_pools().balance_confirmed is False


def test_r2_settings_save_schedules_post_connect_sync_and_preserves_events(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """Phase 12 Round 2 P3-5 & P3-6 regression:
    Saving new broker credentials via `PUT /api/settings` that reconnects a live broker MUST invoke
    the shared `_schedule_post_connect_sync()` helper (same as `/api/broker/reconnect`).
    """
    mgr = AccountManager(db_path=tmp_path / "p12_r2_settings_sync.db", enable_live_yahoo=False)
    monkeypatch.setattr(main_mod, "account_manager", mgr)
    monkeypatch.setattr(main_mod, "db", mgr.get_active_account().db)
    monkeypatch.setattr(main_mod, "engine", mgr.get_active_account().engine)
    monkeypatch.setattr(main_mod, "market_data", mgr.get_active_account().market_data)
    main_mod._cache_global_settings(mgr.config_db.get_settings())

    tw_eng = mgr.get_account("shioaji_tw_live").engine

    class _MockConnectedBroker:
        def set_order_callback(self, cb: Any) -> None:
            pass

        def set_sync_trigger(self, cb: Any) -> None:
            pass

        def connect(self) -> BrokerConnectionStatus:
            return BrokerConnectionStatus(
                broker_type="shioaji_tw_live",
                connected=True,
                account_id="07***17",
                mode_label="永豐台股實盤",
                market="TW",
                currency="TWD",
                message="connected",
            )

        def get_status(self) -> BrokerConnectionStatus:
            return self.connect()

        def disconnect(self) -> None:
            pass

        def is_healthy(self) -> bool:
            return True

    tw_eng._build_broker = lambda _s: _MockConnectedBroker()  # type: ignore[method-assign]

    scheduled: list[str] = []
    monkeypatch.setattr(
        main_mod,
        "_schedule_post_connect_sync",
        lambda aid, eng: scheduled.append(str(aid)),
    )

    client = TestClient(main_mod.app)
    r_put = client.put(
        "/api/settings",
        headers={"X-Account-Id": "shioaji_tw_live"},
        json={"shioaji_api_key": "NEW-LIVE-KEY-999"},
    )
    assert r_put.status_code == 200
    assert r_put.json()["broker"]["connected"] is True
    assert r_put.json()["broker_changed"] is True
    assert scheduled == ["shioaji_tw_live"]

    # Also verify `_schedule_post_connect_sync` executes `sync_broker_orders(periodic=False)` BEFORE
    # `reconcile_positions()` AND still delivers synced fill events even if `reconcile_positions()` raises!
    import asyncio

    monkeypatch.undo()
    monkeypatch.setattr(main_mod, "account_manager", mgr)
    monkeypatch.setattr(main_mod, "db", mgr.get_active_account().db)
    monkeypatch.setattr(main_mod, "engine", mgr.get_active_account().engine)
    monkeypatch.setattr(main_mod, "market_data", mgr.get_active_account().market_data)

    call_order: list[str] = []
    sent_tg: list[list[dict[str, Any]]] = []

    def _mock_sync_orders(periodic: bool = False) -> list[dict[str, Any]]:
        call_order.append(f"sync_orders:{periodic}")
        return [{"event": "order_filled", "symbol": "2330", "qty": 100}]

    def _mock_reconcile_boom() -> dict[str, Any]:
        call_order.append("reconcile_positions")
        raise RuntimeError("transient reconcile failure")

    tw_eng.sync_broker_orders = _mock_sync_orders  # type: ignore[method-assign]
    tw_eng.reconcile_positions = _mock_reconcile_boom  # type: ignore[method-assign]
    monkeypatch.setattr(
        main_mod,
        "enqueue_telegram_events",
        lambda evs, **kwargs: sent_tg.append(list(evs)),
    )

    async def _run_bg() -> None:
        main_mod._schedule_post_connect_sync("shioaji_tw_live", tw_eng)
        if main_mod._post_connect_tasks:
            await asyncio.gather(*list(main_mod._post_connect_tasks))

    asyncio.run(_run_bg())
    assert call_order == ["sync_orders:False", "reconcile_positions"]
    assert len(sent_tg) == 1
    assert sent_tg[0][0]["event"] == "order_filled"


def test_offhours_live_tw_bot_creation_and_spot_reservation_accept_real_closing_quote_with_strict_guards(
    tmp_path: Path,
) -> None:
    """Off-hours real closing quote regression (TW 2330 after 13:30 close / US overnight):
    1) On `shioaji_tw_live` during closed hours (`is_rth=False`), Shioaji TW returns the genuine closing
       snapshot (`source='shioaji_tw'`, `price=2260.0`, `high_52w=2590.0`, `high_52w_is_live=True`, `is_stale=True`
       because >15 min past 13:30 close). `create_bot` MUST succeed and with `immediate_first_tranche=True`
       MUST queue T1 into `QueuedCompensationOrder` (NEVER calling `broker.place_order` off-hours!).
    2) During off-hours, `create_bot` MUST STILL reject: halted stocks, static `snapshot` placeholders,
       and `high_52w_is_live=False` when `reference_high` is omitted.
    3) During RTH (`is_rth=True`), `create_bot` and direct `place_spot_order` MUST STILL reject `is_stale=True`!
    4) During off-hours (`is_rth=False`), `place_spot_order` MUST accept a real closing quote to queue a
       next-open reservation AND STILL enforce the 25% fat-finger collar against that closing price, AND
       remain TOCTOU-safe if `get_market_session()` flips from `closed` to `rth` mid-call!
    5) Background `_handle_buy_trigger` (default `allow_offhours_queue=False`) MUST STILL refuse stale
       off-hours quotes so background ticks never fire spurious overnight reservations!
    """
    mgr = AccountManager(db_path=tmp_path / "p12_offhours_quotes.db", enable_live_yahoo=False)
    tw_ctx = mgr.get_account("shioaji_tw_live")
    tw_eng = tw_ctx.engine

    # Seed confirmed 100,000 TWD cash & healthy live broker
    p0 = tw_ctx.db.get_pools()
    p0.broker_cash_usd = 100_000.0
    p0.emergency_cash_usd = 0.0
    p0.sgov_parked_usd = 0.0
    tw_ctx.db.save_pools(p0, confirm_balance=True)

    tw_eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]
    tw_eng.broker.list_positions = lambda: []  # type: ignore[method-assign]
    tw_eng.broker.get_account_balance = lambda: BrokerAccountBalance(  # type: ignore[method-assign]
        currency="TWD",
        available_cash_usd=100_000.0,
        total_cash_usd=100_000.0,
        pending_settlement_usd=0.0,
        pending_payable_usd=0.0,
        pending_receivable_usd=0.0,
        settlement_verified=True,
        message="OK",
    )
    placed_broker_orders: list[Any] = []
    tw_eng.broker.place_order = lambda req: placed_broker_orders.append(req)  # type: ignore[method-assign]

    closed_session = MarketSessionInfo(
        session="closed",
        label_zh="台股休市",
        is_rth=False,
        is_open_buffer=False,
        can_execute_rth_now=False,
        is_preopen_digest_window=False,
        is_dst=False,
        rth_hours_tw="09:00–13:30",
        et_time_str="2026-12-05 03:37 TPE",
        tw_time_str="2026-12-05 03:37",
        next_rth_exec_tw="次交易日 09:02",
        next_rth_exec_iso="2026-12-07T01:02:00+00:00",
        seconds_until_rth_exec=163500,
        open_buffer_minutes=2,
        et_date_str="2026-12-05",
        effective_et_date_str="2026-12-04",
        market="TW",
    )
    rth_session = MarketSessionInfo(
        session="rth",
        label_zh="台股正規盤",
        is_rth=True,
        is_open_buffer=False,
        can_execute_rth_now=True,
        is_preopen_digest_window=False,
        is_dst=False,
        rth_hours_tw="09:00–13:30",
        et_time_str="2026-12-07 10:00 TPE",
        tw_time_str="2026-12-07 10:00",
        next_rth_exec_tw="",
        next_rth_exec_iso="",
        seconds_until_rth_exec=0,
        open_buffer_minutes=2,
        et_date_str="2026-12-07",
        effective_et_date_str="2026-12-07",
        market="TW",
    )

    real_closed_quote = Quote(
        symbol="2330",
        price=2260.0,
        prev_close=2310.0,
        change_pct=-2.16,
        high_52w=2590.0,
        low_52w=1415.0,
        drawdown_pct=-12.74,
        timestamp="2026-12-04T05:30:00+00:00",
        source="shioaji_tw",
        is_override=False,
        is_stale=True,
        high_52w_is_live=True,
        rth_session_ready=True,
        is_halted=False,
    )

    quote_box: dict[str, Quote] = {"q": real_closed_quote}
    session_box: dict[str, MarketSessionInfo] = {"s": closed_session}
    tw_eng.broker.get_quote = lambda sym: quote_box["q"]  # type: ignore[method-assign]
    tw_eng.get_market_session = lambda: session_box["s"]  # type: ignore[method-assign]

    # 1) Off-hours `create_bot` with genuine Shioaji closing quote (`is_stale=True`) succeeds & queues immediate T1!
    bot = tw_eng.create_bot(
        CreateBotRequest(
            symbol="2330",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=100_000.0,
            tranche_weights=[25.0, 31.0, 44.0],
            buy_drops_pct=[0.0, 8.0, 16.0],
            tp1_pct=15.0,
            tp2_pct=30.0,
            trailing_stop_pct=9.0,
            skim_ratio_pct=70.0,
            immediate_first_tranche=True,
        ),
        idempotency_key="p12-offhours-bot-2330",
    )
    assert bot.symbol == "2330"
    assert bot.reference_high == 2590.0
    assert placed_broker_orders == []  # NEVER sent directly to broker off-hours!
    # Wave 2 (A1/A5): no compensation row — the immediate tranche itself keeps the intent (daily +2% cap) and
    # TW rests it as a real ROD from the next 08:30
    assert tw_ctx.db.list_compensation_orders() == []
    t1 = tw_ctx.db.get_bot(bot.id).tranches[0]
    assert t1.immediate_cap_pct == 2.0 and t1.immediate_anchor_price is not None and t1.status == "waiting"

    # 5) Background `_handle_buy_trigger` MUST NOT queue T2 off-hours either
    bg_ev = tw_eng._handle_buy_trigger(bot, bot.tranches[1], real_closed_quote, reason="bg test")
    assert bg_ev is None
    assert tw_ctx.db.list_compensation_orders() == []

    # 2) Off-hours fail-closed guards: halted, static snapshot, and non-live 52W MUST STILL be rejected!
    quote_box["q"] = real_closed_quote.model_copy(update={"is_halted": True})
    with pytest.raises(ValueError, match="暫停交易"):
        tw_eng.create_bot(
            CreateBotRequest(symbol="2330", budget_usd=50_000.0, reference_high=2590.0, immediate_first_tranche=False),
            idempotency_key="p12-offhours-halted",
        )

    quote_box["q"] = real_closed_quote.model_copy(update={"source": "snapshot", "high_52w_is_live": True})
    with pytest.raises(ValueError, match="靜態備援價"):
        tw_eng.create_bot(
            CreateBotRequest(symbol="2330", budget_usd=50_000.0, immediate_first_tranche=False),
            idempotency_key="p12-offhours-snapshot",
        )

    quote_box["q"] = real_closed_quote.model_copy(update={"high_52w_is_live": False})
    with pytest.raises(ValueError, match="52 週高點"):
        tw_eng.create_bot(
            CreateBotRequest(symbol="2330", budget_usd=50_000.0, immediate_first_tranche=False),
            idempotency_key="p12-offhours-no52w",
        )

    # 3) During RTH (`is_rth=True`), `is_stale=True` MUST STILL be rejected by create_bot & place_spot_order!
    quote_box["q"] = real_closed_quote
    session_box["s"] = rth_session
    with pytest.raises(ValueError, match="靜態備援價"):
        tw_eng.create_bot(
            CreateBotRequest(symbol="2330", budget_usd=50_000.0, immediate_first_tranche=False),
            idempotency_key="p12-rth-stale-bot",
        )
    with pytest.raises(ValueError, match="報價"):
        tw_eng.place_spot_order(
            SpotOrderRequest(symbol="2330", action="BUY", quantity=10, order_type="LMT", limit_price=2260.0, tif="ROD"),
            idempotency_key="p12-rth-stale-spot",
        )

    # 4) During off-hours (`is_rth=False`), `place_spot_order` queues valid LMT, enforces 25% fat-finger collar,
    #    and stays TOCTOU-safe if session flips to RTH mid-call!
    session_box["s"] = closed_session
    # 4a) Fat-finger typo (226 vs 2260 close = -90%) MUST STILL be blocked off-hours!
    with pytest.raises(ValueError, match="防胖手指"):
        tw_eng.place_spot_order(
            SpotOrderRequest(symbol="2330", action="BUY", quantity=10, order_type="LMT", limit_price=226.0, tif="ROD"),
            idempotency_key="p12-offhours-spot-fatfinger",
        )

    # 4b) TOCTOU test: 1st call returns closed, 2nd call would return rth -> MUST STILL queue (zero live order!)
    seq_calls = {"n": 0}

    def _flipping_session() -> MarketSessionInfo:
        seq_calls["n"] += 1
        return closed_session if seq_calls["n"] == 1 else rth_session

    tw_eng.get_market_session = _flipping_session  # type: ignore[method-assign]
    spot_res = tw_eng.place_spot_order(
        SpotOrderRequest(symbol="2330", action="BUY", quantity=10, order_type="LMT", limit_price=2260.0, tif="ROD"),
        idempotency_key="p12-offhours-spot-valid",
    )
    assert spot_res["queued"] is True
    assert placed_broker_orders == []  # STILL zero live orders even with flipping clock!


def test_offhours_r2_market_close_mid_submit_refused_and_tw_mkt_buy_gap_chase_enforced(
    tmp_path: Path,
) -> None:
    """Off-hours hotfix Round 2 regression (Opus 5.5 P2 #1 & P2 #2):
    1) Market closes between quote fetch and broker submission on BOTH US live (`shioaji_live`)
       and TW live (`shioaji_tw_live`): MUST refuse (`送單前市場已收盤`) with ZERO orders sent!
    2) Off-hours TW `MKT` BUY (1,000 shares @ close 100.0, limit-up reserve 110.0):
       - `original_trigger_price` MUST be `100.0` (actual closing reference, NOT 110.0 limit-up!)
       - When RTH opens at `108.0` (+8% > +2% limit): MUST be `cancelled_gap_chase` (ZERO bought!).
       - When RTH opens at `101.0` (+1% <= +2% limit): MUST buy `1,000` shares within `budget_cap_usd`!
    """
    mgr = AccountManager(db_path=tmp_path / "p12_offhours_r2.db", enable_live_yahoo=False)

    # --- Part 1: Market closes mid-call on BOTH US live and TW live -> refused, nothing sent ---
    for acct_id, mkt, ccy, sym, px, qty, tif in (
        ("shioaji_live", "US", "USD", "SMH", 200.0, 5, "DAY"),
        ("shioaji_tw_live", "TW", "TWD", "2330", 1000.0, 10, "ROD"),
    ):
        ctx = mgr.get_account(acct_id)
        eng = ctx.engine
        p = ctx.db.get_pools()
        p.broker_cash_usd = 500_000.0
        p.emergency_cash_usd = 0.0
        p.sgov_parked_usd = 0.0
        ctx.db.save_pools(p, confirm_balance=True)

        eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]
        eng.broker.list_positions = lambda: []  # type: ignore[method-assign]
        eng.broker.get_account_balance = lambda _ccy=ccy: BrokerAccountBalance(  # type: ignore[method-assign]
            currency=_ccy,
            available_cash_usd=500_000.0,
            total_cash_usd=500_000.0,
            pending_settlement_usd=0.0,
            pending_payable_usd=0.0,
            pending_receivable_usd=0.0,
            settlement_verified=True,
            message="OK",
        )
        sent: list[Any] = []
        eng.broker.place_order = lambda req, _s=sent: _s.append(req)  # type: ignore[method-assign]

        rth_s = MarketSessionInfo(
            session="rth",
            label_zh="正規盤",
            is_rth=True,
            is_open_buffer=False,
            can_execute_rth_now=True,
            is_preopen_digest_window=False,
            is_dst=False,
            rth_hours_tw="09:00–13:30" if mkt == "TW" else "22:30–05:00",
            et_time_str="15:59:59",
            tw_time_str="13:29:59",
            next_rth_exec_tw="",
            next_rth_exec_iso="",
            seconds_until_rth_exec=0,
            open_buffer_minutes=2,
            et_date_str="2026-12-04",
            effective_et_date_str="2026-12-04",
            market=mkt,  # type: ignore[arg-type]
        )
        after_s = MarketSessionInfo(
            session="after_hours",
            label_zh="盤後休市",
            is_rth=False,
            is_open_buffer=False,
            can_execute_rth_now=False,
            is_preopen_digest_window=False,
            is_dst=False,
            rth_hours_tw=rth_s.rth_hours_tw,
            et_time_str="16:00:01",
            tw_time_str="13:30:01",
            next_rth_exec_tw="次交易日開盤",
            next_rth_exec_iso="2026-12-07T01:02:00+00:00",
            seconds_until_rth_exec=86400,
            open_buffer_minutes=2,
            et_date_str="2026-12-04",
            effective_et_date_str="2026-12-04",
            market=mkt,  # type: ignore[arg-type]
        )
        fresh_q = Quote(
            symbol=sym,
            price=px,
            prev_close=px,
            change_pct=0.0,
            high_52w=px * 1.1,
            low_52w=px * 0.9,
            drawdown_pct=-9.0,
            timestamp=datetime.now(timezone.utc).isoformat(),
            source="shioaji_tw" if mkt == "TW" else "shioaji_us",
            is_override=False,
            is_stale=False,
            high_52w_is_live=True,
            rth_session_ready=True,
            is_halted=False,
        )
        eng.broker.get_quote = lambda _sym, _q=fresh_q: _q  # type: ignore[method-assign]

        # 1st get_market_session() sees RTH; subsequent call just before broker submission sees after_hours!
        calls = {"n": 0}

        def _closing_mid_submit(_c: dict[str, int] = calls, _r: MarketSessionInfo = rth_s, _a: MarketSessionInfo = after_s) -> MarketSessionInfo:
            _c["n"] += 1
            return _r if _c["n"] == 1 else _a

        eng.get_market_session = _closing_mid_submit  # type: ignore[method-assign]
        with pytest.raises(ValueError, match="送單前市場已收盤"):
            eng.place_spot_order(
                SpotOrderRequest(symbol=sym, action="BUY", quantity=qty, order_type="LMT", limit_price=px, tif=tif),  # type: ignore[arg-type]
                idempotency_key=f"p12-close-mid-{acct_id}",
            )
        assert sent == []
        assert ctx.db.list_compensation_orders() == []

    # --- Part 2: Off-hours TW MKT BUY (+8% open -> cancelled; +1% open -> bought within budget_cap_usd) ---
    mgr_tw = AccountManager(db_path=tmp_path / "p12_tw_mkt_gap.db", enable_live_yahoo=False)
    tw_ctx = mgr_tw.get_account("shioaji_tw_live")
    tw_eng = tw_ctx.engine
    p_tw = tw_ctx.db.get_pools()
    p_tw.broker_cash_usd = 500_000.0
    p_tw.emergency_cash_usd = 0.0
    p_tw.sgov_parked_usd = 0.0
    tw_ctx.db.save_pools(p_tw, confirm_balance=True)

    tw_eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]
    tw_eng.broker.list_positions = lambda: []  # type: ignore[method-assign]
    tw_eng.broker.get_account_balance = lambda: BrokerAccountBalance(  # type: ignore[method-assign]
        currency="TWD",
        available_cash_usd=500_000.0,
        total_cash_usd=500_000.0,
        pending_settlement_usd=0.0,
        pending_payable_usd=0.0,
        pending_receivable_usd=0.0,
        settlement_verified=True,
        message="OK",
    )
    tw_sent: list[Any] = []

    def _mock_tw_place(req: Any) -> BrokerOrderResult:
        tw_sent.append(req)
        notional = round(float(req.limit_price) * int(req.quantity), 2)
        return BrokerOrderResult(
            broker_order_id=f"SJ-TW-MKT-{len(tw_sent)}",
            status="filled",
            fill_price=float(req.limit_price),
            notional_usd=notional,
            fee_usd=round(notional * 0.000285, 2),
            message="filled",
        )

    tw_eng.broker.place_order = _mock_tw_place  # type: ignore[method-assign]

    tw_closed = MarketSessionInfo(
        session="closed",
        label_zh="台股休市",
        is_rth=False,
        is_open_buffer=False,
        can_execute_rth_now=False,
        is_preopen_digest_window=False,
        is_dst=False,
        rth_hours_tw="09:00–13:30",
        et_time_str="2026-12-05 03:37 TPE",
        tw_time_str="2026-12-05 03:37",
        next_rth_exec_tw="次交易日 09:02",
        next_rth_exec_iso="2026-12-07T01:02:00+00:00",
        seconds_until_rth_exec=163500,
        open_buffer_minutes=2,
        et_date_str="2026-12-05",
        effective_et_date_str="2026-12-04",
        market="TW",
    )
    tw_rth_open = MarketSessionInfo(
        session="rth",
        label_zh="台股正規盤",
        is_rth=True,
        is_open_buffer=False,
        can_execute_rth_now=True,
        is_preopen_digest_window=False,
        is_dst=False,
        rth_hours_tw="09:00–13:30",
        et_time_str="2026-12-07 09:05 TPE",
        tw_time_str="2026-12-07 09:05",
        next_rth_exec_tw="",
        next_rth_exec_iso="",
        seconds_until_rth_exec=0,
        open_buffer_minutes=2,
        et_date_str="2026-12-07",
        effective_et_date_str="2026-12-07",
        market="TW",
    )
    tw_close_q = Quote(
        symbol="2317",
        price=100.0,
        prev_close=100.0,
        change_pct=0.0,
        high_52w=120.0,
        low_52w=80.0,
        drawdown_pct=-16.67,
        timestamp="2026-12-04T05:30:00+00:00",
        source="shioaji_tw",
        is_override=False,
        is_stale=True,
        high_52w_is_live=True,
        rth_session_ready=True,
        is_halted=False,
    )
    q_tw_box: dict[str, Quote] = {"q": tw_close_q}
    s_tw_box: dict[str, MarketSessionInfo] = {"s": tw_closed}
    tw_eng.broker.get_quote = lambda _sym: q_tw_box["q"]  # type: ignore[method-assign]
    tw_eng.get_market_session = lambda: s_tw_box["s"]  # type: ignore[method-assign]

    # Case 2a: Queue TW MKT BUY (1,000 shares @ close 100.0) -> opens at 108.0 (+8% gap) ->
    # Off-hours manual MKT (`cap_mode='best_open'`) aims directly at the real opening best price (`108.5` ROD)
    # instead of stranding unfilled below market at `102.0`, while staying strictly within free cash & limit-up!
    q_res_gap = tw_eng.place_spot_order(
        SpotOrderRequest(symbol="2317", action="BUY", quantity=1000, order_type="MKT", tif="IOC"),
        idempotency_key="p12-tw-mkt-gap-cancel",
    )
    assert q_res_gap["queued"] is True
    assert q_res_gap["compensation"]["original_trigger_price"] == 100.0
    assert q_res_gap["compensation"]["cap_mode"] == "best_open"
    # Wave 1 P0-7: no hardcoded "close x 1.10" band; the queued MKT BUY reserves its conservative bound
    # (close x (1 + 2% max chase) x (1 + 0.3% slippage), tick-rounded) -> 1,000 x NT$102.50 + fee
    assert q_res_gap["compensation"]["budget_cap_usd"] >= 102_500.0

    s_tw_box["s"] = tw_rth_open
    q_tw_box["q"] = tw_close_q.model_copy(
        update={"price": 108.0, "is_stale": False, "timestamp": datetime.now(timezone.utc).isoformat()}
    )
    tw_eng.process_compensation_queue()
    comp_gap = tw_ctx.db.get_compensation_order(q_res_gap["compensation"]["id"])
    assert comp_gap is not None
    assert comp_gap.status == "executed"
    assert len(tw_sent) == 1 and tw_sent[0].limit_price == 108.5 and tw_sent[0].tif == "ROD"
    assert "開盤市價最佳承接" in comp_gap.resolution_note

    # Case 2b: Queue TW MKT BUY (1,000 shares @ close 100.0) -> opens at 101.0 (+1% <= +2%) -> BOUGHT within budget_cap_usd!
    s_tw_box["s"] = tw_closed
    q_tw_box["q"] = tw_close_q
    q_res_ok = tw_eng.place_spot_order(
        SpotOrderRequest(symbol="2317", action="BUY", quantity=1000, order_type="MKT", tif="IOC"),
        idempotency_key="p12-tw-mkt-gap-ok",
    )
    assert q_res_ok["queued"] is True
    budget_cap = float(q_res_ok["compensation"]["budget_cap_usd"])
    assert q_res_ok["compensation"]["original_trigger_price"] == 100.0

    s_tw_box["s"] = tw_rth_open
    q_tw_box["q"] = tw_close_q.model_copy(
        update={"price": 101.0, "is_stale": False, "timestamp": datetime.now(timezone.utc).isoformat()}
    )
    tw_eng.process_compensation_queue()
    comp_ok = tw_ctx.db.get_compensation_order(q_res_ok["compensation"]["id"])
    assert comp_ok is not None
    assert comp_ok.status == "executed"
    assert len(tw_sent) == 2
    assert tw_sent[-1].quantity == 1000
    assert tw_sent[-1].limit_price <= 101.5
    assert tw_sent[-1].quantity * tw_sent[-1].limit_price <= budget_cap
