"""`global_live_summary.live_accounts`: one row per LIVE account behind the expandable global net worth."""

from __future__ import annotations

import time
from pathlib import Path
from typing import Any, Iterator

import pytest
from fastapi.testclient import TestClient

import backend.main as main_mod
from backend.database import ACCOUNT_IDS, LIVE_ACCOUNT_IDS, utc_now_iso
from backend.engine.account_manager import AccountManager
from backend.models import ManualPosition, PoolAllocation

FX = 32.0
LIVE_ORDER = ["shioaji_live", "shioaji_tw_live"]
NON_LIVE = ("paper", "paper_tw", "shioaji_sim", "shioaji_tw_sim", "ibkr")
MONEY = ("net_worth", "holdings_value", "broker_cash", "emergency_cash", "skimmed_cash_pool", "sgov_parked")
COUNTS = ("positions_count", "active_bots_count", "open_orders_count")
TABS = ("paper", "paper_tw", "ibkr", "shioaji_live", "shioaji_tw_live")


def _pools(broker: float, emergency: float = 0.0, skimmed: float = 0.0, sgov: float = 0.0) -> PoolAllocation:
    return PoolAllocation(
        broker_cash_usd=broker,
        emergency_cash_usd=emergency,
        skimmed_cash_pool_usd=skimmed,
        sgov_parked_usd=sgov,
        balance_confirmed=True,
    )


@pytest.fixture
def mgr(tmp_path: Path) -> AccountManager:
    """US live $15,000 and TW live NT$1,120,000 (= $35,000 at 32.0); every other account holds huge fake money."""
    am = AccountManager(db_path=tmp_path / "grid.db", enable_live_yahoo=False)
    for md in (am.live_market_data, am.live_market_data_tw, am.paper_market_data, am.paper_market_data_tw):
        md._fx_cache = (time.time(), FX)
    for aid in NON_LIVE:
        am.get_account(aid).db.save_pools(_pools(9_999_999.0))

    us, tw = am.get_account("shioaji_live").db, am.get_account("shioaji_tw_live").db
    us.save_pools(_pools(10_000.0, emergency=2_000.0, skimmed=300.0, sgov=1_500.0))
    us.save_manual_position(ManualPosition(symbol="NVDA", shares=10, avg_cost=120.0, total_cost_basis=1_200.0))
    tw.save_pools(_pools(640_000.0, emergency=320_000.0, skimmed=32_000.0, sgov=64_000.0))
    tw.save_manual_position(ManualPosition(symbol="2330", shares=64, avg_cost=1_000.0, total_cost_basis=64_000.0))
    return am


@pytest.fixture
def client(mgr: AccountManager) -> Iterator[TestClient]:
    orig = (main_mod.account_manager, main_mod.db, main_mod.market_data, main_mod.engine)
    main_mod.account_manager = mgr
    main_mod._sync_active_globals()
    try:
        yield TestClient(main_mod.app)
    finally:
        main_mod.account_manager, main_mod.db, main_mod.market_data, main_mod.engine = orig


def _corrupt_bot(am: AccountManager, aid: str) -> None:
    with am.get_account(aid).db._tx() as conn:
        conn.execute(
            "INSERT INTO bots(id, symbol, status, data, created_at, updated_at) VALUES ('bad', 'X', 'monitoring', '{broken', ?, ?)",
            (utc_now_iso(), utc_now_iso()),
        )


def _summary(am: AccountManager) -> dict[str, Any]:
    return am.build_global_live_summary_from_accounts(am.list_accounts_summary(), usd_twd_rate=FX)


def _all_summaries(client: TestClient) -> dict[str, dict[str, Any]]:
    out = {"accounts": client.get("/api/accounts")}
    out |= {tab: client.get("/api/dashboard", headers={"X-Account-Id": tab}) for tab in TABS}
    assert {k: r.status_code for k, r in out.items()} == dict.fromkeys(out, 200)
    return {k: r.json()["global_live_summary"] for k, r in out.items()}


def test_only_live_accounts_are_listed(mgr: AccountManager) -> None:
    s = _summary(mgr)
    assert [r["account_id"] for r in s["live_accounts"]] == LIVE_ORDER == s["included_account_ids"]
    assert set(LIVE_ORDER) == LIVE_ACCOUNT_IDS == set(ACCOUNT_IDS) - set(NON_LIVE)
    assert s["total_net_worth_usd"] == 50_000.0


def test_native_amounts_conversion_and_share(mgr: AccountManager) -> None:
    s = _summary(mgr)
    us, tw = s["live_accounts"]

    assert (us["label"], us["market"], us["currency"]) == ("永豐美股實盤", "US", "USD")
    assert [us[f"{f}_native"] for f in MONEY] == [15_000.0, 1_200.0, 10_000.0, 2_000.0, 300.0, 1_500.0]
    assert [us[f"{f}_usd"] for f in MONEY] == [us[f"{f}_native"] for f in MONEY]
    assert (us["net_worth_twd"], us["share_pct"]) == (480_000.0, 30.0)

    assert (tw["label"], tw["market"], tw["currency"]) == ("永豐台股實盤", "TW", "TWD")
    assert [tw[f"{f}_native"] for f in MONEY] == [1_120_000.0, 64_000.0, 640_000.0, 320_000.0, 32_000.0, 64_000.0]
    assert [tw[f"{f}_usd"] for f in MONEY] == [35_000.0, 2_000.0, 20_000.0, 10_000.0, 1_000.0, 2_000.0]
    assert (tw["net_worth_twd"], tw["share_pct"]) == (1_120_000.0, 70.0)

    for row in (us, tw):
        assert [row[c] for c in COUNTS] == [1, 0, 0]
        assert row["summary_error"] is None
        assert row["valuation_uses_cost_fallback"] is True  # no live quote was ever cached

    # The rows add up to the existing totals
    for field, total in (
        ("net_worth_usd", "total_net_worth_usd"),
        ("net_worth_twd", "total_net_worth_twd"),
        ("holdings_value_usd", "total_holdings_value_usd"),
        ("broker_cash_usd", "broker_cash_usd"),
        ("emergency_cash_usd", "emergency_cash_usd"),
        ("skimmed_cash_pool_usd", "skimmed_cash_pool_usd"),
        ("sgov_parked_usd", "sgov_parked_usd"),
    ):
        assert us[field] + tw[field] == s[total], field


def test_summary_fx_rate_wins_over_a_rows_own_conversion() -> None:
    """A dashboard row may have been converted at another account's rate; the summary must use one rate."""
    rows = [
        {"account_id": "shioaji_live", "is_live": True, "currency": "USD", "net_worth_usd": 2_000.0},
        {
            "account_id": "shioaji_tw_live", "is_live": True, "currency": "TWD",
            "net_worth_native": 32_000.0, "net_worth_usd": 1_066.67,
        },
    ]
    s = AccountManager.build_global_live_summary_from_accounts(rows, usd_twd_rate=FX)
    assert [r["net_worth_usd"] for r in s["live_accounts"]] == [2_000.0, 1_000.0]
    assert [r["net_worth_twd"] for r in s["live_accounts"]] == [64_000.0, 32_000.0]
    assert [r["share_pct"] for r in s["live_accounts"]] == [66.7, 33.3]


def test_no_share_without_a_positive_total(mgr: AccountManager) -> None:
    for aid in LIVE_ORDER:
        acct_db = mgr.get_account(aid).db
        acct_db.save_pools(_pools(0.0))
        for mp in acct_db.list_manual_positions():
            acct_db.delete_manual_position(mp.symbol)
    s = _summary(mgr)
    assert s["total_net_worth_usd"] == 0.0 and s["degraded"] is False
    assert [(r["net_worth_native"], r["share_pct"]) for r in s["live_accounts"]] == [(0.0, None)] * 2


def test_accounts_and_every_dashboard_tab_return_the_same_breakdown(
    mgr: AccountManager, client: TestClient
) -> None:
    """The live tab builds its own row from the dashboard snapshot; it must match the ledger summary."""
    live_db = mgr.get_account("shioaji_live").db
    live_db.save_settings(
        live_db.get_settings().model_copy(
            update={"kill_switch": True, "shioaji_api_key": "TEST_KEY", "shioaji_secret_key": "TEST_SECRET"}
        )
    )
    summaries = _all_summaries(client)
    expected = summaries["accounts"]["live_accounts"]
    assert [r["account_id"] for r in expected] == LIVE_ORDER
    assert [(r["kill_switch"], r["has_credentials"]) for r in expected] == [(True, True), (False, False)]
    assert [r["share_pct"] for r in expected] == [30.0, 70.0]
    for source, s in summaries.items():
        assert s["live_accounts"] == expected, source
        assert "TEST_KEY" not in str(s) and "TEST_SECRET" not in str(s)


def test_one_unreadable_live_account_is_named_and_the_other_stays_visible(
    mgr: AccountManager, client: TestClient
) -> None:
    _corrupt_bot(mgr, "shioaji_live")
    for source, s in _all_summaries(client).items():
        assert s["degraded"] is True and s["total_net_worth_usd"] is None, source
        us, tw = s["live_accounts"]
        assert us["account_id"] == "shioaji_live" and us["summary_error"], source
        # Never a fake zero for a ledger that was not read
        for key in [f"{f}_{c}" for f in MONEY for c in ("native", "usd")] + ["net_worth_twd", *COUNTS]:
            assert us[key] is None, (source, key)
        assert tw["account_id"] == "shioaji_tw_live" and tw["summary_error"] is None, source
        assert (tw["net_worth_native"], tw["net_worth_usd"]) == (1_120_000.0, 35_000.0), source
        assert [us["share_pct"], tw["share_pct"]] == [None, None], source


def test_partially_unreadable_holdings_flag_the_account_and_drop_shares(mgr: AccountManager) -> None:
    with mgr.get_account("shioaji_tw_live").db._tx() as conn:
        conn.execute(
            "INSERT INTO custom_etfs(id, ticker, data, created_at, updated_at) VALUES ('bad', 'BAD', '{broken', ?, ?)",
            (utc_now_iso(), utc_now_iso()),
        )
    s = _summary(mgr)
    assert s["degraded"] is True and s["total_net_worth_usd"] == 50_000.0
    assert [r["valuation_incomplete"] for r in s["live_accounts"]] == [False, True]
    assert [r["share_pct"] for r in s["live_accounts"]] == [None, None]


@pytest.mark.parametrize("tab, readable", [("paper", []), ("shioaji_tw_live", ["shioaji_tw_live"])])
def test_dashboard_lists_live_accounts_even_when_the_aggregation_fails(
    client: TestClient, monkeypatch: pytest.MonkeyPatch, tab: str, readable: list[str]
) -> None:
    async def _boom(**_kw: Any) -> dict[str, Any]:
        raise RuntimeError("executor down")

    monkeypatch.setattr(main_mod, "_get_global_live_summary_coalesced", _boom)
    s = client.get("/api/dashboard", headers={"X-Account-Id": tab}).json()["global_live_summary"]
    assert s["degraded"] is True and s["total_net_worth_usd"] is None
    assert [r["account_id"] for r in s["live_accounts"]] == LIVE_ORDER
    assert [r["account_id"] for r in s["live_accounts"] if r["summary_error"] is None] == readable
    for r in s["live_accounts"]:
        if r["summary_error"]:
            assert "executor down" in r["summary_error"] and r["net_worth_native"] is None
