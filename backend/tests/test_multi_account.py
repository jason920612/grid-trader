"""Comprehensive multi-account isolation test suite.

Covers:
1. Physical 4-file SQLite isolation (`paper`, `shioaji_sim`, `shioaji_live`, `ibkr`) + one-time legacy v1 -> v2 Paper migration
2. Per-account `kill_switch`, fees, risk parameters, and `account_label` isolation vs global preferences
3. Per-account scoped encrypted credentials isolation + scoped env overrides + zero plaintext leakage
4. Quote override physical isolation (`paper_market_data` vs override-blocked `live_market_data`)
5. Cross-tab `X-Account-Id` HTTP routing safety, invalid header rejection (400), switch live guard, and Paper reset guard (403)
6. Continuous background protection of active non-paper accounts when foreground switches to Paper (and Paper silence when foreground is Live)
7. Telegram account badge prefixing & cross-account emergency `POST /api/accounts/kill-all`
"""

from __future__ import annotations

import json
import sqlite3
from pathlib import Path

import pytest
from fastapi.testclient import TestClient

from backend.database import ACCOUNT_IDS, Database, utc_now_iso
from backend.engine.account_manager import AccountManager
from backend.models import (
    AppSettings,
    BotConfig,
    CreateBotRequest,
    ManualPosition,
    PoolAllocation,
    SpotOrderRequest,
)
from backend.notifier import format_event_telegram_html
from backend.tests.test_strategy_engine import MockLiveBroker


def _bind_main_account_manager(main_mod, am: AccountManager):
    orig = (
        main_mod.account_manager,
        main_mod.db,
        main_mod.market_data,
        main_mod.engine,
    )
    main_mod.account_manager = am
    main_mod._sync_active_globals()
    return orig


def _restore_main_account_manager(main_mod, orig):
    (
        main_mod.account_manager,
        main_mod.db,
        main_mod.market_data,
        main_mod.engine,
    ) = orig


# ---------------------------------------------------------------------------
# 1. Physical 4-DB isolation + one-time legacy v1 -> v2 Paper migration
# ---------------------------------------------------------------------------


def test_multi_account_four_physical_dbs_and_legacy_paper_migration(tmp_path: Path):
    db_path = tmp_path / "grid_trader.db"

    # Simulate a pre-v2 single grid_trader.db containing Paper bots, manual position, pools, and settings
    conn = sqlite3.connect(str(db_path))
    conn.executescript(
        """
        CREATE TABLE bots (id TEXT PRIMARY KEY, symbol TEXT NOT NULL, status TEXT NOT NULL, data TEXT NOT NULL, created_at TEXT NOT NULL, updated_at TEXT NOT NULL);
        CREATE TABLE pending_signals (id TEXT PRIMARY KEY, bot_id TEXT NOT NULL, status TEXT NOT NULL, data TEXT NOT NULL, created_at TEXT NOT NULL);
        CREATE TABLE orders (id TEXT PRIMARY KEY, broker_order_id TEXT, bot_id TEXT, comp_id TEXT, symbol TEXT NOT NULL, status TEXT NOT NULL, notional_usd REAL NOT NULL, data TEXT NOT NULL, created_at TEXT NOT NULL);
        CREATE TABLE order_fills (id TEXT PRIMARY KEY, order_id TEXT NOT NULL, broker_order_id TEXT NOT NULL, symbol TEXT NOT NULL, action TEXT NOT NULL, delta_qty INTEGER NOT NULL, cum_filled_qty INTEGER NOT NULL, fill_price REAL NOT NULL, notional_usd REAL NOT NULL, fee_usd REAL NOT NULL, created_at TEXT NOT NULL, UNIQUE(order_id, cum_filled_qty));
        CREATE TABLE cashflow_ledger (id TEXT PRIMARY KEY, bot_id TEXT NOT NULL, symbol TEXT NOT NULL, data TEXT NOT NULL, created_at TEXT NOT NULL);
        CREATE TABLE kv_store (key TEXT PRIMARY KEY, value TEXT NOT NULL, updated_at TEXT NOT NULL);
        CREATE TABLE manual_positions (symbol TEXT PRIMARY KEY, data TEXT NOT NULL, updated_at TEXT NOT NULL);
        CREATE TABLE manual_realized_pnl (id TEXT PRIMARY KEY, order_id TEXT NOT NULL, symbol TEXT NOT NULL, realized_pnl_usd REAL NOT NULL, data TEXT NOT NULL, created_at TEXT NOT NULL);
        CREATE TABLE compensation_queue (id TEXT PRIMARY KEY, symbol TEXT NOT NULL, status TEXT NOT NULL, data TEXT NOT NULL, created_at TEXT NOT NULL);
        """
    )
    now = utc_now_iso()
    legacy_bot = BotConfig(
        id="bot-legacy-paper-01",
        name="SMH Legacy Paper",
        symbol="SMH",
        strategy_type="wide_grid",
        execution_mode="semi_auto",
        anchor_mode="deep_dip",
        status="holding",
        budget_usd=10000.0,
        reference_high=250.0,
        total_shares=15,
        avg_cost=200.0,
        total_cost_basis=3000.0,
        created_at=now,
        updated_at=now,
    )
    conn.execute(
        "INSERT INTO bots VALUES (?, ?, ?, ?, ?, ?)",
        (legacy_bot.id, legacy_bot.symbol, legacy_bot.status, legacy_bot.model_dump_json(), now, now),
    )
    legacy_mp = ManualPosition(
        symbol="TSLA", shares=10, avg_cost=250.0, total_cost_basis=2500.0, updated_at=now
    )
    conn.execute(
        "INSERT INTO manual_positions VALUES (?, ?, ?)",
        ("TSLA", legacy_mp.model_dump_json(), now),
    )
    legacy_pools = PoolAllocation(broker_cash_usd=42000.0, skimmed_cash_pool_usd=888.0)
    conn.execute("INSERT INTO kv_store VALUES ('pools', ?, ?)", (legacy_pools.model_dump_json(), now))
    conn.execute("INSERT INTO kv_store VALUES ('demo_seeded_once', '1', ?)", (now,))
    legacy_settings = AppSettings(
        broker_type="paper",
        color_scheme="tw",
        fee_rate_pct=0.06,
        velocity_threshold_pct=3.5,
    )
    conn.execute("INSERT INTO kv_store VALUES ('settings', ?, ?)", (legacy_settings.model_dump_json(), now))
    conn.commit()
    conn.close()

    # Boot AccountManager -> triggers one-time v2 migration + initializes all 4 isolated DB files
    am = AccountManager(db_path=db_path, enable_live_yahoo=False)
    for acct_id in ACCOUNT_IDS:
        assert (tmp_path / f"grid_trader_{acct_id}.db").exists()

    paper = am.get_account("paper")
    sim = am.get_account("shioaji_sim")
    live = am.get_account("shioaji_live")
    ibkr = am.get_account("ibkr")

    # Legacy Paper data migrated cleanly into grid_trader_paper.db ONLY!
    assert [b.id for b in paper.db.list_bots()] == ["bot-legacy-paper-01"]
    assert paper.db.get_manual_position("TSLA").shares == 10
    assert paper.db.get_pools().broker_cash_usd == 42000.0
    assert paper.db.get_settings().fee_rate_pct == 0.06
    assert paper.db.get_settings().velocity_threshold_pct == 3.5

    # Non-paper accounts start with clean trading ledgers (0 bots; real-money accounts $0 & unconfirmed,
    # Shioaji simulation with its own default simulated cash, never the migrated Paper balance),
    # while P1-5 safely propagates pre-v2 risk/fee rules & global color_scheme on first v1->v2 upgrade!
    tw_live = am.get_account("shioaji_tw_live")
    for real_money in (live, tw_live, ibkr):
        rp = real_money.db.get_pools()
        assert (rp.broker_cash_usd, rp.emergency_cash_usd, rp.total_capital_usd) == (0.0, 0.0, 0.0)
        assert rp.balance_confirmed is False
    assert sim.db.get_pools().broker_cash_usd == PoolAllocation().broker_cash_usd
    assert sim.db.get_pools().skimmed_cash_pool_usd == 0.0
    for other in (sim, live, tw_live, ibkr):
        assert other.db.list_bots() == []
        assert other.db.list_manual_positions() == []
        assert other.db.get_settings().fee_rate_pct == 0.06
        assert other.db.get_settings().velocity_threshold_pct == 3.5
        assert other.db.get_settings().color_scheme == "tw"

    # After migration, changing Paper's fees MUST NOT affect Live!
    ps_mod = paper.db.get_settings()
    ps_mod.fee_rate_pct = 0.25
    paper.db.save_settings(ps_mod, fields_to_update={"fee_rate_pct"})
    assert paper.db.get_settings().fee_rate_pct == 0.25
    assert live.db.get_settings().fee_rate_pct == 0.06

    # Resetting Paper sandbox + rebooting AccountManager MUST NOT re-migrate old legacy rows!
    paper.engine.reset_paper_sandbox()
    assert paper.db.list_bots() == []
    am2 = AccountManager(db_path=db_path, enable_live_yahoo=False)
    assert am2.get_account("paper").db.list_bots() == []


# ---------------------------------------------------------------------------
# 2. Per-account settings / kill_switch isolation vs global settings
# ---------------------------------------------------------------------------


def test_multi_account_settings_and_kill_switch_isolation(tmp_path: Path):
    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    paper = am.get_account("paper")
    sim = am.get_account("shioaji_sim")
    live = am.get_account("shioaji_live")

    # Bound fixed_mode DB strictly forbids switching active_mode!
    with pytest.raises(RuntimeError, match="已綁定"):
        paper.db.set_active_mode("shioaji_live")
    with pytest.raises(ValueError, match="帳號切換"):
        paper.engine.apply_settings_atomic({"broker_type": "shioaji_live"}, confirm_live_switch=True)

    # Toggle kill_switch ONLY on Paper -> Live & Sim MUST stay kill_switch=False
    ps = paper.db.get_settings()
    ps.kill_switch = True
    ps.fee_rate_pct = 0.15
    ps.account_label = "紙上實驗室"
    paper.db.save_settings(ps)

    assert paper.db.get_settings().kill_switch is True
    assert paper.db.get_settings().fee_rate_pct == 0.15
    assert paper.db.get_settings().account_label == "紙上實驗室"

    assert live.db.get_settings().kill_switch is False
    assert live.db.get_settings().fee_rate_pct == 0.08
    assert live.db.get_settings().account_label == ""
    assert sim.db.get_settings().kill_switch is False

    # Saving settings on a background account MUST NOT overwrite active_account_id!
    assert am.get_active_account_id() == "paper"
    sim_s = sim.db.get_settings()
    sim_s.account_label = "永豐測試H帳"
    sim_s.fee_rate_pct = 0.05
    sim_s.color_scheme = "tw"
    sim_s.telegram_chat_id = "123456789"
    sim.db.save_settings(sim_s)

    assert am.config_db.get_active_account_id() == "paper"
    # Global settings propagate to ALL accounts; per-account settings remain strictly isolated!
    assert paper.db.get_settings().color_scheme == "tw"
    assert live.db.get_settings().color_scheme == "tw"
    assert live.db.get_settings().telegram_chat_id == "123456789"
    assert live.db.get_settings().fee_rate_pct == 0.08
    assert sim.db.get_settings().fee_rate_pct == 0.05
    assert paper.db.get_settings().fee_rate_pct == 0.15


# ---------------------------------------------------------------------------
# 3. Per-account scoped encrypted credentials + scoped env vars
# ---------------------------------------------------------------------------


def test_multi_account_scoped_encrypted_credentials_and_env_isolation(tmp_path: Path, monkeypatch):
    db_path = tmp_path / "grid_trader.db"
    am = AccountManager(db_path=db_path, enable_live_yahoo=False)
    paper = am.get_account("paper")
    sim = am.get_account("shioaji_sim")
    live = am.get_account("shioaji_live")
    ibkr = am.get_account("ibkr")

    s_sim = sim.db.get_settings()
    s_sim.shioaji_api_key = "SIM-ONLY-KEY-111"
    s_sim.shioaji_secret_key = "SIM-ONLY-SECRET-111"
    s_sim.telegram_bot_token = "GLOBAL-TG-TOKEN-777"
    sim.db.save_settings(s_sim)

    s_live = live.db.get_settings()
    s_live.shioaji_api_key = "LIVE-ONLY-KEY-999"
    s_live.shioaji_secret_key = "LIVE-ONLY-SECRET-999"
    s_live.shioaji_ca_password = "LIVE-CA-PASSWORD-999"
    s_live.shioaji_person_id = "A999888777"
    live.db.save_settings(s_live)

    # Re-open fresh AccountManager from disk -> verify 100% isolated credentials + shared global TG token
    am2 = AccountManager(db_path=db_path, enable_live_yahoo=False)
    assert am2.get_account("shioaji_sim").db.get_settings().shioaji_api_key == "SIM-ONLY-KEY-111"
    assert am2.get_account("shioaji_sim").db.get_settings().shioaji_ca_password == ""
    assert am2.get_account("shioaji_live").db.get_settings().shioaji_api_key == "LIVE-ONLY-KEY-999"
    assert am2.get_account("shioaji_live").db.get_settings().shioaji_ca_password == "LIVE-CA-PASSWORD-999"
    assert am2.get_account("paper").db.get_settings().shioaji_api_key == ""
    assert am2.get_account("ibkr").db.get_settings().shioaji_api_key == ""
    for aid in ACCOUNT_IDS:
        assert am2.get_account(aid).db.get_settings().telegram_bot_token == "GLOBAL-TG-TOKEN-777"

    # Zero plaintext secrets in ANY of the 5 SQLite files!
    all_db_files = [db_path] + [tmp_path / f"grid_trader_{aid}.db" for aid in ACCOUNT_IDS]
    for f in all_db_files:
        raw = f.read_bytes()
        for secret in (
            b"SIM-ONLY-KEY-111",
            b"LIVE-ONLY-KEY-999",
            b"LIVE-CA-PASSWORD-999",
            b"A999888777",
            b"GLOBAL-TG-TOKEN-777",
        ):
            assert secret not in raw, f"Secret leaked in {f.name}"

    # Scoped env vars override ONLY their target account and NEVER leak into other accounts!
    monkeypatch.setenv("GRIDTRADER_SHIOAJI_SIM_API_KEY", "ENV-SIM-OVERRIDE")
    monkeypatch.setenv("GRIDTRADER_SHIOAJI_LIVE_API_KEY", "ENV-LIVE-OVERRIDE")
    assert am2.get_account("shioaji_sim").db.get_settings().shioaji_api_key == "ENV-SIM-OVERRIDE"
    assert am2.get_account("shioaji_live").db.get_settings().shioaji_api_key == "ENV-LIVE-OVERRIDE"
    assert am2.get_account("ibkr").db.get_settings().shioaji_api_key == ""


# ---------------------------------------------------------------------------
# 4. Quote override physical isolation
# ---------------------------------------------------------------------------


def test_multi_account_quote_override_physical_isolation(tmp_path: Path):
    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    paper = am.get_account("paper")
    live = am.get_account("shioaji_live")
    sim = am.get_account("shioaji_sim")

    # Paper MarketDataProvider allows simulated override
    q_paper = paper.market_data.set_override("SMH", 10.0)
    assert q_paper.price == 10.0 and q_paper.is_override is True

    # Live & Sim MarketDataProvider MUST NOT see Paper's $10 override AND strictly forbid set_override()!
    assert live.market_data.get_quote("SMH").price != 10.0
    assert live.market_data.get_quote("SMH").is_override is False
    assert sim.market_data.get_quote("SMH").price != 10.0
    with pytest.raises(ValueError, match="禁止寫入模擬調價"):
        live.market_data.set_override("SMH", 10.0)


# ---------------------------------------------------------------------------
# 5. Cross-tab X-Account-Id HTTP routing & Switch Guard
# ---------------------------------------------------------------------------


def test_multi_account_api_cross_tab_header_isolation_and_guards(tmp_path: Path):
    import backend.main as main_mod

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    orig = _bind_main_account_manager(main_mod, am)
    try:
        client = TestClient(main_mod.app)

        # GET /api/accounts lists all 4 accounts with basename-only db_file (no full OS path!)
        r_accts = client.get("/api/accounts")
        assert r_accts.status_code == 200
        body = r_accts.json()
        assert body["active_account_id"] == "paper"
        assert [a["account_id"] for a in body["accounts"]] == list(ACCOUNT_IDS)
        for a in body["accounts"]:
            assert "/" not in a["db_file"] and "\\" not in a["db_file"]

        # Invalid X-Account-Id MUST be rejected with HTTP 400!
        r_bad = client.get("/api/dashboard", headers={"X-Account-Id": "evil_account"})
        assert r_bad.status_code == 400

        # Create a Paper bot first
        r_sim = client.post(
            "/api/market/simulate",
            json={"symbol": "SMH", "price": 100.0},
            headers={"X-Account-Id": "paper"},
        )
        assert r_sim.status_code == 200
        r_bot = client.post(
            "/api/bots",
            json={
                "symbol": "SMH",
                "strategy_type": "wide_grid",
                "execution_mode": "full_auto",
                "anchor_mode": "deep_dip",
                "budget_usd": 10000.0,
                "tranche_weights": [25, 31, 44],
                "buy_drops_pct": [0, 10, 20],
                "immediate_first_tranche": True,
            },
            headers={"X-Account-Id": "paper", "X-Idempotency-Key": "bot-paper-test-01"},
        )
        assert r_bot.status_code == 200

        # Switching to shioaji_live without confirm_live_switch -> HTTP 400!
        r_sw_fail = client.post(
            "/api/accounts/switch",
            json={"account_id": "shioaji_live", "confirm_live_switch": False},
        )
        assert r_sw_fail.status_code == 400

        # Switching with confirm_live_switch=True succeeds WITHOUT wiping Paper bot!
        r_sw_ok = client.post(
            "/api/accounts/switch",
            json={"account_id": "shioaji_live", "confirm_live_switch": True},
        )
        assert r_sw_ok.status_code == 200
        assert r_sw_ok.json()["active_account_id"] == "shioaji_live"

        # Default (no header) now views shioaji_live (0 bots, $0 cash)
        r_live_dash = client.get("/api/dashboard")
        assert r_live_dash.status_code == 200
        assert r_live_dash.json()["account"]["account_id"] == "shioaji_live"
        assert r_live_dash.json()["bots"] == []
        assert r_live_dash.json()["pools"]["broker_cash_usd"] == 0.0

        # Cross-tab safety: Tab 1 pinned to X-Account-Id: paper STILL sees Paper bot & can buy/kill-switch
        # ONLY in Paper without EVER touching shioaji_live!
        r_tab1_dash = client.get("/api/dashboard", headers={"X-Account-Id": "paper"})
        assert r_tab1_dash.status_code == 200
        assert r_tab1_dash.json()["account"]["account_id"] == "paper"
        assert len(r_tab1_dash.json()["bots"]) == 1

        r_tab1_ks = client.post(
            "/api/kill-switch",
            json={"enabled": True},
            headers={"X-Account-Id": "paper"},
        )
        assert r_tab1_ks.status_code == 200
        assert am.get_account("paper").db.get_settings().kill_switch is True
        assert am.get_account("shioaji_live").db.get_settings().kill_switch is False

        # Simulate price & Paper reset MUST return 403 on shioaji_live!
        assert (
            client.post(
                "/api/market/simulate",
                json={"symbol": "SMH", "price": 50.0},
                headers={"X-Account-Id": "shioaji_live"},
            ).status_code
            == 403
        )
        assert (
            client.post("/api/paper/reset", headers={"X-Account-Id": "shioaji_live"}).status_code
            == 403
        )
        # Paper reset WITH X-Account-Id: paper succeeds even when foreground is shioaji_live!
        assert client.post("/api/paper/reset", headers={"X-Account-Id": "paper"}).status_code == 200
        assert am.get_account("paper").db.list_bots() == []

        # Ledger CSV export includes account suffix
        r_csv = client.get("/api/ledger/export.csv", headers={"X-Account-Id": "shioaji_sim"})
        assert r_csv.status_code == 200
        assert "grid_cashflow_ledger_shioaji_sim.csv" in r_csv.headers.get("content-disposition", "")
    finally:
        _restore_main_account_manager(main_mod, orig)


# ---------------------------------------------------------------------------
# 6. Background protection while switched to Paper + Paper silence in Live
# ---------------------------------------------------------------------------


def test_multi_account_background_monitoring_and_kill_all(tmp_path: Path):
    import backend.main as main_mod

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live_ctx = am.get_account("shioaji_live")
    sim_ctx = am.get_account("shioaji_sim")

    # Wire MockLiveBroker onto shioaji_live with a fresh shioaji_us quote and create an active bot with open order
    from backend.models import Quote

    mock_live = MockLiveBroker(live_ctx.market_data)
    mock_live.get_quote = lambda sym: Quote(  # type: ignore[method-assign]
        symbol=sym,
        price=100.0,
        prev_close=100.0,
        change_pct=0.0,
        high_52w=120.0,
        low_52w=80.0,
        drawdown_pct=16.67,
        timestamp=utc_now_iso(),
        source="shioaji_us",
        is_override=False,
        is_stale=False,
    )
    live_ctx.engine.broker = mock_live
    live_ctx.engine._must_queue_for_rth = lambda _s=None: False  # type: ignore[method-assign]
    live_ctx.db.save_pools(PoolAllocation(broker_cash_usd=25000.0))
    live_ctx.engine.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=True,
        )
    )
    assert len(live_ctx.db.list_open_orders()) == 1

    # Foreground is Paper -> shioaji_live MUST remain monitored in background (while idle sim/ibkr are NOT)!
    assert am.get_active_account_id() == "paper"
    monitored = am.list_monitored_account_ids()
    assert "paper" in monitored
    assert "shioaji_live" in monitored
    assert "shioaji_sim" not in monitored
    assert "ibkr" not in monitored

    summaries = {s["account_id"]: s for s in am.list_accounts_summary()}
    assert summaries["shioaji_live"]["is_monitored_in_background"] is True
    assert summaries["paper"]["is_monitored_in_background"] is False

    # Switch foreground to shioaji_live -> Paper MUST NOT be monitored in background!
    am.switch_account("shioaji_live", confirm_live_switch=True)
    monitored_live = am.list_monitored_account_ids()
    assert "shioaji_live" in monitored_live
    assert "paper" not in monitored_live

    # Test POST /api/accounts/kill-all (include_paper=False): stops Live/Sim/IBKR & cancels Live open order,
    # leaving Paper kill_switch=False untouched!
    orig = _bind_main_account_manager(main_mod, am)
    try:
        client = TestClient(main_mod.app)
        r_ka = client.post("/api/accounts/kill-all", json={"include_paper": False})
        assert r_ka.status_code == 200
        data = r_ka.json()
        assert data["total_cancelled"] + data["total_cancel_pending"] >= 1
        assert live_ctx.db.get_settings().kill_switch is True
        assert sim_ctx.db.get_settings().kill_switch is True
        assert am.get_account("ibkr").db.get_settings().kill_switch is True
        assert am.get_account("paper").db.get_settings().kill_switch is False
    finally:
        _restore_main_account_manager(main_mod, orig)


# ---------------------------------------------------------------------------
# 7. Telegram account badge prefixing
# ---------------------------------------------------------------------------


def test_telegram_event_account_badge_prefixes():
    base_ev = {
        "event": "order_filled",
        "order": {
            "symbol": "SMH",
            "action": "BUY",
            "quantity": 10,
            "fill_price": 200.0,
            "notional_usd": 2000.0,
            "fee_usd": 1.6,
        },
    }
    html_live = format_event_telegram_html({**base_ev, "account_id": "shioaji_live"})
    html_live_custom = format_event_telegram_html(
        {**base_ev, "account_id": "shioaji_live", "account_label": "永豐主力H帳"}
    )
    html_paper = format_event_telegram_html({**base_ev, "account_id": "paper"})
    html_sim = format_event_telegram_html({**base_ev, "account_id": "shioaji_sim"})
    html_ibkr = format_event_telegram_html({**base_ev, "account_id": "ibkr"})

    assert html_live and html_live.startswith("<b>【🔴 永豐實盤】</b>\n")
    assert html_live_custom and html_live_custom.startswith("<b>【🔴 永豐主力H帳】</b>\n")
    assert html_paper and html_paper.startswith("<b>【紙上模擬】</b>\n")
    assert html_sim and html_sim.startswith("<b>【永豐模擬】</b>\n")
    assert html_ibkr and html_ibkr.startswith("<b>【🟣 IBKR】</b>\n")
    # P2-6: Even when account_label is explicitly populated by _tag_events, IBKR MUST keep the purple badge!
    html_ibkr_labeled = format_event_telegram_html(
        {**base_ev, "account_id": "ibkr", "account_label": "IBKR"}
    )
    assert html_ibkr_labeled and html_ibkr_labeled.startswith("<b>【🟣 IBKR】</b>\n")


# ---------------------------------------------------------------------------
# Opus 5.5 Round 1 Regression Tests (P0-2, P1-1..P1-7, P2-1..P2-8)
# ---------------------------------------------------------------------------


def test_opus_r1_p0_2_and_p1_6_per_account_monitor_fault_isolation_and_health(tmp_path: Path):
    import asyncio
    import backend.main as main_mod

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    sim = am.get_account("shioaji_sim")
    live = am.get_account("shioaji_live")
    orig = _bind_main_account_manager(main_mod, am)
    try:
        # Force sqlite3.OperationalError inside shioaji_sim.db.get_settings & has_active_trading_state
        sim.db.has_active_trading_state = lambda: (_ for _ in ()).throw(  # type: ignore[method-assign]
            sqlite3.OperationalError("database is locked")
        )
        sim.db.get_settings = lambda: (_ for _ in ()).throw(  # type: ignore[method-assign]
            sqlite3.OperationalError("database is locked")
        )
        # Running a monitor tick for shioaji_sim MUST NOT raise or crash!
        asyncio.run(main_mod._run_account_monitor_tick("shioaji_sim"))
        assert "shioaji_sim" in main_mod._monitor_heartbeats

        # Live's independent monitor tick runs cleanly and records fresh heartbeat!
        asyncio.run(main_mod._run_account_monitor_tick("shioaji_live"))
        assert "shioaji_live" in main_mod._monitor_heartbeats
        assert main_mod._monitor_last_errors.get("shioaji_live", "") == ""

        # Health endpoint exposes monitor heartbeat & per-account task status
        client = TestClient(main_mod.app)
        r_health = client.get("/api/health")
        assert r_health.status_code == 200
        hdata = r_health.json()
        assert "monitor_healthy" in hdata
        assert set(hdata["monitor_tasks"].keys()) == set(ACCOUNT_IDS)
    finally:
        _restore_main_account_manager(main_mod, orig)


def test_opus_r1_p1_1_kill_all_live_first_and_survives_blocked_or_crashing_sim(tmp_path: Path):
    import threading
    from backend.models import Quote

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    sim_ctx = am.get_account("shioaji_sim")
    live_ctx = am.get_account("shioaji_live")

    # Wire MockLiveBroker onto Live with an open order
    mock_live = MockLiveBroker(live_ctx.market_data)
    mock_live.get_quote = lambda sym: Quote(  # type: ignore[method-assign]
        symbol=sym,
        price=100.0,
        prev_close=100.0,
        change_pct=0.0,
        high_52w=120.0,
        low_52w=80.0,
        drawdown_pct=16.67,
        timestamp=utc_now_iso(),
        source="shioaji_us",
        is_override=False,
        is_stale=False,
    )
    live_ctx.engine.broker = mock_live
    live_ctx.engine._must_queue_for_rth = lambda _s=None: False  # type: ignore[method-assign]
    live_ctx.db.save_pools(PoolAllocation(broker_cash_usd=25000.0))
    live_ctx.engine.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=True,
        )
    )
    assert len(live_ctx.db.list_open_orders()) == 1

    # Case A: shioaji_sim's cancel raises -> Live MUST STILL be killed & cancelled!
    sim_ctx.engine.emergency_cancel_all_open_orders = lambda _r="": (_ for _ in ()).throw(  # type: ignore[method-assign]
        RuntimeError("sim broker exploded")
    )
    res_a = am.kill_all_accounts(include_paper=False, cancel_timeout_sec=2.0)
    assert live_ctx.db.get_settings().kill_switch is True
    assert sim_ctx.db.get_settings().kill_switch is True
    assert res_a["accounts"]["shioaji_live"]["cancelled"] + res_a["accounts"]["shioaji_live"]["cancel_pending"] >= 1
    assert "shioaji_sim" in res_a["errors"]

    # Case B: shioaji_sim's _engine_lock is held indefinitely -> Live STILL killed & kill_all returns promptly!
    live_ctx.db.set_kill_switch_only(False)
    sim_ctx.db.set_kill_switch_only(False)
    sim_ctx.engine.emergency_cancel_all_open_orders = (  # type: ignore[method-assign]
        lambda _r="": (sim_ctx.engine._engine_lock.acquire() and {"cancelled": 0, "cancel_pending": 0, "failed": 0})
    )
    lock_acquired = threading.Event()
    release_lock = threading.Event()

    def _hold_sim_lock():
        with sim_ctx.engine._engine_lock:
            lock_acquired.set()
            release_lock.wait(timeout=5.0)

    t = threading.Thread(target=_hold_sim_lock, daemon=True)
    t.start()
    lock_acquired.wait(timeout=2.0)
    try:
        res_b = am.kill_all_accounts(include_paper=False, cancel_timeout_sec=0.3)
        assert live_ctx.db.get_settings().kill_switch is True
        assert sim_ctx.db.get_settings().kill_switch is True
        assert "shioaji_sim" in res_b["errors"]
    finally:
        release_lock.set()
        t.join(timeout=2.0)


def test_opus_r1_p1_2_and_p2_1_unscoped_env_and_legacy_clear(tmp_path: Path, monkeypatch):
    db_path = tmp_path / "grid_trader.db"
    am = AccountManager(db_path=db_path, enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    sim = am.get_account("shioaji_sim")

    # P1-2: Unscoped GRIDTRADER_SHIOAJI_API_KEY MUST NOT override Live's stored key OR leak into Live!
    monkeypatch.setenv("GRIDTRADER_SHIOAJI_API_KEY", "ENVSIM-UNSCOPED")
    assert live.db.get_settings().shioaji_api_key == ""  # legacy owner is 'paper', NOT live!

    live.engine.apply_settings_atomic({"shioaji_api_key": "LIVE-STORED-KEY"})
    assert live.db.get_settings().shioaji_api_key == "LIVE-STORED-KEY"

    # P2-1: Clearing a legacy unscoped credential MUST write explicit empty scoped key and stay empty!
    monkeypatch.delenv("GRIDTRADER_SHIOAJI_API_KEY", raising=False)
    am.secrets_store.save_all({"shioaji_api_key": "LEGACY-STORED-KEY"}, scope="global")
    am.config_db.set_config_kv("legacy_secrets_owner_mode", "shioaji_sim")
    assert sim.db.get_settings().shioaji_api_key == "LEGACY-STORED-KEY"

    sim.engine.apply_settings_atomic({"shioaji_api_key": ""})
    assert sim.db.get_settings().shioaji_api_key == ""
    # Re-open from disk -> still empty, NOT resurrected from legacy!
    am2 = AccountManager(db_path=db_path, enable_live_yahoo=False)
    assert am2.get_account("shioaji_sim").db.get_settings().shioaji_api_key == ""


def test_opus_r1_p1_3_concurrent_settings_and_kill_switch_never_clobber_pin(tmp_path: Path):
    import backend.main as main_mod

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    paper = am.get_account("paper")
    live = am.get_account("shioaji_live")

    old_hash = main_mod._hash_pin("OldPin1234")
    new_hash = main_mod._hash_pin("NewPin9876")
    paper.engine.apply_settings_atomic({}, pin_hash_override=old_hash)
    assert live.db.get_settings().access_pin_hash == old_hash

    # Simulate Live holding stale settings before Paper rotates PIN -> then Live toggles kill_switch & updates fee
    stale_live_settings = live.db.get_settings()
    assert stale_live_settings.access_pin_hash == old_hash

    paper.engine.apply_settings_atomic({}, pin_hash_override=new_hash)
    assert paper.db.get_settings().access_pin_hash == new_hash

    live.db.set_kill_switch_only(True)
    live.engine.apply_settings_atomic({"fee_rate_pct": 0.12})
    # PIN hash MUST remain new_hash across ALL accounts!
    assert paper.db.get_settings().access_pin_hash == new_hash
    assert live.db.get_settings().access_pin_hash == new_hash
    assert live.db.get_settings().kill_switch is True
    assert live.db.get_settings().fee_rate_pct == 0.12


def test_opus_r1_p1_4_and_p1_7_mutation_header_required_and_settings_rejects_switch(tmp_path: Path):
    import backend.main as main_mod

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    orig = _bind_main_account_manager(main_mod, am)
    try:
        client = TestClient(main_mod.app)

        # P1-4: Mutating account-scoped requests WITHOUT X-Account-Id -> HTTP 428!
        assert client.post("/api/kill-switch", json={"enabled": True}).status_code == 428
        assert client.put("/api/settings", json={"fee_rate_pct": 0.1}).status_code == 428
        assert client.post("/api/paper/reset").status_code == 428
        # Whitespace-only X-Account-Id -> HTTP 400!
        assert client.post("/api/kill-switch", json={"enabled": True}, headers={"X-Account-Id": "   "}).status_code == 400
        assert client.get("/api/dashboard", headers={"X-Account-Id": "   "}).status_code == 400

        # P1-7: PUT /api/settings MUST reject changing broker_type (even with confirm_live_switch=True!)
        r_put_sw = client.put(
            "/api/settings",
            json={
                "broker_type": "shioaji_live",
                "confirm_live_switch": True,
                "fee_rate_pct": 1.5,
                "proximity_stage_pct": 5.0,
                "proximity_withdraw_pct": 1.0,
            },
            headers={"X-Account-Id": "paper"},
        )
        assert r_put_sw.status_code == 400
        assert am.get_active_account_id() == "paper"
        assert am.get_account("shioaji_live").db.get_settings().fee_rate_pct == 0.08

        # P1-7: Even if global active account is ALREADY Live, a tab pinned to `paper` calling
        # POST /api/accounts/switch -> shioaji_live WITHOUT confirm_live_switch=True MUST be rejected (400)!
        am.switch_account("shioaji_live", confirm_live_switch=True)
        r_tab_sw = client.post(
            "/api/accounts/switch",
            json={"account_id": "shioaji_live", "confirm_live_switch": False},
            headers={"X-Account-Id": "paper"},
        )
        assert r_tab_sw.status_code == 400
    finally:
        _restore_main_account_manager(main_mod, orig)


def test_opus_r1_p1_5_v1_upgrade_kill_switch_raw_broker_type_and_legacy_creds_flag(tmp_path: Path):
    # Case 1: v1 Paper with kill_switch=True, invalid extra field, and legacy unscoped Shioaji creds
    d1 = tmp_path / "case1"
    d1.mkdir()
    db_path1 = d1 / "grid_trader.db"
    conn = sqlite3.connect(str(db_path1))
    conn.execute("CREATE TABLE kv_store (key TEXT PRIMARY KEY, value TEXT NOT NULL, updated_at TEXT NOT NULL)")
    now = utc_now_iso()
    conn.execute(
        "INSERT INTO kv_store VALUES ('settings', ?, ?)",
        (
            json.dumps(
                {
                    "broker_type": "paper",
                    "kill_switch": True,
                    "velocity_threshold_pct": 4.5,
                    "fee_rate_pct": 999.0,  # out-of-range invalid field!
                }
            ),
            now,
        ),
    )
    conn.commit()
    conn.close()

    from backend.secrets_store import SecretsStore

    SecretsStore(d1).save_all({"shioaji_api_key": "OLD-V1-KEY"}, scope="global")
    am1 = AccountManager(db_path=db_path1, enable_live_yahoo=False)
    for aid in ACCOUNT_IDS:
        s = am1.get_account(aid).db.get_settings()
        assert s.kill_switch is True, f"kill_switch dropped on {aid}"
        assert s.velocity_threshold_pct == 4.5
    assert am1.config_db.get_config_kv("legacy_credentials_need_assignment") == "1"
    # Once user saves credentials on shioaji_live, reminder flag clears!
    am1.get_account("shioaji_live").engine.apply_settings_atomic({"shioaji_api_key": "NEW-LIVE-KEY"})
    assert am1.config_db.get_config_kv("legacy_credentials_need_assignment") == "0"

    # Case 2: v1 Live with one invalid field MUST preserve legacy_secrets_owner_mode == 'shioaji_live'
    d2 = tmp_path / "case2"
    d2.mkdir()
    db_path2 = d2 / "grid_trader.db"
    conn2 = sqlite3.connect(str(db_path2))
    conn2.execute("CREATE TABLE kv_store (key TEXT PRIMARY KEY, value TEXT NOT NULL, updated_at TEXT NOT NULL)")
    conn2.execute(
        "INSERT INTO kv_store VALUES ('settings', ?, ?)",
        (json.dumps({"broker_type": "shioaji_live", "fee_rate_pct": 999.0}), now),
    )
    conn2.commit()
    conn2.close()
    am2 = AccountManager(db_path=db_path2, enable_live_yahoo=False)
    assert am2.config_db.get_config_kv("legacy_secrets_owner_mode") == "shioaji_live"


def test_opus_r1_p2_2_p2_3_p2_4_lazy_recovery_notify_late_fill_and_fail_closed(tmp_path: Path):
    from backend.models import OrderRecord

    notified: list[dict] = []
    am = AccountManager(
        db_path=tmp_path / "grid_trader.db",
        on_notify_events=lambda evs: notified.extend(evs),
        enable_live_yahoo=False,
    )
    live = am.get_account("shioaji_live")

    # P2-3: Recently cancelled order with broker_order_id -> has_active_trading_state() MUST be True!
    live.db.save_order(
        OrderRecord(
            id="ord-recent-cancel",
            broker_order_id="SJ-CANCEL-1",
            broker_type="shioaji_live",
            symbol="SMH",
            action="BUY",
            order_type="LMT",
            tif="DAY",
            quantity=5,
            limit_price=100.0,
            notional_usd=500.0,
            fee_usd=0.4,
            status="cancelled",
            created_at=utc_now_iso(),
            updated_at=utc_now_iso(),
        )
    )
    assert live.db.has_active_trading_state() is True
    assert "shioaji_live" in am.list_monitored_account_ids()

    # P2-2: Failed lazy recovery MUST NOT mark recovered; subsequent successful recovery MUST push notifications!
    orig_recover = live.engine.recover_on_startup
    live.engine.recover_on_startup = lambda: (_ for _ in ()).throw(RuntimeError("transient error"))  # type: ignore[method-assign]
    am.switch_account("shioaji_live", confirm_live_switch=True)
    assert "shioaji_live" not in am._recovered_accounts

    am.switch_account("paper")
    live.engine.recover_on_startup = lambda: [  # type: ignore[method-assign]
        {
            "event": "order_filled",
            "order": {
                "symbol": "SMH",
                "action": "BUY",
                "quantity": 5,
                "fill_price": 100.0,
                "notional_usd": 500.0,
                "fee_usd": 0.4,
            },
        }
    ]
    res = am.switch_account("shioaji_live", confirm_live_switch=True)
    assert "shioaji_live" in am._recovered_accounts
    assert len(res["recovery_events"]) == 1
    assert any(ev.get("event") == "order_filled" and ev.get("account_id") == "shioaji_live" for ev in notified)
    live.engine.recover_on_startup = orig_recover  # type: ignore[method-assign]

    # P2-4: Corrupt bot row -> has_active_trading_state() MUST fail CLOSED (True)!
    sim = am.get_account("shioaji_sim")
    assert sim.db.has_active_trading_state() is False
    with sim.db._tx() as conn:
        conn.execute(
            "INSERT INTO bots(id, symbol, status, data, created_at, updated_at) VALUES ('corrupt-1', 'SMH', 'paused', '{bad json', ?, ?)",
            (utc_now_iso(), utc_now_iso()),
        )
    assert sim.db.has_active_trading_state() is True

    # P2-4: Exception inside has_active_trading_state -> is_account_monitored() MUST fail CLOSED (True)!
    ibkr = am.get_account("ibkr")
    ibkr.db.has_active_trading_state = lambda: (_ for _ in ()).throw(  # type: ignore[method-assign]
        sqlite3.OperationalError("locked")
    )
    assert am.is_account_monitored("ibkr") is True


# ---------------------------------------------------------------------------
# Opus 5.5 Round 2 Regression Tests (P0-1, P1-1, P1-2, P1-3, P2-1, P2-2, P2-5)
# ---------------------------------------------------------------------------


def test_opus_r2_p0_1_hung_sim_never_starves_live_or_http_kill_all(tmp_path: Path):
    import asyncio
    import threading
    from concurrent.futures import ThreadPoolExecutor
    import backend.main as main_mod
    from backend.models import OrderRecord

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    sim = am.get_account("shioaji_sim")
    live = am.get_account("shioaji_live")
    # Ensure both sim and live are actively monitored in background
    for aid, ctx in (("shioaji_sim", sim), ("shioaji_live", live)):
        ctx.db.save_order(
            OrderRecord(
                id=f"ord-{aid}-open",
                broker_order_id=f"BRK-{aid}-1",
                broker_type=aid,  # type: ignore[arg-type]
                symbol="SMH",
                action="BUY",
                order_type="LMT",
                tif="DAY",
                quantity=5,
                limit_price=100.0,
                notional_usd=500.0,
                fee_usd=0.4,
                status="submitted",
                created_at=utc_now_iso(),
                updated_at=utc_now_iso(),
            )
        )
        am._recovered_accounts.add(aid)  # type: ignore[arg-type]

    live_eval_calls = 0

    def _live_eval():
        nonlocal live_eval_calls
        live_eval_calls += 1
        return []

    live.engine.evaluate_all_bots = _live_eval  # type: ignore[method-assign]
    live.engine.process_compensation_queue = lambda _s=False: []  # type: ignore[method-assign]

    lock_held = threading.Event()
    release_lock = threading.Event()

    def _hold_sim_lock():
        with sim.engine._engine_lock:
            lock_held.set()
            release_lock.wait(timeout=10.0)

    holder = threading.Thread(target=_hold_sim_lock, daemon=True)
    holder.start()
    assert lock_held.wait(timeout=2.0)

    orig = _bind_main_account_manager(main_mod, am)
    orig_timeout = main_mod._MONITOR_STEP_TIMEOUT_SEC
    main_mod._MONITOR_STEP_TIMEOUT_SEC = 0.2
    main_mod._reset_monitor_executors()
    main_mod._monitor_heartbeats.clear()
    main_mod._monitor_last_success_ts.clear()
    main_mod._monitor_last_errors.clear()
    main_mod._monitor_status_code.clear()
    try:
        async def _scenario():
            # Restrict default loop executor to 4 workers (smaller than a 2-vCPU VPS's 6!)
            loop = asyncio.get_running_loop()
            tiny_default = ThreadPoolExecutor(max_workers=4, thread_name_prefix="tiny-default")
            loop.set_default_executor(tiny_default)
            try:
                # 3 hung sim ticks MUST NOT exhaust default pool or stack threads
                for _ in range(3):
                    await main_mod._run_account_monitor_tick("shioaji_sim")
                # Live's independent monitor tick MUST STILL evaluate cleanly!
                await main_mod._run_account_monitor_tick("shioaji_live")
                # Default executor MUST still be completely responsive
                pong = await asyncio.wait_for(asyncio.to_thread(lambda: "ok"), timeout=1.0)
                assert pong == "ok"
            finally:
                tiny_default.shutdown(wait=False)

        asyncio.run(_scenario())
        assert live_eval_calls == 1
        assert main_mod._monitor_status_code.get("shioaji_sim") == "timeout"
        assert main_mod._monitor_status_code.get("shioaji_live") == "ok"

        # HTTP /api/accounts/kill-all MUST NOT be blocked by hung sim!
        orig_sim_cancel = sim.engine.emergency_cancel_all_open_orders
        sim.engine.emergency_cancel_all_open_orders = (  # type: ignore[method-assign]
            lambda _r="": (sim.engine._engine_lock.acquire() and {"cancelled": 0, "cancel_pending": 0, "failed": 0})
        )
        orig_ka = am.kill_all_accounts
        am.kill_all_accounts = lambda include_paper=False: orig_ka(  # type: ignore[method-assign]
            include_paper=include_paper, cancel_timeout_sec=0.3
        )
        client = TestClient(main_mod.app)
        r_ka = client.post("/api/accounts/kill-all", json={"include_paper": False})
        assert r_ka.status_code == 200
        assert live.db.get_settings().kill_switch is True
        assert live.engine._emergency_kill_latch is True
        assert sim.engine._emergency_kill_latch is True

        # /api/health MUST report monitor_healthy=False due to shioaji_sim timeout, without raw exceptions!
        r_health = client.get("/api/health")
        assert r_health.status_code == 200
        hd = r_health.json()
        assert hd["monitor_healthy"] is False
        assert hd["status"] == "degraded"
        assert hd["monitor_tasks"]["shioaji_sim"]["status"] == "timeout"
        sim.engine.emergency_cancel_all_open_orders = orig_sim_cancel  # type: ignore[method-assign]
        am.kill_all_accounts = orig_ka  # type: ignore[method-assign]
    finally:
        release_lock.set()
        holder.join(timeout=3.0)
        main_mod._MONITOR_STEP_TIMEOUT_SEC = orig_timeout
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r2_p1_1_startup_recovery_isolated_nonblocking_and_retried_by_monitor(tmp_path: Path):
    import asyncio
    import backend.main as main_mod
    from backend.models import OrderRecord

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    sim = am.get_account("shioaji_sim")
    live = am.get_account("shioaji_live")
    for aid, ctx in (("shioaji_sim", sim), ("shioaji_live", live)):
        ctx.db.save_order(
            OrderRecord(
                id=f"ord-r11-{aid}",
                broker_order_id=f"BRK-R11-{aid}",
                broker_type=aid,  # type: ignore[arg-type]
                symbol="SMH",
                action="BUY",
                order_type="LMT",
                tif="DAY",
                quantity=3,
                limit_price=100.0,
                notional_usd=300.0,
                fee_usd=0.24,
                status="submitted",
                created_at=utc_now_iso(),
                updated_at=utc_now_iso(),
            )
        )

    # Part A: sim's has_active_trading_state raises during initialize_on_startup -> Live MUST STILL recover!
    orig_sim_has_state = sim.db.has_active_trading_state
    sim.db.has_active_trading_state = lambda: (_ for _ in ()).throw(  # type: ignore[method-assign]
        sqlite3.OperationalError("sim db locked")
    )
    live_recovered_count = 0

    def _live_recover():
        nonlocal live_recovered_count
        live_recovered_count += 1
        return []

    live.engine.recover_on_startup = _live_recover  # type: ignore[method-assign]
    am.initialize_on_startup()
    assert live_recovered_count == 1
    assert "shioaji_live" in am._recovered_accounts
    sim.db.has_active_trading_state = orig_sim_has_state  # type: ignore[method-assign]

    # Part B: Per-account monitor retries startup recovery automatically when first tick fails!
    am._recovered_accounts.clear()
    sim_attempts = 0
    sim_eval_calls = 0

    def _sim_recover_flaky():
        nonlocal sim_attempts
        sim_attempts += 1
        if sim_attempts == 1:
            raise RuntimeError("transient sim broker boot error")
        return []

    def _sim_eval():
        nonlocal sim_eval_calls
        sim_eval_calls += 1
        return []

    sim.engine.recover_on_startup = _sim_recover_flaky  # type: ignore[method-assign]
    sim.engine.evaluate_all_bots = _sim_eval  # type: ignore[method-assign]
    sim.engine.process_compensation_queue = lambda _s=False: []  # type: ignore[method-assign]
    live.engine.evaluate_all_bots = lambda: []  # type: ignore[method-assign]
    live.engine.process_compensation_queue = lambda _s=False: []  # type: ignore[method-assign]

    orig = _bind_main_account_manager(main_mod, am)
    main_mod._reset_monitor_executors()
    try:
        # Tick 1: sim recovery fails -> sim MUST NOT evaluate bots yet; Live recovers & evaluates cleanly!
        asyncio.run(main_mod._run_account_monitor_tick("shioaji_sim"))
        assert sim_attempts == 1
        assert "shioaji_sim" not in am._recovered_accounts
        assert sim_eval_calls == 0
        assert main_mod._monitor_status_code.get("shioaji_sim") == "error"

        asyncio.run(main_mod._run_account_monitor_tick("shioaji_live"))
        assert "shioaji_live" in am._recovered_accounts
        assert main_mod._monitor_status_code.get("shioaji_live") == "ok"

        # Tick 2: sim recovery retries automatically, succeeds, and evaluates bots!
        asyncio.run(main_mod._run_account_monitor_tick("shioaji_sim"))
        assert sim_attempts == 2
        assert "shioaji_sim" in am._recovered_accounts
        assert sim_eval_calls == 1
        assert main_mod._monitor_status_code.get("shioaji_sim") == "ok"
    finally:
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r2_p1_2_kill_all_in_memory_latch_retries_and_counts_persist_failure(tmp_path: Path):
    import backend.main as main_mod
    from backend.models import SpotOrderRequest

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    live.db.save_pools(PoolAllocation(broker_cash_usd=20000.0))

    persist_attempts = 0

    def _fail_persist(_enabled: bool):
        nonlocal persist_attempts
        persist_attempts += 1
        raise sqlite3.OperationalError("disk I/O error")

    live.db.set_kill_switch_only = _fail_persist  # type: ignore[method-assign]

    tg_messages: list[str] = []
    orig = _bind_main_account_manager(main_mod, am)
    orig_tg = main_mod.enqueue_telegram_html
    main_mod.enqueue_telegram_html = lambda _s, text: tg_messages.append(text)  # type: ignore[assignment]
    try:
        client = TestClient(main_mod.app)
        r = client.post("/api/accounts/kill-all", json={"include_paper": False})
        assert r.status_code == 200
        data = r.json()
        assert persist_attempts == 3  # Retried 3 times!
        assert data["ok"] is False
        assert data["total_failed"] >= 1
        assert "shioaji_live" in data["failed_persist_accounts"]
        assert "shioaji_live" in data["errors"]
        assert data["accounts"]["shioaji_live"]["kill_switch_persisted"] is False
        assert data["accounts"]["shioaji_live"]["kill_switch_in_memory_latched"] is True

        # Telegram alert MUST loudly warn and name shioaji_live!
        assert any("shioaji_live" in msg and "異常" in msg for msg in tg_messages)

        # In-memory emergency kill latch MUST block Live orders even while SQLite flag stays False!
        assert live.db.get_settings().kill_switch is False
        assert live.engine._emergency_kill_latch is True
        assert live.engine.is_kill_switch_active() is True
        with pytest.raises(ValueError, match="急停"):
            live.engine.place_spot_order(
                SpotOrderRequest(
                    symbol="SMH",
                    action="BUY",
                    order_type="LMT",
                    tif="DAY",
                    quantity=1,
                    limit_price=200.0,
                )
            )

        # GET /api/accounts MUST reflect kill_switch=True & kill_switch_in_memory_only=True
        r_accts = client.get("/api/accounts")
        assert r_accts.status_code == 200
        live_sum = next(a for a in r_accts.json()["accounts"] if a["account_id"] == "shioaji_live")
        assert live_sum["kill_switch"] is True
        assert live_sum["kill_switch_in_memory_only"] is True

        # Single-account /api/kill-switch MUST also report ok=False, failed>=1, and latch in RAM!
        r_single = client.post(
            "/api/kill-switch",
            json={"enabled": True},
            headers={"X-Account-Id": "shioaji_live"},
        )
        assert r_single.status_code == 200
        sd = r_single.json()
        assert sd["ok"] is False
        assert sd["kill_switch_persisted"] is False
        assert sd["kill_switch_in_memory_latched"] is True
        assert sd["failed"] >= 1
    finally:
        main_mod.enqueue_telegram_html = orig_tg  # type: ignore[assignment]
        _restore_main_account_manager(main_mod, orig)


def test_opus_r2_p1_3_health_preserves_step_errors_detects_stale_and_hides_raw_exceptions(tmp_path: Path):
    import asyncio
    import time
    import backend.main as main_mod
    from backend.models import OrderRecord

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    live.db.save_order(
        OrderRecord(
            id="ord-p13",
            broker_order_id="BRK-P13",
            broker_type="shioaji_live",
            symbol="SMH",
            action="BUY",
            order_type="LMT",
            tif="DAY",
            quantity=1,
            limit_price=100.0,
            notional_usd=100.0,
            fee_usd=0.08,
            status="submitted",
            created_at=utc_now_iso(),
            updated_at=utc_now_iso(),
        )
    )
    am._recovered_accounts.add("shioaji_live")

    secret_err = "SECRET_INTERNAL_DSN_TOKEN_98765"
    live.engine.process_compensation_queue = lambda _s=False: []  # type: ignore[method-assign]
    live.engine.evaluate_all_bots = lambda: (_ for _ in ()).throw(RuntimeError(secret_err))  # type: ignore[method-assign]
    live.engine.sync_broker_orders = lambda: (_ for _ in ()).throw(RuntimeError(secret_err))  # type: ignore[method-assign]

    orig = _bind_main_account_manager(main_mod, am)
    main_mod._reset_monitor_executors()
    main_mod._monitor_heartbeats.clear()
    main_mod._monitor_last_success_ts.clear()
    main_mod._monitor_last_errors.clear()
    main_mod._monitor_status_code.clear()
    try:
        asyncio.run(main_mod._run_account_monitor_tick("shioaji_live"))
        # last_error MUST NOT be wiped at end of tick!
        assert secret_err in main_mod._monitor_last_errors.get("shioaji_live", "")

        client = TestClient(main_mod.app)
        r_health = client.get("/api/health")
        assert r_health.status_code == 200
        # Unauthenticated /api/health MUST NOT leak raw exception text!
        assert secret_err not in r_health.text
        hd = r_health.json()
        assert hd["monitor_healthy"] is False
        assert hd["status"] == "degraded"
        assert hd["monitor_tasks"]["shioaji_live"]["status"] == "error"

        # Authenticated /api/accounts DOES include monitor diagnostics!
        r_accts = client.get("/api/accounts")
        assert r_accts.status_code == 200
        live_sum = next(a for a in r_accts.json()["accounts"] if a["account_id"] == "shioaji_live")
        assert live_sum["monitor_status"] == "error"
        assert secret_err in live_sum["monitor_last_error"]

        # Once a clean tick runs, error clears & health recovers!
        live.engine.evaluate_all_bots = lambda: []  # type: ignore[method-assign]
        live.engine.sync_broker_orders = lambda: []  # type: ignore[method-assign]
        asyncio.run(main_mod._run_account_monitor_tick("shioaji_live"))
        assert main_mod._monitor_last_errors.get("shioaji_live") == ""
        r_h2 = client.get("/api/health").json()
        assert r_h2["monitor_healthy"] is True
        assert r_h2["status"] == "ok"
        assert r_h2["monitor_tasks"]["shioaji_live"]["status"] == "ok"

        # Stale heartbeat (3600s old) MUST mark monitor_healthy=False & status="stale"!
        main_mod._monitor_heartbeats["shioaji_live"] = time.time() - 3600.0
        main_mod._monitor_last_success_ts["shioaji_live"] = time.time() - 3600.0
        r_h3 = client.get("/api/health").json()
        assert r_h3["monitor_healthy"] is False
        assert r_h3["status"] == "degraded"
        assert r_h3["monitor_tasks"]["shioaji_live"]["status"] == "stale"
    finally:
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r2_p2_1_late_finishing_step_still_delivers_fill_notifications(tmp_path: Path):
    import asyncio
    import time
    import backend.main as main_mod
    from backend.models import OrderRecord

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    live.db.save_order(
        OrderRecord(
            id="ord-p21",
            broker_order_id="BRK-P21",
            broker_type="shioaji_live",
            symbol="SMH",
            action="BUY",
            order_type="LMT",
            tif="DAY",
            quantity=2,
            limit_price=200.0,
            notional_usd=400.0,
            fee_usd=0.32,
            status="submitted",
            created_at=utc_now_iso(),
            updated_at=utc_now_iso(),
        )
    )
    am._recovered_accounts.add("shioaji_live")

    delivered_events: list[dict] = []

    def _slow_eval_with_fill():
        time.sleep(0.35)
        return [
            {
                "event": "order_filled",
                "order": {
                    "symbol": "SMH",
                    "action": "BUY",
                    "quantity": 2,
                    "fill_price": 199.5,
                    "notional_usd": 399.0,
                    "fee_usd": 0.32,
                },
            }
        ]

    live.engine.process_compensation_queue = lambda _s=False: []  # type: ignore[method-assign]
    live.engine.evaluate_all_bots = _slow_eval_with_fill  # type: ignore[method-assign]

    orig = _bind_main_account_manager(main_mod, am)
    orig_timeout = main_mod._MONITOR_STEP_TIMEOUT_SEC
    orig_tg_ev = main_mod.enqueue_telegram_events
    main_mod._MONITOR_STEP_TIMEOUT_SEC = 0.15
    main_mod._reset_monitor_executors()
    main_mod.enqueue_telegram_events = lambda evs, **_kw: delivered_events.extend(evs)  # type: ignore[assignment]
    try:
        asyncio.run(main_mod._run_account_monitor_tick("shioaji_live"))
        assert main_mod._monitor_status_code.get("shioaji_live") == "timeout"
        # Wait for slow worker thread to complete and trigger late-event callback
        deadline = time.time() + 2.0
        while time.time() < deadline and not delivered_events:
            time.sleep(0.05)
        assert len(delivered_events) == 1
        assert delivered_events[0]["event"] == "order_filled"
        assert delivered_events[0]["account_id"] == "shioaji_live"
    finally:
        main_mod.enqueue_telegram_events = orig_tg_ev  # type: ignore[assignment]
        main_mod._MONITOR_STEP_TIMEOUT_SEC = orig_timeout
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r2_p2_2_corrupt_sim_row_does_not_break_list_accounts(tmp_path: Path):
    import backend.main as main_mod

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    sim = am.get_account("shioaji_sim")
    with sim.db._tx() as conn:
        conn.execute(
            "INSERT INTO bots(id, symbol, status, data, created_at, updated_at) VALUES ('bad-sim', 'SMH', 'monitoring', '{corrupt', ?, ?)",
            (utc_now_iso(), utc_now_iso()),
        )

    orig = _bind_main_account_manager(main_mod, am)
    try:
        client = TestClient(main_mod.app)
        r = client.get("/api/accounts")
        assert r.status_code == 200
        by_id = {a["account_id"]: a for a in r.json()["accounts"]}
        assert set(by_id.keys()) == set(ACCOUNT_IDS)
        assert by_id["shioaji_sim"].get("summary_error")
        assert not by_id["paper"].get("summary_error")
        assert not by_id["shioaji_live"].get("summary_error")
    finally:
        _restore_main_account_manager(main_mod, orig)


def test_opus_r2_p2_5_env_only_legacy_credentials_sets_assignment_warning(tmp_path: Path, monkeypatch):
    db_path = tmp_path / "grid_trader.db"
    conn = sqlite3.connect(str(db_path))
    conn.execute("CREATE TABLE kv_store (key TEXT PRIMARY KEY, value TEXT NOT NULL, updated_at TEXT NOT NULL)")
    conn.execute(
        "INSERT INTO kv_store VALUES ('settings', ?, ?)",
        (json.dumps({"broker_type": "paper"}), utc_now_iso()),
    )
    conn.commit()
    conn.close()

    # No stored secrets file — ONLY legacy unscoped env var is set!
    monkeypatch.setenv("GRIDTRADER_SHIOAJI_API_KEY", "ENV-ONLY-LEGACY-KEY")
    am = AccountManager(db_path=db_path, enable_live_yahoo=False)
    assert am.config_db.get_config_kv("legacy_credentials_need_assignment") == "1"
    assert am.get_account("shioaji_live").db.get_settings().shioaji_api_key == ""


# ---------------------------------------------------------------------------
# Opus 5.5 Round 3 Regression Tests (P1-1..P1-4, P2-1..P2-5)
# ---------------------------------------------------------------------------


def test_opus_r3_p1_1_hung_sim_http_requests_never_block_live_http_controls(tmp_path: Path):
    import asyncio
    import threading
    from concurrent.futures import ThreadPoolExecutor
    import httpx
    import backend.main as main_mod
    from backend.models import OrderRecord

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    sim = am.get_account("shioaji_sim")
    live = am.get_account("shioaji_live")
    live.db.save_order(
        OrderRecord(
            id="ord-r3-p11",
            broker_order_id="BRK-R3-P11",
            broker_type="shioaji_live",
            symbol="SMH",
            action="BUY",
            order_type="LMT",
            tif="DAY",
            quantity=1,
            limit_price=100.0,
            notional_usd=100.0,
            fee_usd=0.08,
            status="submitted",
            created_at=utc_now_iso(),
            updated_at=utc_now_iso(),
        )
    )
    mock_live = MockLiveBroker(live.market_data)
    live.engine.broker = mock_live
    am._recovered_accounts.add("shioaji_live")

    sim_release = threading.Event()

    def _hung_sim_patch(_req):
        sim_release.wait(timeout=10.0)
        return {}

    sim.engine.patch_pools = _hung_sim_patch  # type: ignore[method-assign]

    orig = _bind_main_account_manager(main_mod, am)
    orig_http_timeout = main_mod._HTTP_STEP_TIMEOUT_SEC
    main_mod._HTTP_STEP_TIMEOUT_SEC = 5.0
    main_mod._reset_monitor_executors()
    try:
        async def _scenario():
            loop = asyncio.get_running_loop()
            tiny_default = ThreadPoolExecutor(max_workers=4, thread_name_prefix="tiny-def")
            loop.set_default_executor(tiny_default)
            transport = httpx.ASGITransport(app=main_mod.app)
            try:
                async with httpx.AsyncClient(transport=transport, base_url="http://testserver") as ac:
                    # Launch 4 hung sim mutation requests to completely saturate sim's HTTP write executor
                    hung_tasks = [
                        asyncio.create_task(
                            ac.patch(
                                "/api/pools",
                                json={"total_capital_usd": 50000.0},
                                headers={"X-Account-Id": "shioaji_sim"},
                            )
                        )
                        for _ in range(4)
                    ]
                    # Wait until all 4 are actively blocked inside sim's HTTP write executor
                    deadline = asyncio.get_running_loop().time() + 3.0
                    while main_mod._http_write_inflight_counts.get("shioaji_sim", 0) < 4:
                        assert asyncio.get_running_loop().time() < deadline
                        await asyncio.sleep(0.02)

                    # 5th sim mutation MUST fail fast with 503 backpressure!
                    r_sim_5 = await asyncio.wait_for(
                        ac.patch(
                            "/api/pools",
                            json={"total_capital_usd": 50000.0},
                            headers={"X-Account-Id": "shioaji_sim"},
                        ),
                        timeout=1.5,
                    )
                    assert r_sim_5.status_code == 503

                    # Live dashboard, Live order cancel, switch to Live, AND kill-all MUST ALL succeed immediately!
                    r_dash = await asyncio.wait_for(
                        ac.get("/api/dashboard", headers={"X-Account-Id": "shioaji_live"}),
                        timeout=2.0,
                    )
                    assert r_dash.status_code == 200

                    r_cancel = await asyncio.wait_for(
                        ac.post("/api/orders/ord-r3-p11/cancel", headers={"X-Account-Id": "shioaji_live"}),
                        timeout=2.0,
                    )
                    assert r_cancel.status_code == 200

                    r_sw = await asyncio.wait_for(
                        ac.post(
                            "/api/accounts/switch",
                            json={"account_id": "shioaji_live", "confirm_live_switch": True},
                            headers={"X-Account-Id": "paper"},
                        ),
                        timeout=2.0,
                    )
                    assert r_sw.status_code == 200

                    r_ka = await asyncio.wait_for(
                        ac.post("/api/accounts/kill-all", json={"include_paper": False}),
                        timeout=2.0,
                    )
                    assert r_ka.status_code == 200

                    sim_release.set()
                    await asyncio.gather(*hung_tasks, return_exceptions=True)
            finally:
                sim_release.set()
                tiny_default.shutdown(wait=False)

        asyncio.run(_scenario())
    finally:
        sim_release.set()
        main_mod._HTTP_STEP_TIMEOUT_SEC = orig_http_timeout
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r3_p1_2_kill_all_cancels_live_immediately_even_when_sim_db_locked(tmp_path: Path):
    import threading
    import time

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    sim = am.get_account("shioaji_sim")
    live = am.get_account("shioaji_live")

    sim_unblock = threading.Event()
    live_cancel_started_at: list[float] = []

    def _slow_sim_persist(_enabled: bool):
        sim_unblock.wait(timeout=5.0)
        raise sqlite3.OperationalError("sim db locked")

    def _fast_live_cancel(_reason: str = ""):
        live_cancel_started_at.append(time.monotonic())
        return {"cancelled": 1, "cancel_pending": 0, "failed": 0}

    sim.db.set_kill_switch_only = _slow_sim_persist  # type: ignore[method-assign]
    live.engine.emergency_cancel_all_open_orders = _fast_live_cancel  # type: ignore[method-assign]

    t0 = time.monotonic()
    try:
        res = am.kill_all_accounts(include_paper=False, cancel_timeout_sec=0.5)
        assert len(live_cancel_started_at) == 1
        # Live cancel MUST start immediately (< 0.3s), NEVER waiting for sim's locked DB!
        assert (live_cancel_started_at[0] - t0) < 0.35
        assert live.db.get_settings().kill_switch is True
        assert res["accounts"]["shioaji_live"]["kill_switch_persisted"] is True
        assert res["accounts"]["shioaji_live"]["cancelled"] == 1
        assert res["ok"] is False
        assert "shioaji_sim" in res["failed_persist_accounts"]
        assert res["total_failed"] >= 1
    finally:
        sim_unblock.set()


def test_opus_r3_p1_3_submit_order_final_kill_gate_blocks_mid_eval_staged_and_spot(tmp_path: Path):
    from backend.models import Quote, SpotOrderRequest

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    live.db.save_pools(PoolAllocation(broker_cash_usd=25000.0))
    live.engine.apply_settings_atomic(
        {"velocity_guard_enabled": False, "proximity_stage_pct": 2.0, "proximity_withdraw_pct": 5.0}
    )

    place_calls: list[object] = []
    mock_live = MockLiveBroker(live.market_data)
    orig_place = mock_live.place_order

    def _tracked_place(req):
        place_calls.append(req)
        return orig_place(req)

    mock_live.place_order = _tracked_place  # type: ignore[method-assign]
    quote_price = [100.0]

    def _quote(sym: str) -> Quote:
        return Quote(
            symbol=sym,
            price=quote_price[0],
            prev_close=100.0,
            change_pct=0.0,
            high_52w=120.0,
            low_52w=80.0,
            drawdown_pct=16.67,
            timestamp=utc_now_iso(),
            source="shioaji_us",
            is_override=False,
            is_stale=False,
        )

    mock_live.get_quote = _quote  # type: ignore[method-assign]
    live.engine.broker = mock_live
    live.engine._must_queue_for_rth = lambda _s=None: False  # type: ignore[method-assign]

    bot = live.engine.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=False,
        )
    )
    # T1 trigger is at $100 -> set price to $101 (1% above trigger, inside 2% proximity_stage_pct)
    t1_trigger = bot.tranches[0].trigger_price
    quote_price[0] = round(t1_trigger * 1.01, 2)

    # Case A: Latch kill switch RIGHT AFTER pending_submit intent is saved, just before _submit_order!
    orig_save_order = live.db.save_order

    def _trip_kill_on_save(ord_rec):
        res = orig_save_order(ord_rec)
        if ord_rec.status == "pending_submit":
            live.engine.set_emergency_kill_latch(True)
        return res

    live.db.save_order = _trip_kill_on_save  # type: ignore[method-assign]
    live.engine.evaluate_all_bots()
    assert len(place_calls) == 0, "Staged BUY leaked to broker after kill latch was tripped!"
    assert len(live.db.list_orders()) == 0, "Unsent pending_submit order was not rolled back!"
    reloaded_bot = live.db.get_bot(bot.id)
    assert reloaded_bot is not None
    assert reloaded_bot.tranches[0].status == "waiting"
    assert reloaded_bot.tranches[0].staged_order_id is None

    # Case B: Manual spot order — trip kill latch mid-flow (after quote fetch, right before _submit_order)!
    live.engine.set_emergency_kill_latch(False)
    live.db.save_order = _trip_kill_on_save  # type: ignore[method-assign]
    with pytest.raises(ValueError, match="急停"):
        live.engine.place_spot_order(
            SpotOrderRequest(
                symbol="SMH",
                action="BUY",
                order_type="LMT",
                tif="DAY",
                quantity=2,
                limit_price=quote_price[0],
            )
        )
    assert len(place_calls) == 0, "Manual spot order leaked to broker after kill latch was tripped!"
    assert len(live.db.list_orders()) == 0
    live.db.save_order = orig_save_order  # type: ignore[method-assign]


def test_opus_r3_p1_4_hung_live_monitor_fires_proactive_telegram_alert_and_recovery(tmp_path: Path):
    import asyncio
    import threading
    import backend.main as main_mod
    from backend.models import OrderRecord

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    live.db.save_order(
        OrderRecord(
            id="ord-p14",
            broker_order_id="BRK-P14",
            broker_type="shioaji_live",
            symbol="SMH",
            action="BUY",
            order_type="LMT",
            tif="DAY",
            quantity=1,
            limit_price=100.0,
            notional_usd=100.0,
            fee_usd=0.08,
            status="submitted",
            created_at=utc_now_iso(),
            updated_at=utc_now_iso(),
        )
    )
    am._recovered_accounts.add("shioaji_live")
    live.engine.process_compensation_queue = lambda _s=False: []  # type: ignore[method-assign]

    lock_held = threading.Event()
    release_lock = threading.Event()

    def _hold_live():
        with live.engine._engine_lock:
            lock_held.set()
            release_lock.wait(timeout=10.0)

    t = threading.Thread(target=_hold_live, daemon=True)
    t.start()
    assert lock_held.wait(timeout=2.0)

    tg_alerts: list[str] = []
    orig = _bind_main_account_manager(main_mod, am)
    orig_timeout = main_mod._MONITOR_STEP_TIMEOUT_SEC
    orig_tg = main_mod.enqueue_telegram_html
    main_mod._MONITOR_STEP_TIMEOUT_SEC = 0.15
    main_mod._reset_monitor_executors()
    main_mod._monitor_consecutive_failures.clear()
    main_mod._monitor_alert_active.clear()
    main_mod._monitor_last_alert_mono.clear()
    main_mod._monitor_last_success_ts.clear()
    main_mod.enqueue_telegram_html = lambda _s, text: tg_alerts.append(text)  # type: ignore[assignment]
    try:
        # Tick 1: first failure (below threshold 2) -> no alert yet
        asyncio.run(main_mod._run_account_monitor_tick("shioaji_live"))
        assert len(tg_alerts) == 0

        # Tick 2: 2nd consecutive failure -> MUST fire proactive out-of-engine Telegram alert!
        asyncio.run(main_mod._run_account_monitor_tick("shioaji_live"))
        assert len(tg_alerts) == 1
        assert "背景監控異常警示" in tg_alerts[0]

        # Tick 3: still hung within repeat window -> NO alert spam!
        asyncio.run(main_mod._run_account_monitor_tick("shioaji_live"))
        assert len(tg_alerts) == 1

        # Release hang, wait for inflight engine lock thread to finish, run clean tick -> recovery alert!
        release_lock.set()
        t.join(timeout=3.0)
        live.engine.evaluate_all_bots = lambda: []  # type: ignore[method-assign]
        # Wait until previous timed-out step clears its inflight event
        import time
        deadline = time.time() + 2.0
        while ("shioaji_live", "engine") in main_mod._monitor_inflight_events and time.time() < deadline:
            time.sleep(0.02)

        asyncio.run(main_mod._run_account_monitor_tick("shioaji_live"))
        assert len(tg_alerts) == 2
        assert "背景監控已恢復正常" in tg_alerts[1]
    finally:
        release_lock.set()
        t.join(timeout=2.0)
        main_mod.enqueue_telegram_html = orig_tg  # type: ignore[assignment]
        main_mod._MONITOR_STEP_TIMEOUT_SEC = orig_timeout
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r3_p2_1_locked_account_db_never_stalls_event_loop_on_kill_switch(tmp_path: Path):
    import asyncio
    import time
    import httpx
    import backend.main as main_mod

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    sim = am.get_account("shioaji_sim")
    # Simulate locked account DB where get_settings would stall for 2.0s if called on the event loop!
    sim.db.get_settings = lambda: (time.sleep(2.0) or AppSettings())  # type: ignore[method-assign]

    orig = _bind_main_account_manager(main_mod, am)
    main_mod._reset_monitor_executors()
    try:
        async def _scenario():
            transport = httpx.ASGITransport(app=main_mod.app)
            async with httpx.AsyncClient(transport=transport, base_url="http://testserver") as ac:
                t0 = time.monotonic()
                r = await ac.post(
                    "/api/kill-switch",
                    json={"enabled": True},
                    headers={"X-Account-Id": "shioaji_sim"},
                )
                elapsed = time.monotonic() - t0
                assert r.status_code == 200
                # Must finish fast without ever calling slow sim.db.get_settings() on the event loop!
                assert elapsed < 1.0

        asyncio.run(_scenario())
    finally:
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r3_p2_2_monitor_automatically_retries_unsaved_kill_latch_until_persisted(tmp_path: Path):
    import asyncio
    import backend.main as main_mod

    db_path = tmp_path / "grid_trader.db"
    am = AccountManager(db_path=db_path, enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    orig_set_kill = live.db.set_kill_switch_only
    live.db.set_kill_switch_only = lambda _e: (_ for _ in ()).throw(  # type: ignore[method-assign]
        sqlite3.OperationalError("disk busy")
    )

    res = am.kill_all_accounts(include_paper=False, cancel_timeout_sec=1.0)
    assert res["ok"] is False
    assert "shioaji_live" in res["failed_persist_accounts"]
    assert live.engine._emergency_kill_latch is True
    assert live.db.get_kill_switch_flag() is False

    # DB recovers -> ONE monitor tick MUST automatically persist kill_switch=True to SQLite!
    live.db.set_kill_switch_only = orig_set_kill  # type: ignore[method-assign]
    tg_msgs: list[str] = []
    orig = _bind_main_account_manager(main_mod, am)
    orig_tg = main_mod.enqueue_telegram_html
    main_mod._reset_monitor_executors()
    main_mod.enqueue_telegram_html = lambda _s, text: tg_msgs.append(text)  # type: ignore[assignment]
    try:
        asyncio.run(main_mod._run_account_monitor_tick("shioaji_live"))
        assert live.db.get_kill_switch_flag() is True
        assert any("急停旗標已補寫入資料庫" in m for m in tg_msgs)
        # Simulated restart MUST keep Live locked!
        am_restarted = AccountManager(db_path=db_path, enable_live_yahoo=False)
        assert am_restarted.get_account("shioaji_live").db.get_settings().kill_switch is True
    finally:
        main_mod.enqueue_telegram_html = orig_tg  # type: ignore[assignment]
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r3_p2_3_late_fill_handoff_delivers_when_worker_finishes_before_timeout_resolve(
    tmp_path: Path, monkeypatch
):
    import asyncio
    import backend.main as main_mod

    delivered: list[dict] = []
    fill_ev = {"event": "order_filled", "order": {"symbol": "SMH", "quantity": 1}}

    async def _scenario():
        orig_wait_for = asyncio.wait_for

        async def _force_timeout_after_worker(awaitable, timeout):
            # Force the exact P2-3 race: worker completes & stores result in handoff_state BEFORE
            # wait_for raises TimeoutError!
            await awaitable
            raise asyncio.TimeoutError()

        monkeypatch.setattr(asyncio, "wait_for", _force_timeout_after_worker)
        try:
            with pytest.raises(TimeoutError):
                await main_mod._run_in_account_step(
                    "shioaji_live",
                    "eval_bots",
                    0.5,
                    lambda: [fill_ev],
                    on_late_events=lambda evs: delivered.extend(evs),
                )
        finally:
            monkeypatch.setattr(asyncio, "wait_for", orig_wait_for)

    main_mod._reset_monitor_executors()
    try:
        asyncio.run(_scenario())
        assert len(delivered) == 1
        assert delivered[0]["event"] == "order_filled"
    finally:
        main_mod._reset_monitor_executors()


def test_opus_r3_p2_4_fallback_account_summary_reads_saved_kill_flag_and_unknown_state(tmp_path: Path):
    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    sim = am.get_account("shioaji_sim")
    sim.db.set_kill_switch_only(True)
    sim.engine.set_emergency_kill_latch(False)  # simulate post-restart state
    # Corrupt bot row so get_account_summary() falls into fallback path!
    with sim.db._tx() as conn:
        conn.execute(
            "INSERT INTO bots(id, symbol, status, data, created_at, updated_at) VALUES ('bad-r3', 'SMH', 'monitoring', '{bad', ?, ?)",
            (utc_now_iso(), utc_now_iso()),
        )

    by_id = {a["account_id"]: a for a in am.list_accounts_summary()}
    sim_s = by_id["shioaji_sim"]
    assert sim_s["summary_error"]
    assert sim_s["kill_switch"] is True
    assert sim_s["kill_switch_in_memory_only"] is False
    assert sim_s["kill_switch_state"] == "on"
    assert sim_s["kill_switch_unknown"] is False

    # If even get_kill_switch_flag fails -> MUST report kill_switch_state="unknown" & kill_switch_unknown=True!
    sim.db.get_kill_switch_flag = lambda: (_ for _ in ()).throw(  # type: ignore[method-assign]
        sqlite3.OperationalError("unreadable")
    )
    by_id2 = {a["account_id"]: a for a in am.list_accounts_summary()}
    assert by_id2["shioaji_sim"]["kill_switch_state"] == "unknown"
    assert by_id2["shioaji_sim"]["kill_switch_unknown"] is True


def test_opus_r3_p2_5_corrupt_compensation_row_quarantined_without_blocking_live_evaluation(tmp_path: Path):
    import asyncio
    import backend.main as main_mod
    from backend.models import QueuedCompensationOrder

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    # Insert BOTH one corrupt `processing` row AND one valid `processing` row!
    with live.db._tx() as conn:
        conn.execute(
            "INSERT INTO compensation_queue(id, symbol, status, data, created_at) VALUES ('comp-corrupt-1', 'SMH', 'processing', '{broken json', ?)",
            (utc_now_iso(),),
        )
    valid_comp = QueuedCompensationOrder(
        id="comp-valid-1",
        source="spot",
        symbol="SMH",
        action="BUY",
        leg_type="spot",
        leg_index=0,
        quantity=2,
        budget_cap_usd=400.0,
        original_trigger_price=200.0,
        reason="test valid processing row",
        status="processing",
        created_at=utc_now_iso(),
    )
    live.db.save_compensation_order(valid_comp)

    eval_calls = 0

    def _live_eval():
        nonlocal eval_calls
        eval_calls += 1
        return []

    live.engine.evaluate_all_bots = _live_eval  # type: ignore[method-assign]
    live.engine.process_compensation_queue = lambda _s=False: []  # type: ignore[method-assign]

    notified_events: list[dict] = []
    orig = _bind_main_account_manager(main_mod, am)
    orig_tg_ev = main_mod.enqueue_telegram_events
    main_mod._reset_monitor_executors()
    main_mod.enqueue_telegram_events = lambda evs, **_kw: notified_events.extend(evs)  # type: ignore[assignment]
    try:
        asyncio.run(main_mod._run_account_monitor_tick("shioaji_live"))
        assert "shioaji_live" in am._recovered_accounts
        assert eval_calls == 1, "Live evaluation was still blocked by corrupt compensation row!"
        assert main_mod._monitor_status_code.get("shioaji_live") == "ok"
        # Corrupt row quarantined & backed up in kv_store
        q_row = live.db.get_compensation_order("comp-corrupt-1")
        assert q_row is not None and q_row.status == "failed"
        assert live.db.get_kv("quarantined_comp:comp-corrupt-1") is not None
        # Valid processing row recovered back to queued!
        v_row = live.db.get_compensation_order("comp-valid-1")
        assert v_row is not None and v_row.status == "queued"
        assert any(ev.get("event") == "corrupt_row_quarantined" for ev in notified_events)
    finally:
        main_mod.enqueue_telegram_events = orig_tg_ev  # type: ignore[assignment]
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


# ---------------------------------------------------------------------------
# Opus 5.5 Round 4 Regression Tests (P0-1, P1-1, P1-2, P2-1..P2-5)
# ---------------------------------------------------------------------------


def test_opus_r4_p0_1_timed_out_order_aborts_before_broker_and_idempotency_blocks_duplicates(
    tmp_path: Path,
):
    import asyncio
    import threading
    import time
    import httpx
    import backend.main as main_mod
    from backend.models import Quote

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    live.db.save_pools(PoolAllocation(broker_cash_usd=50000.0))

    place_calls: list[object] = []
    slow_broker_sec = [0.0]
    mock_live = MockLiveBroker(live.market_data)
    orig_place = mock_live.place_order

    def _tracked_place(req):
        place_calls.append(req)
        if slow_broker_sec[0] > 0:
            time.sleep(slow_broker_sec[0])
        return orig_place(req)

    mock_live.place_order = _tracked_place  # type: ignore[method-assign]
    mock_live.get_quote = lambda sym: Quote(  # type: ignore[method-assign]
        symbol=sym,
        price=100.0,
        prev_close=100.0,
        change_pct=0.0,
        high_52w=120.0,
        low_52w=80.0,
        drawdown_pct=16.67,
        timestamp=utc_now_iso(),
        source="shioaji_us",
        is_override=False,
        is_stale=False,
    )
    live.engine.broker = mock_live
    live.engine._must_queue_for_rth = lambda _s=None: False  # type: ignore[method-assign]

    late_tg: list[dict] = []
    orig = _bind_main_account_manager(main_mod, am)
    orig_timeout = main_mod._HTTP_STEP_TIMEOUT_SEC
    orig_tg_ev = main_mod.enqueue_telegram_events
    main_mod._HTTP_STEP_TIMEOUT_SEC = 0.25
    main_mod._reset_monitor_executors()
    main_mod.enqueue_telegram_events = lambda evs, **_kw: late_tg.extend(evs)  # type: ignore[assignment]
    try:
        async def _scenario():
            transport = httpx.ASGITransport(app=main_mod.app)
            async with httpx.AsyncClient(transport=transport, base_url="http://testserver") as ac:
                # 1) Missing X-Idempotency-Key -> HTTP 428!
                r_no_idem = await ac.post(
                    "/api/spot/order",
                    json={"symbol": "SMH", "action": "BUY", "order_type": "LMT", "tif": "DAY", "quantity": 5, "limit_price": 100.0},
                    headers={"X-Account-Id": "shioaji_live"},
                )
                assert r_no_idem.status_code == 428

                # 2) Subtest A: Engine lock held across timeout -> BOTH timed-out spot orders abort BEFORE broker!
                lock_held = threading.Event()
                release_lock = threading.Event()

                def _hold():
                    with live.engine._engine_lock:
                        lock_held.set()
                        release_lock.wait(timeout=5.0)

                th = threading.Thread(target=_hold, daemon=True)
                th.start()
                assert lock_held.wait(timeout=2.0)
                try:
                    r1 = await ac.post(
                        "/api/spot/order",
                        json={"symbol": "SMH", "action": "BUY", "order_type": "LMT", "tif": "DAY", "quantity": 10, "limit_price": 100.0},
                        headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "spot-r4-timeout-1"},
                    )
                    assert r1.status_code == 504
                    assert "切勿" in r1.json()["detail"]

                    # Timed-out PUT /api/settings MUST ALSO abort on deadline (never apply later!)
                    r_set = await ac.put(
                        "/api/settings",
                        json={"fee_rate_pct": 0.42},
                        headers={"X-Account-Id": "shioaji_live"},
                    )
                    assert r_set.status_code == 504
                finally:
                    release_lock.set()
                    th.join(timeout=3.0)

                # Wait briefly for unblocked worker threads to observe cancel_evt & abort cleanly
                await asyncio.sleep(0.15)
                assert len(place_calls) == 0, "Timed-out spot order leaked to broker after lock released!"
                assert live.db.get_settings().fee_rate_pct == 0.08, "Timed-out settings update applied late!"

                # 3) Subtest B: Order enters slow broker -> HTTP times out 504 -> worker completes & delivers late alert ->
                #    retry with SAME X-Idempotency-Key returns cached original order (ZERO duplicate broker order)!
                slow_broker_sec[0] = 0.45
                r_slow = await ac.post(
                    "/api/spot/order",
                    json={"symbol": "SMH", "action": "BUY", "order_type": "LMT", "tif": "DAY", "quantity": 5, "limit_price": 100.0},
                    headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "spot-r4-idem-0002"},
                )
                assert r_slow.status_code == 504
                # Immediate retry while worker is STILL inside broker -> 409 Conflict!
                r_inflight = await ac.post(
                    "/api/spot/order",
                    json={"symbol": "SMH", "action": "BUY", "order_type": "LMT", "tif": "DAY", "quantity": 5, "limit_price": 100.0},
                    headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "spot-r4-idem-0002"},
                )
                assert r_inflight.status_code == 409
                # Wait for slow broker call to finish & late-result handoff to fire
                await asyncio.sleep(0.55)
                assert len(place_calls) == 1
                assert len(late_tg) >= 1

                # Retry AFTER completion with SAME X-Idempotency-Key -> replays cached result, ZERO 2nd broker call!
                slow_broker_sec[0] = 0.0
                r_replay = await ac.post(
                    "/api/spot/order",
                    json={"symbol": "SMH", "action": "BUY", "order_type": "LMT", "tif": "DAY", "quantity": 5, "limit_price": 100.0},
                    headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "spot-r4-idem-0002"},
                )
                assert r_replay.status_code == 200
                assert len(place_calls) == 1, "Idempotent retry sent a duplicate broker order!"

                # 4) Subtest C: create_bot idempotency returns same bot on retry (no duplicate bots!)
                bot_payload = {
                    "symbol": "SMH",
                    "strategy_type": "wide_grid",
                    "execution_mode": "full_auto",
                    "anchor_mode": "deep_dip",
                    "budget_usd": 5000.0,
                    "tranche_weights": [25, 31, 44],
                    "buy_drops_pct": [0, 10, 20],
                    "immediate_first_tranche": False,
                }
                rb1 = await ac.post(
                    "/api/bots",
                    json=bot_payload,
                    headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "bot-r4-idem-0001"},
                )
                rb2 = await ac.post(
                    "/api/bots",
                    json=bot_payload,
                    headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "bot-r4-idem-0001"},
                )
                assert rb1.status_code == 200 and rb2.status_code == 200
                assert rb1.json()["id"] == rb2.json()["id"]
                assert len(live.db.list_bots()) == 1

        asyncio.run(_scenario())
    finally:
        main_mod.enqueue_telegram_events = orig_tg_ev  # type: ignore[assignment]
        main_mod._HTTP_STEP_TIMEOUT_SEC = orig_timeout
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r4_p1_1_kill_during_release_never_lost_and_release_reports_conflict(tmp_path: Path):
    import threading

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    live.engine.set_emergency_kill_latch(True)
    live.db.set_kill_switch_only(True)

    release_mid_write = threading.Event()
    allow_release_finish = threading.Event()
    orig_set_kill = live.db.set_kill_switch_only

    def _intercept_set_kill(enabled: bool) -> bool:
        if enabled is False:
            # Pause release right before/during DB write while concurrent kill-all runs!
            release_mid_write.set()
            allow_release_finish.wait(timeout=5.0)
        return orig_set_kill(enabled)

    live.db.set_kill_switch_only = _intercept_set_kill  # type: ignore[method-assign]
    release_errors: list[Exception] = []

    def _do_release():
        try:
            live.engine.release_kill_switch_atomic()
        except Exception as exc:
            release_errors.append(exc)

    th = threading.Thread(target=_do_release, daemon=True)
    th.start()
    assert release_mid_write.wait(timeout=2.0)

    # Concurrent kill-all fires while release is mid-write!
    res = am.kill_all_accounts(include_paper=False, cancel_timeout_sec=2.0)
    allow_release_finish.set()
    th.join(timeout=3.0)

    assert res["ok"] is True
    assert res["accounts"]["shioaji_live"]["kill_switch_persisted"] is True
    assert len(release_errors) == 1 and isinstance(release_errors[0], ValueError)
    # Kill MUST win over concurrent release BOTH in RAM AND in SQLite!
    assert live.engine.is_kill_switch_active() is True
    assert live.db.get_kill_switch_flag() is True


def test_opus_r4_p1_2_routine_page_refreshes_never_block_live_orders_or_cancels(tmp_path: Path):
    import asyncio
    import time
    import httpx
    import backend.main as main_mod
    from backend.models import OrderRecord, Quote

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    live.db.save_pools(PoolAllocation(broker_cash_usd=25000.0))
    mock_live = MockLiveBroker(live.market_data)
    mock_live.get_quote = lambda sym: Quote(  # type: ignore[method-assign]
        symbol=sym,
        price=100.0,
        prev_close=100.0,
        change_pct=0.0,
        high_52w=120.0,
        low_52w=80.0,
        drawdown_pct=16.67,
        timestamp=utc_now_iso(),
        source="shioaji_us",
        is_override=False,
        is_stale=False,
    )
    live.engine.broker = mock_live
    live.engine._must_queue_for_rth = lambda _s=None: False  # type: ignore[method-assign]
    live.db.save_order(
        OrderRecord(
            id="ord-r4-p12",
            broker_order_id="BRK-R4-P12",
            broker_type="shioaji_live",
            symbol="SMH",
            action="BUY",
            order_type="LMT",
            tif="DAY",
            quantity=1,
            limit_price=100.0,
            notional_usd=100.0,
            fee_usd=0.08,
            status="submitted",
            created_at=utc_now_iso(),
            updated_at=utc_now_iso(),
        )
    )

    dash_calls = 0
    wl_calls = 0
    orig_dash = live.engine.get_dashboard_snapshot
    orig_wl = live.engine.get_watchlist

    def _slow_dash():
        nonlocal dash_calls
        dash_calls += 1
        time.sleep(0.35)
        return orig_dash()

    def _slow_wl():
        nonlocal wl_calls
        wl_calls += 1
        time.sleep(0.35)
        return orig_wl()

    live.engine.get_dashboard_snapshot = _slow_dash  # type: ignore[method-assign]
    live.engine.get_watchlist = _slow_wl  # type: ignore[method-assign]

    orig = _bind_main_account_manager(main_mod, am)
    main_mod._reset_monitor_executors()
    try:
        async def _scenario():
            transport = httpx.ASGITransport(app=main_mod.app)
            async with httpx.AsyncClient(transport=transport, base_url="http://testserver") as ac:
                # 2+ devices refreshing simultaneously (8 reads at once!)
                read_tasks = [
                    asyncio.create_task(ac.get("/api/dashboard", headers={"X-Account-Id": "shioaji_live"}))
                    for _ in range(4)
                ] + [
                    asyncio.create_task(ac.get("/api/watchlist", headers={"X-Account-Id": "shioaji_live"}))
                    for _ in range(4)
                ]
                await asyncio.sleep(0.05)

                # Live spot order & Live cancel MUST STILL return 200 immediately (ZERO 503!)
                r_spot = await ac.post(
                    "/api/spot/order",
                    json={"symbol": "SMH", "action": "BUY", "order_type": "LMT", "tif": "DAY", "quantity": 2, "limit_price": 100.0},
                    headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "spot-r4-p12-001"},
                )
                r_cancel = await ac.post(
                    "/api/orders/ord-r4-p12/cancel",
                    headers={"X-Account-Id": "shioaji_live"},
                )
                assert r_spot.status_code == 200
                assert r_cancel.status_code == 200

                read_resps = await asyncio.gather(*read_tasks)
                assert all(r.status_code == 200 for r in read_resps)
                # Singleflight coalesced simultaneous identical refreshes!
                assert dash_calls == 1
                assert wl_calls == 1

        asyncio.run(_scenario())
    finally:
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r4_p2_1_compensation_blocked_by_kill_gate_restores_queued_and_resting_limit(tmp_path: Path):
    from backend.models import ManualPosition, QueuedCompensationOrder, Quote

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    live.db.save_pools(PoolAllocation(broker_cash_usd=25000.0))
    live.db.save_manual_position(
        ManualPosition(symbol="SMH", shares=20, avg_cost=100.0, total_cost_basis=2000.0)
    )
    mock_live = MockLiveBroker(live.market_data)
    place_calls: list[object] = []
    mock_live.place_order = lambda req: (place_calls.append(req) or None)  # type: ignore[method-assign]
    mock_live.get_quote = lambda sym: Quote(  # type: ignore[method-assign]
        symbol=sym,
        price=100.0,
        prev_close=100.0,
        change_pct=0.0,
        high_52w=120.0,
        low_52w=80.0,
        drawdown_pct=16.67,
        timestamp=utc_now_iso(),
        source="shioaji_us",
        is_override=False,
        is_stale=False,
    )
    live.engine.broker = mock_live
    live.engine._must_queue_for_rth = lambda _s=None: False  # type: ignore[method-assign]
    bot = live.engine.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=False,
        )
    )
    bot.total_shares = 10
    bot.avg_cost = 90.0
    bot.total_cost_basis = 900.0
    live.db.save_bot(bot)

    # Queue bot BUY, bot SELL, spot BUY, and resting_limit bot SELL!
    c_bot_buy = QueuedCompensationOrder(
        id="comp-kb-1", source="bot", bot_id=bot.id, bot_name=bot.name, symbol="SMH",
        action="BUY", leg_type="tranche", leg_index=1, quantity=5, budget_cap_usd=600.0,
        original_trigger_price=100.0, execution_mode="full_auto", reason="test", status="queued",
        created_at=utc_now_iso(),
    )
    c_spot_buy = QueuedCompensationOrder(
        id="comp-ks-1", source="spot", symbol="SMH", action="BUY", leg_type="spot", leg_index=0,
        quantity=2, budget_cap_usd=250.0, original_trigger_price=100.0, execution_mode="full_auto",
        reason="test", status="queued", created_at=utc_now_iso(),
    )
    c_rest_sell = QueuedCompensationOrder(
        id="comp-kr-1", source="bot", bot_id=bot.id, bot_name=bot.name, symbol="SMH",
        action="SELL", leg_type="tp_tier", leg_index=1, quantity=5, budget_cap_usd=0.0,
        original_trigger_price=100.0, resting_limit_price=100.0, execution_mode="full_auto",
        reason="test", status="resting_limit", created_at=utc_now_iso(),
    )
    for item in (c_bot_buy, c_spot_buy, c_rest_sell):
        live.db.save_compensation_order(item)

    # Trip kill latch right after claim_compensation_order succeeds (mid-flush!)
    orig_claim = live.db.claim_compensation_order

    def _trip_on_claim(cid: str, expected: str) -> bool:
        ok = orig_claim(cid, expected)
        if ok:
            live.engine.set_emergency_kill_latch(True)
        return ok

    live.db.claim_compensation_order = _trip_on_claim  # type: ignore[method-assign]
    evs_q = live.engine.process_compensation_queue(force_simulate_open=True)
    # Reset latch briefly so evaluate_resting_compensation_orders enters loop, then trips on claim!
    live.engine.set_emergency_kill_latch(False)
    evs_r = live.engine.evaluate_resting_compensation_orders()

    assert len(place_calls) == 0
    assert not any(e.get("event") == "compensation_executed" for e in evs_q + evs_r)
    assert live.db.get_compensation_order("comp-kb-1").status == "queued"  # type: ignore[union-attr]
    assert live.db.get_compensation_order("comp-ks-1").status == "queued"  # type: ignore[union-attr]
    # Wave 2 (A2-comp): the legacy software resting row is migrated back to `queued` (never sent here) ...
    assert live.db.get_compensation_order("comp-kr-1").status == "queued"  # type: ignore[union-attr]
    # ... and the kill gate still blocks it (and everything else) on the next flush: nothing reaches the broker
    live.engine.set_emergency_kill_latch(False)
    evs_q2 = live.engine.process_compensation_queue(force_simulate_open=True)
    assert len(place_calls) == 0
    assert not any(e.get("event") == "compensation_executed" for e in evs_q2)
    for cid in ("comp-kb-1", "comp-ks-1", "comp-kr-1"):
        assert live.db.get_compensation_order(cid).status == "queued"  # type: ignore[union-attr]


def test_opus_r4_p2_2_locked_sim_db_never_blocks_list_accounts_or_hides_live_status(tmp_path: Path):
    import threading
    import time
    import backend.main as main_mod

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    sim = am.get_account("shioaji_sim")
    release_sim = threading.Event()
    sim.db.get_settings = lambda: (release_sim.wait(timeout=10.0), AppSettings())[1]  # type: ignore[method-assign]

    orig = _bind_main_account_manager(main_mod, am)
    main_mod._reset_monitor_executors()
    main_mod._monitor_status_code["shioaji_live"] = "timeout"
    main_mod._monitor_last_errors["shioaji_live"] = "eval_bots timeout"
    try:
        client = TestClient(main_mod.app)
        t0 = time.monotonic()
        r = client.get("/api/accounts")
        elapsed = time.monotonic() - t0
        assert r.status_code == 200
        assert elapsed < 3.5, f"GET /api/accounts took {elapsed:.1f}s on locked sim DB!"
        by_id = {a["account_id"]: a for a in r.json()["accounts"]}
        assert by_id["shioaji_sim"].get("summary_error")
        assert not by_id["shioaji_live"].get("summary_error")
        assert by_id["shioaji_live"]["monitor_status"] == "timeout"
        assert "eval_bots" in by_id["shioaji_live"]["monitor_last_error"]
    finally:
        release_sim.set()
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r4_p2_3_health_flood_with_locked_sim_never_delays_live_kill_auth(tmp_path: Path):
    import asyncio
    import threading
    import time
    import httpx
    import backend.main as main_mod

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    pin_hash = main_mod._hash_pin("StrongPin88")
    am.get_account("paper").engine.apply_settings_atomic({}, pin_hash_override=pin_hash)
    s_with_pin = am.config_db.get_settings()

    sim = am.get_account("shioaji_sim")
    release_sim = threading.Event()
    sim.db.has_active_trading_state = lambda: (release_sim.wait(timeout=10.0), False)[1]  # type: ignore[method-assign]
    live = am.get_account("shioaji_live")

    orig = _bind_main_account_manager(main_mod, am)
    main_mod._reset_monitor_executors()
    main_mod._bump_global_settings_cache(s_with_pin)
    tok = main_mod._issue_device_session(s_with_pin)
    try:
        async def _scenario():
            transport = httpx.ASGITransport(app=main_mod.app)
            async with httpx.AsyncClient(transport=transport, base_url="http://testserver") as ac:
                health_tasks = [asyncio.create_task(ac.get("/api/health")) for _ in range(6)]
                await asyncio.sleep(0.05)
                t0 = time.monotonic()
                r_ka = await ac.post(
                    "/api/accounts/kill-all",
                    json={"include_paper": False},
                    headers={"X-Session-Token": tok},
                )
                elapsed = time.monotonic() - t0
                assert r_ka.status_code == 200
                assert elapsed < 0.8, f"Kill-all delayed {elapsed:.2f}s by health polls!"
                assert live.engine._emergency_kill_latch is True
                release_sim.set()
                await asyncio.gather(*health_tasks, return_exceptions=True)

        asyncio.run(_scenario())
    finally:
        release_sim.set()
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r4_p2_4_corrupt_bot_row_skipped_and_alerted_without_stopping_healthy_live_bots(
    tmp_path: Path,
):
    import asyncio
    import backend.main as main_mod
    from backend.models import Quote

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    mock_live = MockLiveBroker(live.market_data)
    mock_live.get_quote = lambda sym: Quote(  # type: ignore[method-assign]
        symbol=sym,
        price=100.0,
        prev_close=100.0,
        change_pct=0.0,
        high_52w=120.0,
        low_52w=80.0,
        drawdown_pct=16.67,
        timestamp=utc_now_iso(),
        source="shioaji_us",
        is_override=False,
        is_stale=False,
    )
    live.engine.broker = mock_live
    healthy_bot = live.engine.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=5000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=False,
        )
    )
    # Insert corrupt bot row directly (MUST NOT be overwritten or deleted!)
    with live.db._tx() as conn:
        conn.execute(
            "INSERT INTO bots(id, symbol, status, data, created_at, updated_at) VALUES ('corrupt-bot-1', 'NVDA', 'holding', '{broken', ?, ?)",
            (utc_now_iso(), utc_now_iso()),
        )
    am._recovered_accounts.add("shioaji_live")

    eval_ids: list[str] = []
    orig_eval_bot = live.engine.evaluate_bot

    def _track_eval(b):
        eval_ids.append(b.id)
        return orig_eval_bot(b)

    live.engine.evaluate_bot = _track_eval  # type: ignore[method-assign]
    live.engine.process_compensation_queue = lambda _s=False: []  # type: ignore[method-assign]

    alert_events: list[dict] = []
    orig = _bind_main_account_manager(main_mod, am)
    orig_tg_ev = main_mod.enqueue_telegram_events
    main_mod._reset_monitor_executors()
    main_mod.enqueue_telegram_events = lambda evs, **_kw: alert_events.extend(evs)  # type: ignore[assignment]
    try:
        asyncio.run(main_mod._run_account_monitor_tick("shioaji_live"))
        asyncio.run(main_mod._run_account_monitor_tick("shioaji_live"))
        # Healthy bot evaluated on BOTH ticks despite corrupt sibling row!
        assert eval_ids.count(healthy_bot.id) == 2
        # Corrupt bot row left INTACT on disk (may hold real shares!)
        with live.db._tx() as conn:
            raw_row = conn.execute("SELECT data FROM bots WHERE id = 'corrupt-bot-1'").fetchone()
            assert raw_row is not None and raw_row["data"] == "{broken"
        # Corrupt bot alert emitted once
        corrupt_alerts = [e for e in alert_events if e.get("event") == "corrupt_bot_row_detected"]
        assert len(corrupt_alerts) == 1
        # Live dashboard still returns 200 with healthy bot!
        client = TestClient(main_mod.app)
        r_dash = client.get("/api/dashboard", headers={"X-Account-Id": "shioaji_live"})
        assert r_dash.status_code == 200
        assert any(b["id"] == healthy_bot.id for b in r_dash.json()["bots"])
    finally:
        main_mod.enqueue_telegram_events = orig_tg_ev  # type: ignore[assignment]
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r4_p2_5_versioned_settings_cache_blocks_stale_pre_pin_rotation_read(tmp_path: Path):
    import backend.main as main_mod

    old_hash = main_mod._hash_pin("OldPin1234")
    new_hash = main_mod._hash_pin("NewPin9876")
    old_settings = AppSettings(access_pin_hash=old_hash)
    new_settings = AppSettings(access_pin_hash=new_hash)

    main_mod._bump_global_settings_cache(old_settings)
    # Slow monitor snapshots version BEFORE PIN rotation
    stale_ver = main_mod._get_global_settings_cache_version()
    # User rotates PIN -> authoritative cache bump!
    main_mod._bump_global_settings_cache(new_settings)
    # Slow monitor finishes reading old_settings and tries to populate cache
    res = main_mod._cache_global_settings(old_settings, expected_version=stale_ver)
    assert res.access_pin_hash == new_hash
    cached = main_mod._get_cached_global_settings_fast()
    assert cached is not None and cached.access_pin_hash == new_hash


# ---------------------------------------------------------------------------
# Claude Opus 5.5 Multi-Account Round 5 Regression Tests (P1-1..P1-2, P2-1..P2-4)
# ---------------------------------------------------------------------------


def test_opus_r5_p1_1_rejected_and_pending_submit_idempotent_replays_never_return_filled(tmp_path: Path):
    import backend.main as main_mod
    from backend.brokers.base import BrokerOrderResult
    from backend.models import Quote

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    mock_live = MockLiveBroker(live.market_data)
    mock_live.get_quote = lambda sym: Quote(  # type: ignore[method-assign]
        symbol=sym,
        price=100.0,
        prev_close=100.0,
        change_pct=0.0,
        high_52w=120.0,
        low_52w=80.0,
        drawdown_pct=16.67,
        timestamp=utc_now_iso(),
        source="shioaji_us",
        is_override=False,
        is_stale=False,
    )
    live.engine.broker = mock_live
    live.engine._must_queue_for_rth = lambda _s=None: False  # type: ignore[method-assign]
    pools = live.db.get_pools()
    pools.broker_cash_usd = 50000.0
    live.db.save_pools(pools)

    place_count = 0
    mode = {"behavior": "reject"}

    def _mock_place(req):
        nonlocal place_count
        place_count += 1
        if mode["behavior"] == "reject":
            return BrokerOrderResult(
                broker_order_id="",
                status="rejected",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message="券商拒單：額度不足",
            )
        return BrokerOrderResult(
            broker_order_id=f"LIVE-OK-{place_count}",
            status="submitted",
            fill_price=None,
            notional_usd=req.quantity * req.limit_price,
            fee_usd=1.0,
            message="submitted",
        )

    mock_live.place_order = _mock_place  # type: ignore[method-assign]

    bot = live.engine.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=5000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=False,
        )
    )

    orig = _bind_main_account_manager(main_mod, am)
    main_mod._reset_monitor_executors()
    try:
        client = TestClient(main_mod.app, raise_server_exceptions=False)

        # Case 1: Spot order rejected by broker -> 1st returns 400; retry with SAME key MUST return 400 (NEVER 200 filled!)
        r1 = client.post(
            "/api/spot/order",
            json={
                "symbol": "SMH",
                "action": "BUY",
                "order_type": "LMT",
                "tif": "DAY",
                "quantity": 1,
                "limit_price": 100.0,
            },
            headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "spot-r5-rej-0001"},
        )
        assert r1.status_code == 400
        assert r1.headers.get("X-Order-Outcome") != "unknown"
        assert place_count == 1

        r1_retry = client.post(
            "/api/spot/order",
            json={
                "symbol": "SMH",
                "action": "BUY",
                "order_type": "LMT",
                "tif": "DAY",
                "quantity": 1,
                "limit_price": 100.0,
            },
            headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "spot-r5-rej-0001"},
        )
        assert r1_retry.status_code == 400
        assert place_count == 1  # Same key did not re-send!

        # Case 2: Order sent to broker, then DB write failed leaving `pending_submit` -> retry with SAME key returns 400 unknown!
        mode["behavior"] = "submit"
        orig_save_order = live.db.save_order
        save_calls = {"n": 0}

        def _fail_second_save(ord_obj):
            save_calls["n"] += 1
            if save_calls["n"] == 2:
                raise RuntimeError("disk full after broker submit")
            return orig_save_order(ord_obj)

        live.db.save_order = _fail_second_save  # type: ignore[method-assign]
        r2 = client.post(
            "/api/spot/order",
            json={
                "symbol": "SMH",
                "action": "BUY",
                "order_type": "LMT",
                "tif": "DAY",
                "quantity": 1,
                "limit_price": 100.0,
            },
            headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "spot-r5-pend-0002"},
        )
        live.db.save_order = orig_save_order  # type: ignore[method-assign]
        assert r2.status_code == 500
        assert place_count == 2

        r2_retry = client.post(
            "/api/spot/order",
            json={
                "symbol": "SMH",
                "action": "BUY",
                "order_type": "LMT",
                "tif": "DAY",
                "quantity": 1,
                "limit_price": 100.0,
            },
            headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "spot-r5-pend-0002"},
        )
        assert r2_retry.status_code == 400
        assert r2_retry.headers.get("X-Order-Outcome") == "unknown"
        assert "不明" in r2_retry.json()["detail"]
        assert place_count == 2  # Broker NOT called again!

        # Case 3: Bot manual order rejected once -> 400 (definite reject), same key returns 400, NEW key calls broker & succeeds!
        mode["behavior"] = "reject"
        r3 = client.post(
            f"/api/bots/{bot.id}/manual-order",
            json={"action": "BUY", "quantity": 1},
            headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "man-r5-rej-0001"},
        )
        assert r3.status_code == 400
        assert r3.headers.get("X-Order-Outcome") != "unknown"
        assert live.db.get_idempotency_result("man-r5-rej-0001") is None  # Rejection not cached in kv_store
        assert place_count == 3

        mode["behavior"] = "submit"
        r3_new = client.post(
            f"/api/bots/{bot.id}/manual-order",
            json={"action": "BUY", "quantity": 1},
            headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "man-r5-new-0002"},
        )
        assert r3_new.status_code == 200
        assert r3_new.json()["order"]["status"] == "submitted"
        assert place_count == 4
    finally:
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r5_p1_2_timed_out_pause_and_withdraw_abort_and_explicit_paused_is_idempotent(
    tmp_path: Path,
):
    import asyncio
    import threading
    import time
    import httpx
    import backend.main as main_mod
    from backend.models import OrderRecord, Quote

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    mock_live = MockLiveBroker(live.market_data)
    mock_live.get_quote = lambda sym: Quote(  # type: ignore[method-assign]
        symbol=sym,
        price=100.0,
        prev_close=100.0,
        change_pct=0.0,
        high_52w=120.0,
        low_52w=80.0,
        drawdown_pct=16.67,
        timestamp=utc_now_iso(),
        source="shioaji_us",
        is_override=False,
        is_stale=False,
    )
    live.engine.broker = mock_live
    pools = live.db.get_pools()
    pools.broker_cash_usd = 10000.0
    pools.skimmed_cash_pool_usd = 1000.0
    live.db.save_pools(pools)

    bot = live.engine.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=5000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=False,
        )
    )
    # Create a needs_review order to verify mark_filled requires X-Idempotency-Key
    rev_ord = OrderRecord(
        id="ord-r5-rev-1",
        broker_order_id="",
        broker_type="shioaji_live",
        bot_id=None,
        bot_name="手動現股交易",
        leg_type="spot",
        leg_index=0,
        symbol="SMH",
        action="BUY",
        order_type="LMT",
        tif="DAY",
        quantity=2,
        limit_price=100.0,
        notional_usd=200.0,
        fee_usd=1.0,
        status="needs_review",
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    live.db.save_order(rev_ord)

    orig = _bind_main_account_manager(main_mod, am)
    orig_timeout = main_mod._HTTP_STEP_TIMEOUT_SEC
    main_mod._HTTP_STEP_TIMEOUT_SEC = 0.2
    main_mod._reset_monitor_executors()
    try:
        # 1) Hold _engine_lock -> fire 2 pauses AND 2 withdrawals -> ALL 4 return 504 -> release lock -> ZERO late mutations!
        lock_acquired = threading.Event()
        release_lock = threading.Event()

        def _hold_lock():
            with live.engine._engine_lock:
                lock_acquired.set()
                release_lock.wait(timeout=5.0)

        t_hold = threading.Thread(target=_hold_lock, daemon=True)
        t_hold.start()
        assert lock_acquired.wait(timeout=2.0)

        async def _fire_while_busy():
            transport = httpx.ASGITransport(app=main_mod.app)
            async with httpx.AsyncClient(transport=transport, base_url="http://testserver") as ac:
                r_p1, r_p2, r_w1, r_w2 = await asyncio.gather(
                    ac.post(
                        f"/api/bots/{bot.id}/toggle",
                        json={"paused": True},
                        headers={"X-Account-Id": "shioaji_live"},
                    ),
                    ac.post(
                        f"/api/bots/{bot.id}/toggle",
                        json={"paused": True},
                        headers={"X-Account-Id": "shioaji_live"},
                    ),
                    ac.post(
                        "/api/pools/withdraw-skimmed",
                        json={"amount_usd": 300.0, "destination": "external"},
                        headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "wd-r5-busy-0001"},
                    ),
                    ac.post(
                        "/api/pools/withdraw-skimmed",
                        json={"amount_usd": 300.0, "destination": "external"},
                        headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "wd-r5-busy-0002"},
                    ),
                )
                return r_p1, r_p2, r_w1, r_w2

        rp1, rp2, rw1, rw2 = asyncio.run(_fire_while_busy())
        assert rp1.status_code == 504 and rp2.status_code == 504
        assert rw1.status_code == 504 and rw2.status_code == 504

        release_lock.set()
        t_hold.join(timeout=2.0)
        time.sleep(0.15)  # Allow any uncancelled workers to drain

        # ZERO late executions: bot STILL not paused, skimmed pool STILL $1,000!
        assert live.db.get_bot(bot.id).is_paused is False  # type: ignore[union-attr]
        assert live.db.get_pools().skimmed_cash_pool_usd == 1000.0

        # 2) Explicit paused=True called TWICE is idempotent (stays paused!), paused=False resumes!
        main_mod._HTTP_STEP_TIMEOUT_SEC = 5.0
        client = TestClient(main_mod.app)
        t1 = client.post(
            f"/api/bots/{bot.id}/toggle",
            json={"paused": True},
            headers={"X-Account-Id": "shioaji_live"},
        )
        t2 = client.post(
            f"/api/bots/{bot.id}/toggle",
            json={"paused": True},
            headers={"X-Account-Id": "shioaji_live"},
        )
        assert t1.status_code == 200 and t2.status_code == 200
        assert t2.json()["status"] == "paused" and t2.json()["is_paused"] is True
        t3 = client.post(
            f"/api/bots/{bot.id}/toggle",
            json={"paused": False},
            headers={"X-Account-Id": "shioaji_live"},
        )
        assert t3.status_code == 200 and t3.json()["is_paused"] is False

        # 3) Withdraw without X-Idempotency-Key -> 428; repeated with SAME key -> deducted ONCE!
        r_no_key = client.post(
            "/api/pools/withdraw-skimmed",
            json={"amount_usd": 300.0, "destination": "external"},
            headers={"X-Account-Id": "shioaji_live"},
        )
        assert r_no_key.status_code == 428
        r_ok1 = client.post(
            "/api/pools/withdraw-skimmed",
            json={"amount_usd": 300.0, "destination": "external"},
            headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "wd-r5-dedup-0001"},
        )
        r_ok2 = client.post(
            "/api/pools/withdraw-skimmed",
            json={"amount_usd": 300.0, "destination": "external"},
            headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "wd-r5-dedup-0001"},
        )
        assert r_ok1.status_code == 200 and r_ok2.status_code == 200
        assert live.db.get_pools().skimmed_cash_pool_usd == 700.0

        # 4) resolve-review mark_filled requires X-Idempotency-Key (428 without), replays cleanly with same key!
        r_mf_no_key = client.post(
            f"/api/orders/{rev_ord.id}/resolve-review",
            json={"action": "mark_filled", "fill_price": 100.0, "filled_quantity": 2},
            headers={"X-Account-Id": "shioaji_live"},
        )
        assert r_mf_no_key.status_code == 428
        r_mf1 = client.post(
            f"/api/orders/{rev_ord.id}/resolve-review",
            json={"action": "mark_filled", "fill_price": 100.0, "filled_quantity": 2},
            headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "res-r5-fill-0001"},
        )
        r_mf2 = client.post(
            f"/api/orders/{rev_ord.id}/resolve-review",
            json={"action": "mark_filled", "fill_price": 100.0, "filled_quantity": 2},
            headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "res-r5-fill-0001"},
        )
        assert r_mf1.status_code == 200 and r_mf2.status_code == 200
        assert r_mf2.json().get("idempotent_replay") is True
        assert live.db.get_manual_position("SMH").shares == 2  # type: ignore[union-attr]
    finally:
        main_mod._HTTP_STEP_TIMEOUT_SEC = orig_timeout
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r5_p2_1_post_mutation_refresh_never_coalesces_with_stale_pre_mutation_read(
    tmp_path: Path,
):
    import asyncio
    import threading
    import httpx
    import backend.main as main_mod

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    paper = am.get_account("paper")
    paper.market_data.set_override("SMH", 100.0)
    bot = paper.engine.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=5000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=False,
        )
    )

    orig_snap = paper.engine.get_dashboard_snapshot
    first_entered = threading.Event()
    release_first = threading.Event()
    call_counter = {"n": 0}
    counter_lock = threading.Lock()

    def _slow_first_snap():
        with counter_lock:
            call_counter["n"] += 1
            idx = call_counter["n"]
        snap = orig_snap()
        if idx == 1:
            first_entered.set()
            release_first.wait(timeout=5.0)
        return snap

    paper.engine.get_dashboard_snapshot = _slow_first_snap  # type: ignore[method-assign]

    orig = _bind_main_account_manager(main_mod, am)
    main_mod._reset_monitor_executors()
    try:
        async def _scenario():
            transport = httpx.ASGITransport(app=main_mod.app)
            async with httpx.AsyncClient(transport=transport, base_url="http://testserver") as ac:
                # 1) Start pre-mutation dashboard read (reads `monitoring` then pauses before returning)
                stale_task = asyncio.create_task(
                    ac.get("/api/dashboard", headers={"X-Account-Id": "paper"})
                )
                assert await asyncio.to_thread(first_entered.wait, 2.0)

                # 2) Toggle bot to paused while stale read is still in-flight
                r_tog = await ac.post(
                    f"/api/bots/{bot.id}/toggle",
                    json={"paused": True},
                    headers={"X-Account-Id": "paper"},
                )
                assert r_tog.status_code == 200 and r_tog.json()["status"] == "paused"

                # 3) Immediately request post-mutation refresh BEFORE stale_task finishes!
                r_fresh = await ac.get("/api/dashboard", headers={"X-Account-Id": "paper"})
                assert r_fresh.status_code == 200
                fresh_bot = next(b for b in r_fresh.json()["bots"] if b["id"] == bot.id)
                assert fresh_bot["status"] == "paused", "Post-mutation read coalesced onto stale read!"

                release_first.set()
                r_stale = await stale_task
                assert r_stale.status_code == 200

        asyncio.run(_scenario())
    finally:
        release_first.set()
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r5_p2_2_cors_preflight_allows_x_idempotency_key_header(tmp_path: Path):
    import backend.main as main_mod

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    # Enable PIN to verify real production behavior: CORS preflight MUST succeed (200) without PIN header!
    pin_hash = main_mod._hash_pin("StrongPin88")
    am.get_account("paper").engine.apply_settings_atomic({}, pin_hash_override=pin_hash)
    orig = _bind_main_account_manager(main_mod, am)
    main_mod._bump_global_settings_cache(am.config_db.get_settings())
    try:
        client = TestClient(main_mod.app)
        for origin in ("http://localhost:5173", "capacitor://localhost"):
            r = client.options(
                "/api/spot/order",
                headers={
                    "Origin": origin,
                    "Access-Control-Request-Method": "POST",
                    "Access-Control-Request-Headers": "content-type, x-account-id, x-idempotency-key",
                },
            )
            assert r.status_code == 200, f"CORS preflight failed for {origin}: {r.status_code} {r.text}"
            allow_hdrs = r.headers.get("access-control-allow-headers", "").lower()
            assert "x-idempotency-key" in allow_hdrs
        # Unauthenticated GET /api/accounts MUST still return 401 when PIN is enabled!
        assert client.get("/api/accounts").status_code == 401
    finally:
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


def test_opus_r5_p2_3_timed_out_compensation_flush_restores_queued_never_failed(tmp_path: Path):
    import threading
    import backend.main as main_mod
    from backend.engine.strategy_engine import MutationCancelledError, run_with_mutation_context
    from backend.models import QueuedCompensationOrder, Quote

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    mock_live = MockLiveBroker(live.market_data)
    mock_live.get_quote = lambda sym: Quote(  # type: ignore[method-assign]
        symbol=sym,
        price=100.0,
        prev_close=100.0,
        change_pct=0.0,
        high_52w=120.0,
        low_52w=80.0,
        drawdown_pct=16.67,
        timestamp=utc_now_iso(),
        source="shioaji_us",
        is_override=False,
        is_stale=False,
    )
    place_calls: list = []
    mock_live.place_order = lambda req: place_calls.append(req)  # type: ignore[method-assign]
    live.engine.broker = mock_live
    pools = live.db.get_pools()
    pools.broker_cash_usd = 50000.0
    live.db.save_pools(pools)

    live.db.save_compensation_order(
        QueuedCompensationOrder(
            id="comp-r5-q1",
            source="spot",
            bot_name="手動現股交易",
            symbol="SMH",
            action="BUY",
            order_type="LMT",
            leg_type="spot",
            leg_index=0,
            quantity=2,
            budget_cap_usd=500.0,
            original_trigger_price=100.0,
            reason="R5 timeout test",
            status="queued",
            created_at=utc_now_iso(),
        )
    )
    live.db.save_compensation_order(
        QueuedCompensationOrder(
            id="comp-r5-r1",
            source="spot",
            bot_name="手動現股交易",
            symbol="SMH",
            action="SELL",
            order_type="LMT",
            leg_type="spot",
            leg_index=0,
            quantity=1,
            original_trigger_price=100.0,
            resting_limit_price=100.0,
            reason="R5 resting timeout test",
            status="resting_limit",
            created_at=utc_now_iso(),
        )
    )
    # Give manual position for resting sell
    from backend.models import ManualPosition

    live.db.save_manual_position(
        ManualPosition(symbol="SMH", shares=5, avg_cost=90.0, total_cost_basis=450.0, updated_at=utc_now_iso())
    )

    # Cancel right after claim_compensation_order succeeds (mid-flush timeout!)
    cancel_evt = threading.Event()
    orig_claim = live.db.claim_compensation_order

    def _cancel_on_claim(cid: str, expected: str) -> bool:
        ok = orig_claim(cid, expected)
        if ok:
            cancel_evt.set()
        return ok

    live.db.claim_compensation_order = _cancel_on_claim  # type: ignore[method-assign]

    with pytest.raises(MutationCancelledError):
        run_with_mutation_context(
            cancel_evt, None, None, live.engine.process_compensation_queue, True
        )
    comp_q = live.db.get_compensation_order("comp-r5-q1")
    assert comp_q is not None and comp_q.status == "queued" and comp_q.resolved_at is None
    assert len(place_calls) == 0

    # Wave 2 (A2-comp): the legacy software resting row is migrated back to `queued` (no claim, no send) ...
    cancel_evt.clear()
    live.engine.evaluate_resting_compensation_orders()
    assert live.db.get_compensation_order("comp-r5-r1").status == "queued"  # type: ignore[union-attr]
    # ... and a timed-out flush that claims it restores it to `queued`, never `failed`, never sent
    live.db.save_compensation_order(
        live.db.get_compensation_order("comp-r5-q1").model_copy(update={"status": "cancelled_user"})  # type: ignore[union-attr]
    )
    with pytest.raises(MutationCancelledError):
        run_with_mutation_context(
            cancel_evt, None, None, live.engine.process_compensation_queue, True
        )
    comp_r = live.db.get_compensation_order("comp-r5-r1")
    assert comp_r is not None and comp_r.status == "queued" and comp_r.resolved_at is None
    assert len(place_calls) == 0


def test_opus_r5_p2_4_locked_db_account_list_polling_never_leaks_threads(tmp_path: Path):
    import threading
    import time

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    sim = am.get_account("shioaji_sim")
    orig_get_settings = sim.db.get_settings
    release_sim = threading.Event()
    sim_entered = threading.Event()

    def _blocked_settings():
        sim_entered.set()
        release_sim.wait(timeout=10.0)
        return orig_get_settings()

    sim.db.get_settings = _blocked_settings  # type: ignore[method-assign]
    try:
        # First poll warms up the 4 long-lived 1-worker summary executors; sim blocks
        res1 = am.list_accounts_summary(per_account_timeout_sec=0.12)
        assert sim_entered.wait(timeout=1.0)
        by_id1 = {a["account_id"]: a for a in res1}
        assert by_id1["shioaji_sim"].get("summary_error")
        assert not by_id1["shioaji_live"].get("summary_error")

        threads_after_first = threading.active_count()

        # 6 more polls while sim DB stays locked MUST NOT spawn any new threads!
        for _ in range(6):
            res_n = am.list_accounts_summary(per_account_timeout_sec=0.12)
            by_id_n = {a["account_id"]: a for a in res_n}
            assert by_id_n["shioaji_sim"].get("summary_error")
            assert not by_id_n["shioaji_live"].get("summary_error")

        threads_after_polls = threading.active_count()
        assert threads_after_polls <= threads_after_first, (
            f"Summary polling leaked threads: {threads_after_first} -> {threads_after_polls}"
        )

        # Once sim DB lock releases, sim recovers cleanly on the next poll!
        release_sim.set()
        time.sleep(0.15)
        res_rec = am.list_accounts_summary(per_account_timeout_sec=1.0)
        by_id_rec = {a["account_id"]: a for a in res_rec}
        assert not by_id_rec["shioaji_sim"].get("summary_error")
    finally:
        release_sim.set()
        am.shutdown()


# ---------------------------------------------------------------------------
# Claude Opus 5.5 Multi-Account Round 6 Regression Tests (P1-1, P2-1)
# ---------------------------------------------------------------------------


def test_opus_r6_p1_1_compensation_kill_plus_post_submit_db_failure_never_sends_duplicate_order(
    tmp_path: Path,
):
    from backend.brokers.base import BrokerOrderResult
    from backend.models import QueuedCompensationOrder, Quote

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    mock_live = MockLiveBroker(live.market_data)
    mock_live.get_quote = lambda sym: Quote(  # type: ignore[method-assign]
        symbol=sym,
        price=100.0,
        prev_close=100.0,
        change_pct=0.0,
        high_52w=120.0,
        low_52w=80.0,
        drawdown_pct=16.67,
        timestamp=utc_now_iso(),
        source="shioaji_us",
        is_override=False,
        is_stale=False,
    )
    live.engine.broker = mock_live
    pools = live.db.get_pools()
    pools.broker_cash_usd = 50000.0
    live.db.save_pools(pools)

    sent_a: list = []

    def _place_and_kill_a(req):
        sent_a.append(req)
        # Operator presses kill WHILE broker submit is in flight!
        live.engine.set_emergency_kill_latch(True)
        return BrokerOrderResult(
            broker_order_id=f"LIVE-A-{len(sent_a)}",
            status="submitted",
            fill_price=None,
            notional_usd=req.quantity * req.limit_price,
            fee_usd=1.0,
            message="submitted",
        )

    mock_live.place_order = _place_and_kill_a  # type: ignore[method-assign]

    # Scenario A: Post-submit `save_order` fails while kill is active!
    live.db.save_compensation_order(
        QueuedCompensationOrder(
            id="comp-r6-ordfail",
            source="spot",
            bot_name="手動現股交易",
            symbol="SMH",
            action="BUY",
            order_type="LMT",
            leg_type="spot",
            leg_index=0,
            quantity=5,
            budget_cap_usd=1000.0,
            original_trigger_price=100.0,
            reason="R6 order write fail + kill",
            status="queued",
            created_at=utc_now_iso(),
        )
    )
    orig_save_order = live.db.save_order
    save_ord_calls = {"n": 0}

    def _fail_post_submit_order_save(ord_obj):
        save_ord_calls["n"] += 1
        if save_ord_calls["n"] == 2:
            raise RuntimeError("disk write failed on order record")
        return orig_save_order(ord_obj)

    live.db.save_order = _fail_post_submit_order_save  # type: ignore[method-assign]
    live.engine.process_compensation_queue(force_simulate_open=True)
    live.db.save_order = orig_save_order  # type: ignore[method-assign]

    comp_a = live.db.get_compensation_order("comp-r6-ordfail")
    assert comp_a is not None and comp_a.status != "queued"
    assert len(sent_a) == 1

    # Release kill & re-run flush (AND even if row were forcibly reset to queued -> STILL 0 new orders!)
    live.engine.set_emergency_kill_latch(False)
    live.engine.process_compensation_queue(force_simulate_open=True)
    assert len(sent_a) == 1
    comp_a.status = "queued"
    live.db.save_compensation_order(comp_a)
    live.engine.process_compensation_queue(force_simulate_open=True)
    assert len(sent_a) == 1
    assert live.db.get_compensation_order("comp-r6-ordfail").status != "queued"  # type: ignore[union-attr]

    # Scenario B: Post-submit `save_compensation_order` fails while kill is active!
    sent_b: list = []

    def _place_and_kill_b(req):
        sent_b.append(req)
        live.engine.set_emergency_kill_latch(True)
        return BrokerOrderResult(
            broker_order_id=f"LIVE-B-{len(sent_b)}",
            status="submitted",
            fill_price=None,
            notional_usd=req.quantity * req.limit_price,
            fee_usd=1.0,
            message="submitted",
        )

    mock_live.place_order = _place_and_kill_b  # type: ignore[method-assign]
    live.db.save_compensation_order(
        QueuedCompensationOrder(
            id="comp-r6-compfail",
            source="spot",
            bot_name="手動現股交易",
            symbol="SMH",
            action="BUY",
            order_type="LMT",
            leg_type="spot",
            leg_index=0,
            quantity=5,
            budget_cap_usd=1000.0,
            original_trigger_price=100.0,
            reason="R6 comp write fail + kill",
            status="queued",
            created_at=utc_now_iso(),
        )
    )
    orig_save_comp = live.db.save_compensation_order
    comp_save_calls = {"n": 0}

    def _fail_first_comp_save(c_obj):
        if c_obj.id == "comp-r6-compfail":
            comp_save_calls["n"] += 1
            if comp_save_calls["n"] == 1:
                raise RuntimeError("disk write failed on compensation record")
        return orig_save_comp(c_obj)

    live.db.save_compensation_order = _fail_first_comp_save  # type: ignore[method-assign]
    live.engine.process_compensation_queue(force_simulate_open=True)
    live.db.save_compensation_order = orig_save_comp  # type: ignore[method-assign]

    comp_b = live.db.get_compensation_order("comp-r6-compfail")
    assert comp_b is not None and comp_b.status == "executed"
    assert len(sent_b) == 1

    # Release kill & re-run flush -> STILL only 1 order sent!
    live.engine.set_emergency_kill_latch(False)
    live.engine.process_compensation_queue(force_simulate_open=True)
    assert len(sent_b) == 1


def test_opus_r6_p2_1_timed_out_broker_sync_flush_and_manual_order_deliver_late_alerts(
    tmp_path: Path,
):
    import threading
    import time
    import backend.main as main_mod

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    release_sync = threading.Event()
    release_flush = threading.Event()
    release_manual = threading.Event()

    def _slow_sync():
        release_sync.wait(timeout=5.0)
        return [{"event": "order_filled", "order": {"symbol": "SMH", "action": "BUY", "quantity": 2}}]

    def _slow_flush(_sim=False):
        release_flush.wait(timeout=5.0)
        return [{"event": "compensation_executed", "item": {"symbol": "SMH"}}]

    def _slow_manual(_bot_id, _action, _qty=None, _idem=None):
        release_manual.wait(timeout=5.0)
        return {"event": "order_filled", "order": {"symbol": "SMH", "action": "SELL", "quantity": 1}}

    live.engine.sync_broker_orders = _slow_sync  # type: ignore[method-assign]
    live.engine.reconcile_positions = lambda: {"status": "ok"}  # type: ignore[method-assign]
    live.engine.process_compensation_queue = _slow_flush  # type: ignore[method-assign]
    live.engine.place_manual_bot_order = _slow_manual  # type: ignore[method-assign]

    delivered: list[dict] = []
    orig = _bind_main_account_manager(main_mod, am)
    orig_timeout = main_mod._HTTP_STEP_TIMEOUT_SEC
    orig_tg = main_mod.enqueue_telegram_events
    main_mod._HTTP_STEP_TIMEOUT_SEC = 0.15
    main_mod._reset_monitor_executors()
    main_mod.enqueue_telegram_events = lambda evs, **_kw: delivered.extend(evs)  # type: ignore[assignment]
    try:
        client = TestClient(main_mod.app)

        # 1) /api/broker/sync times out -> 504 -> finishes later -> late fill alert delivered!
        r_sync = client.post("/api/broker/sync", headers={"X-Account-Id": "shioaji_live"})
        assert r_sync.status_code == 504
        release_sync.set()
        deadline = time.monotonic() + 2.0
        while not any(e.get("event") == "order_filled" for e in delivered) and time.monotonic() < deadline:
            time.sleep(0.03)
        assert any(e.get("event") == "order_filled" for e in delivered)

        # 2) /api/compensation/flush times out -> 504 -> finishes later -> late compensation alert delivered!
        r_fl = client.post("/api/compensation/flush", headers={"X-Account-Id": "shioaji_live"})
        assert r_fl.status_code == 504
        release_flush.set()
        deadline = time.monotonic() + 2.0
        while not any(e.get("event") == "compensation_executed" for e in delivered) and time.monotonic() < deadline:
            time.sleep(0.03)
        assert any(e.get("event") == "compensation_executed" for e in delivered)

        # 3) /api/bots/{id}/manual-order times out -> 504 -> finishes later -> late fill alert delivered!
        r_man = client.post(
            "/api/bots/bot-late-1/manual-order",
            json={"action": "SELL"},
            headers={"X-Account-Id": "shioaji_live", "X-Idempotency-Key": "manual-late-0001"},
        )
        assert r_man.status_code == 504
        release_manual.set()
        deadline = time.monotonic() + 2.0
        while sum(1 for e in delivered if e.get("event") == "order_filled") < 2 and time.monotonic() < deadline:
            time.sleep(0.03)
        assert sum(1 for e in delivered if e.get("event") == "order_filled") == 2
    finally:
        release_sync.set()
        release_flush.set()
        release_manual.set()
        main_mod.enqueue_telegram_events = orig_tg  # type: ignore[assignment]
        main_mod._HTTP_STEP_TIMEOUT_SEC = orig_timeout
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


# ---------------------------------------------------------------------------
# Claude Opus 5.5 Multi-Account Round 7 Regression Test (P1-1)
# ---------------------------------------------------------------------------


def test_opus_r7_p1_1_stuck_processing_compensation_self_heals_and_executes_trailing_stop(
    tmp_path: Path,
):
    import sqlite3
    from backend.brokers.base import BrokerOrderResult
    from backend.models import QueuedCompensationOrder, Quote

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    mock_live = MockLiveBroker(live.market_data)
    mock_live.get_quote = lambda sym: Quote(  # type: ignore[method-assign]
        symbol=sym,
        price=110.0,
        prev_close=115.0,
        change_pct=-4.35,
        high_52w=130.0,
        low_52w=90.0,
        drawdown_pct=15.38,
        timestamp=utc_now_iso(),
        source="shioaji_us",
        is_override=False,
        is_stale=False,
    )
    sent_sells: list = []

    def _mock_place(req):
        sent_sells.append(req)
        return BrokerOrderResult(
            broker_order_id=f"LIVE-TS-{len(sent_sells)}",
            status="submitted",
            fill_price=None,
            notional_usd=req.quantity * req.limit_price,
            fee_usd=1.0,
            message="submitted",
        )

    mock_live.place_order = _mock_place  # type: ignore[method-assign]
    live.engine.broker = mock_live

    bot = live.engine.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=5000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=False,
        )
    )
    # Give bot 20 shares with Tier 3 trailing stop armed!
    bot.total_shares = 20
    bot.avg_cost = 100.0
    bot.trailing_armed = True
    bot.trailing_high_price = 125.0
    bot.status = "trailing"
    for tp in bot.tp_tiers:
        if tp.tier == 3:
            tp.status = "armed"
    live.db.save_bot(bot)

    # Case A: Transient `database is locked` on FIRST `get_bot` after `claim_compensation_order`
    live.db.save_compensation_order(
        QueuedCompensationOrder(
            id="comp-r7-ts-a",
            source="bot",
            bot_id=bot.id,
            bot_name=bot.name,
            symbol="SMH",
            action="SELL",
            order_type="LMT",
            leg_type="tp_tier",
            leg_index=3,
            is_trailing_stop=True,
            execution_mode="full_auto",
            quantity=20,
            original_trigger_price=112.0,
            reason="Tier 3 trailing stop exit",
            status="queued",
            created_at=utc_now_iso(),
        )
    )
    orig_get_bot = live.db.get_bot
    orig_claim = live.db.claim_compensation_order
    claimed_a = {"flag": False, "failed_once": False}

    def _claim_a(cid: str, expected: str) -> bool:
        ok = orig_claim(cid, expected)
        if ok and cid == "comp-r7-ts-a":
            claimed_a["flag"] = True
        return ok

    def _get_bot_fail_once(bid: str):
        if claimed_a["flag"] and not claimed_a["failed_once"]:
            claimed_a["failed_once"] = True
            raise sqlite3.OperationalError("database is locked")
        return orig_get_bot(bid)

    live.db.claim_compensation_order = _claim_a  # type: ignore[method-assign]
    live.db.get_bot = _get_bot_fail_once  # type: ignore[method-assign]

    # Tick 1 hits transient DB lock after claim -> restores to `queued` (never stuck in `processing` or `failed`!)
    live.engine.process_compensation_queue(force_simulate_open=True)
    live.db.claim_compensation_order = orig_claim  # type: ignore[method-assign]
    live.db.get_bot = orig_get_bot  # type: ignore[method-assign]
    c_a_after_t1 = live.db.get_compensation_order("comp-r7-ts-a")
    assert c_a_after_t1 is not None and c_a_after_t1.status == "queued"
    assert len(sent_sells) == 0

    # Tick 2 executes trailing stop SELL 20 cleanly!
    live.engine.process_compensation_queue(force_simulate_open=True)
    c_a_after_t2 = live.db.get_compensation_order("comp-r7-ts-a")
    assert c_a_after_t2 is not None and c_a_after_t2.status == "executed"
    assert len(sent_sells) == 1 and sent_sells[0].action == "SELL" and sent_sells[0].quantity == 20

    # Case B: Restore save ITSELF fails too -> item remains `processing` at end of Tick 1 -> Tick 2 self-heals & executes!
    # Cancel first order cleanly so free shares are available again
    for o in live.db.list_open_orders():
        o.status = "cancelled"
        live.db.save_order(o)
    live.db.save_compensation_order(
        QueuedCompensationOrder(
            id="comp-r7-ts-b",
            source="bot",
            bot_id=bot.id,
            bot_name=bot.name,
            symbol="SMH",
            action="SELL",
            order_type="LMT",
            leg_type="tp_tier",
            leg_index=3,
            is_trailing_stop=True,
            execution_mode="full_auto",
            quantity=20,
            original_trigger_price=112.0,
            reason="Tier 3 trailing stop exit B",
            status="queued",
            created_at=utc_now_iso(),
        )
    )
    orig_save_comp = live.db.save_compensation_order
    claimed_b = {"flag": False}

    def _claim_b(cid: str, expected: str) -> bool:
        ok = orig_claim(cid, expected)
        if ok and cid == "comp-r7-ts-b":
            claimed_b["flag"] = True
        return ok

    def _get_bot_fail_b(bid: str):
        if claimed_b["flag"]:
            raise sqlite3.OperationalError("database is locked")
        return orig_get_bot(bid)

    def _save_comp_fail_b(item):
        if claimed_b["flag"] and item.id == "comp-r7-ts-b":
            raise sqlite3.OperationalError("database is locked during restore save")
        return orig_save_comp(item)

    live.db.claim_compensation_order = _claim_b  # type: ignore[method-assign]
    live.db.get_bot = _get_bot_fail_b  # type: ignore[method-assign]
    live.db.save_compensation_order = _save_comp_fail_b  # type: ignore[method-assign]

    live.engine.process_compensation_queue(force_simulate_open=True)
    live.db.claim_compensation_order = orig_claim  # type: ignore[method-assign]
    live.db.get_bot = orig_get_bot  # type: ignore[method-assign]
    live.db.save_compensation_order = orig_save_comp  # type: ignore[method-assign]

    # Confirmed literally stuck at `processing` after Tick 1!
    c_b_after_t1 = live.db.get_compensation_order("comp-r7-ts-b")
    assert c_b_after_t1 is not None and c_b_after_t1.status == "processing"

    # Case C: While kill switch is ON, calling process_compensation_queue STILL repairs `processing` -> `queued` WITHOUT sending!
    live.engine.set_emergency_kill_latch(True)
    live.engine.process_compensation_queue(force_simulate_open=True)
    c_b_after_kill_tick = live.db.get_compensation_order("comp-r7-ts-b")
    assert c_b_after_kill_tick is not None and c_b_after_kill_tick.status == "queued"
    assert len(sent_sells) == 1  # No order sent while kill switch was on!

    # Release kill -> next tick executes SELL 20 immediately!
    live.engine.set_emergency_kill_latch(False)
    live.engine.process_compensation_queue(force_simulate_open=True)
    c_b_final = live.db.get_compensation_order("comp-r7-ts-b")
    assert c_b_final is not None and c_b_final.status == "executed"
    assert len(sent_sells) == 2 and sent_sells[1].action == "SELL" and sent_sells[1].quantity == 20


# ---------------------------------------------------------------------------
# Claude Opus 5.5 Multi-Account Round 8 Regression Tests (P2-1, P2-2)
# ---------------------------------------------------------------------------


def test_opus_r8_p2_1_kill_or_timeout_during_db_flag_lock_still_blocks_submit_order(
    tmp_path: Path,
):
    import threading
    from backend.brokers.base import BrokerOrderRequest
    from backend.engine.strategy_engine import (
        MutationCancelledError,
        _KillSwitchBlockedOrder,
        run_with_mutation_context,
    )

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    mock_live = MockLiveBroker(live.market_data)
    place_calls: list = []
    mock_live.place_order = lambda req: place_calls.append(req)  # type: ignore[method-assign]
    live.engine.broker = mock_live

    req = BrokerOrderRequest(
        symbol="SMH", action="SELL", quantity=20, limit_price=110.0, order_type="LMT", tif="DAY"
    )

    # Case 1: Kill latch tripped WHILE `get_kill_switch_flag()` was waiting on a DB lock!
    def _slow_flag_kill():
        live.engine.set_emergency_kill_latch(True)
        return False

    live.db.get_kill_switch_flag = _slow_flag_kill  # type: ignore[method-assign]
    with pytest.raises(_KillSwitchBlockedOrder):
        live.engine._submit_order(req)
    assert len(place_calls) == 0

    # Case 2: HTTP caller times out (`cancel_evt.set()`) WHILE `get_kill_switch_flag()` was waiting on a DB lock!
    live.engine.set_emergency_kill_latch(False)
    cancel_evt = threading.Event()

    def _slow_flag_timeout():
        cancel_evt.set()
        return False

    live.db.get_kill_switch_flag = _slow_flag_timeout  # type: ignore[method-assign]
    with pytest.raises(MutationCancelledError):
        run_with_mutation_context(cancel_evt, None, None, live.engine._submit_order, req)
    assert len(place_calls) == 0


def test_opus_r8_p2_2_failed_unsent_rollback_retries_and_unblocks_trailing_stop(
    tmp_path: Path,
):
    import sqlite3
    from backend.brokers.base import BrokerOrderResult
    from backend.models import Quote

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    mock_live = MockLiveBroker(live.market_data)
    # Trigger price: trailing_high = 125, trailing_stop_pct = 9% -> trigger <= 113.75; quote = 110!
    mock_live.get_quote = lambda sym: Quote(  # type: ignore[method-assign]
        symbol=sym,
        price=110.0,
        prev_close=115.0,
        change_pct=-4.35,
        high_52w=130.0,
        low_52w=90.0,
        drawdown_pct=15.38,
        timestamp=utc_now_iso(),
        source="shioaji_us",
        is_override=False,
        is_stale=False,
    )
    sent_sells: list = []

    def _mock_place(req):
        sent_sells.append(req)
        return BrokerOrderResult(
            broker_order_id=f"LIVE-R8-{len(sent_sells)}",
            status="submitted",
            fill_price=None,
            notional_usd=req.quantity * req.limit_price,
            fee_usd=1.0,
            message="submitted",
        )

    mock_live.place_order = _mock_place  # type: ignore[method-assign]
    live.engine.broker = mock_live
    live.engine._must_queue_for_rth = lambda _s=None: False  # type: ignore[method-assign]

    bot = live.engine.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=5000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=False,
        )
    )
    bot.total_shares = 20
    bot.avg_cost = 100.0
    bot.trailing_armed = True
    bot.trailing_high_price = 125.0
    bot.status = "trailing"
    for tp in bot.tp_tiers:
        if tp.tier == 3:
            tp.status = "armed"
            tp.target_price = round(125.0 * (1.0 - bot.trailing_stop_pct / 100.0), 2)
            tp.planned_shares = 20
    live.db.save_bot(bot)

    # Simulate long DB lock hitting right AFTER `save_order` commits `pending_submit`:
    # BOTH the final pre-submit kill flag check AND the immediate rollback delete fail with `database is locked`!
    orig_save_order = live.db.save_order
    orig_get_flag = live.db.get_kill_switch_flag
    orig_delete_order = live.db.delete_order
    lock_active = {"on": False}

    def _trip_lock_on_pending_save(ord_obj):
        res = orig_save_order(ord_obj)
        if ord_obj.status == "pending_submit":
            lock_active["on"] = True
        return res

    def _lock_fail_flag():
        if lock_active["on"]:
            raise sqlite3.OperationalError("database is locked")
        return orig_get_flag()

    def _lock_fail_delete(oid: str):
        if lock_active["on"]:
            raise sqlite3.OperationalError("database is locked during rollback")
        return orig_delete_order(oid)

    live.db.save_order = _trip_lock_on_pending_save  # type: ignore[method-assign]
    live.db.get_kill_switch_flag = _lock_fail_flag  # type: ignore[method-assign]
    live.db.delete_order = _lock_fail_delete  # type: ignore[method-assign]

    # Eval 1: gate blocks order (0 sent), rollback fails due to lock, order queued in `_unsent_rollback_queue`
    live.engine.evaluate_bot(bot)
    assert len(sent_sells) == 0
    pending_ords = [o for o in live.db.list_orders() if o.status == "pending_submit"]
    assert len(pending_ords) == 1
    assert pending_ords[0].id in live.engine._unsent_rollback_queue
    b_mid = live.db.get_bot(bot.id)
    # Wave 2 (A2): Tier 3 is in the single protective `exiting` state while the unsent order awaits rollback
    assert b_mid is not None and next(t for t in b_mid.tp_tiers if t.tier == 3).status == "exiting"

    # Release DB lock -> Eval 2 flushes deferred rollback FIRST and IMMEDIATELY sends SELL 20!
    lock_active["on"] = False
    live.db.save_order = orig_save_order  # type: ignore[method-assign]
    live.db.get_kill_switch_flag = orig_get_flag  # type: ignore[method-assign]
    live.db.delete_order = orig_delete_order  # type: ignore[method-assign]
    live.engine.evaluate_bot(b_mid)

    assert len(live.engine._unsent_rollback_queue) == 0
    assert not any(o.status == "pending_submit" for o in live.db.list_orders())
    assert len(sent_sells) == 1 and sent_sells[0].action == "SELL" and sent_sells[0].quantity == 20


def test_global_live_net_worth_excludes_simulation_and_handles_degraded(tmp_path: Path):
    """Global total investment net worth MUST strictly exclude simulation accounts (`paper`, `shioaji_sim`)
    and non-live stubs (`ibkr`), stay immune to paper price overrides, agree across `/api/accounts` and
    `/api/dashboard` (from ANY active account tab), and fail-closed on corrupt or locked live DBs!
    """
    import time as time_mod
    from concurrent.futures import ThreadPoolExecutor
    import backend.main as main_mod
    from backend.models import (
        CreateCustomETFRequest,
        CustomETFConstituentInput,
        ManualPosition,
        Quote,
    )

    am = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    paper = am.get_account("paper")
    sim = am.get_account("shioaji_sim")
    live = am.get_account("shioaji_live")
    ibkr = am.get_account("ibkr")

    # Seed huge simulated cash + overrides in `paper`, `shioaji_sim`, and untouched `ibkr`
    p_paper = paper.db.get_pools()
    p_paper.broker_cash_usd = 500_000.0
    p_paper.emergency_cash_usd = 200_000.0
    paper.db.save_pools(p_paper)
    paper.market_data.set_override("NVDA", 9_999.0)

    p_sim = sim.db.get_pools()
    p_sim.broker_cash_usd = 300_000.0
    p_sim.emergency_cash_usd = 100_000.0
    sim.db.save_pools(p_sim)

    p_ibkr = ibkr.db.get_pools()
    p_ibkr.broker_cash_usd = 50_000.0
    ibkr.db.save_pools(p_ibkr)

    # Seed real cash + manual position + custom ETF holding in `shioaji_live`
    p_live = live.db.get_pools()
    p_live.emergency_cash_usd = 20_000.0
    p_live.broker_cash_usd = 10_000.0
    p_live.sgov_parked_usd = 2_000.0
    p_live.skimmed_cash_pool_usd = 500.0
    live.db.save_pools(p_live)
    # Manual position: 10 NVDA @ avg_cost $120.00
    live.db.save_manual_position(
        ManualPosition(symbol="NVDA", shares=10, avg_cost=120.0, total_cost_basis=1_200.0)
    )
    # Custom ETF holding: 5 AVGO @ avg_cost $150.00 (cost basis $750)
    etf_live = live.engine.create_custom_etf(
        CreateCustomETFRequest(
            ticker="LIVEAI",
            name="實盤核心",
            constituents=[
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="TSM", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="live-etf-create",
    )
    etf_obj = live.db.get_custom_etf_checked(etf_live["id"])
    assert etf_obj is not None
    etf_obj.constituents[0].shares = 5
    etf_obj.constituents[0].avg_cost = 150.0
    etf_obj.constituents[0].total_cost_basis = 750.0
    live.db.save_custom_etf(etf_obj)

    orig = _bind_main_account_manager(main_mod, am)
    try:
        client = TestClient(main_mod.app)

        # 1) Offline live account (NO cached real quotes yet) -> falls back honestly to cost basis
        #    (NEVER fake $100 placeholder, NEVER paper $9,999 override, NEVER sim/paper/ibkr cash!)
        #    Expected: cash 32,500 + NVDA cost 1,200 + AVGO cost 750 = $34,450.00
        expected_cost_nw = 34_450.0
        r_accts = client.get("/api/accounts")
        assert r_accts.status_code == 200
        d_accts = r_accts.json()
        gls = d_accts["global_live_summary"]
        assert gls["total_net_worth_usd"] == expected_cost_nw
        assert gls["total_holdings_value_usd"] == 1_950.0
        assert gls["included_account_ids"] == ["shioaji_live", "shioaji_tw_live"]
        assert set(gls["excluded_simulation_account_ids"]) == {
            "paper",
            "shioaji_sim",
            "paper_tw",
            "shioaji_tw_sim",
        }
        assert gls["excluded_non_live_account_ids"] == ["ibkr"]
        assert gls["valuation_uses_cost_fallback"] is True
        assert gls["degraded"] is False

        by_id = {a["account_id"]: a for a in d_accts["accounts"]}
        assert by_id["paper"]["is_simulation"] is True and by_id["paper"]["is_live"] is False
        assert by_id["shioaji_sim"]["is_simulation"] is True and by_id["shioaji_sim"]["is_live"] is False
        assert by_id["shioaji_live"]["is_simulation"] is False and by_id["shioaji_live"]["is_live"] is True
        assert by_id["paper"]["net_worth_usd"] >= 700_000.0
        assert by_id["shioaji_live"]["net_worth_usd"] == expected_cost_nw

        # Dashboard from ANY account tab (`paper`, `shioaji_sim`, `shioaji_live`, `ibkr`) reports the EXACT same live-only global net worth!
        for tab_aid in ("paper", "shioaji_sim", "shioaji_live", "ibkr"):
            rd = client.get("/api/dashboard", headers={"X-Account-Id": tab_aid})
            assert rd.status_code == 200
            dd = rd.json()
            assert dd["account"]["is_simulation"] == (tab_aid in ("paper", "shioaji_sim"))
            assert dd["global_live_summary"]["total_net_worth_usd"] == expected_cost_nw
            assert dd["global_live_summary"]["included_account_ids"] == ["shioaji_live", "shioaji_tw_live"]
            assert dd["global_live_summary"]["degraded"] is False

        # 2) Seed REAL cached quotes into `live_market_data` (NVDA $140, AVGO $180) ->
        #    Expected: cash 32,500 + 10*140 (1,400) + 5*180 (900) = $34,800.00 (STILL immune to paper NVDA=$9,999!)
        now_t = time_mod.time()
        live.market_data._quote_cache["NVDA"] = (
            now_t,
            Quote(
                symbol="NVDA", price=140.0, prev_close=135.0, change_pct=3.7,
                high_52w=150.0, low_52w=90.0, drawdown_pct=-6.6,
                timestamp=utc_now_iso(), source="shioaji_us", is_override=False, is_stale=False,
            ),
        )
        live.market_data._quote_cache["AVGO"] = (
            now_t,
            Quote(
                symbol="AVGO", price=180.0, prev_close=175.0, change_pct=2.8,
                high_52w=200.0, low_52w=110.0, drawdown_pct=-10.0,
                timestamp=utc_now_iso(), source="yahoo", is_override=False, is_stale=False,
            ),
        )
        expected_live_nw = 34_800.0
        assert client.get("/api/accounts").json()["global_live_summary"]["total_net_worth_usd"] == expected_live_nw
        for tab_aid in ("paper", "shioaji_sim", "shioaji_live"):
            dd2 = client.get("/api/dashboard", headers={"X-Account-Id": tab_aid}).json()
            assert dd2["global_live_summary"]["total_net_worth_usd"] == expected_live_nw
            assert dd2["global_live_summary"]["valuation_uses_cost_fallback"] is False

        # 2b) Concurrent `list_accounts_summary` + `get_global_live_portfolio_summary` MUST coalesce cleanly
        #     and NEVER falsely trigger degraded timeout on healthy live DB!
        orig_live_pools = live.db.get_pools

        def _slightly_slow_pools():
            time_mod.sleep(0.05)
            return orig_live_pools()

        live.db.get_pools = _slightly_slow_pools  # type: ignore[method-assign]
        try:
            with ThreadPoolExecutor(max_workers=2) as pool_ex:
                f1 = pool_ex.submit(am.list_accounts_summary, 2.0)
                f2 = pool_ex.submit(am.get_global_live_portfolio_summary, 2.0)
                res_a = f1.result()
                res_g = f2.result()
            by_id_c = {a["account_id"]: a for a in res_a}
            assert not by_id_c["shioaji_live"].get("summary_error")
            assert by_id_c["shioaji_live"]["net_worth_usd"] == expected_live_nw
            assert res_g["degraded"] is False
            assert res_g["total_net_worth_usd"] == expected_live_nw
        finally:
            live.db.get_pools = orig_live_pools  # type: ignore[method-assign]

        # 3) Corrupt custom_etf row on `shioaji_live` -> degraded=True with reason (never silently hides corruption)
        with live.db._tx() as conn:
            conn.execute(
                "INSERT INTO custom_etfs(id, ticker, data, created_at, updated_at) VALUES ('corrupt-etf-1', 'BAD', '{broken', ?, ?)",
                (utc_now_iso(), utc_now_iso()),
            )
        gls_etf_bad = client.get("/api/dashboard", headers={"X-Account-Id": "paper"}).json()["global_live_summary"]
        assert gls_etf_bad["degraded"] is True
        assert "BAD" in gls_etf_bad["degraded_reason"] or "自組 ETF" in gls_etf_bad["degraded_reason"]

        # 4) Corrupt bot row on `shioaji_live` -> fail-closed: degraded=True AND total_net_worth_usd is None
        #    (NEVER fake $0.00!), while `paper` dashboard STILL returns HTTP 200 cleanly!
        with live.db._tx() as conn:
            conn.execute(
                "INSERT INTO bots(id, symbol, status, data, created_at, updated_at) VALUES ('corrupt-bot-live', 'SMH', 'monitoring', '{broken', ?, ?)",
                (utc_now_iso(), utc_now_iso()),
            )
        r_paper_dash = client.get("/api/dashboard", headers={"X-Account-Id": "paper"})
        assert r_paper_dash.status_code == 200
        gls_bot_bad = r_paper_dash.json()["global_live_summary"]
        assert gls_bot_bad["degraded"] is True
        assert gls_bot_bad["total_net_worth_usd"] is None

        r_live_dash = client.get("/api/dashboard", headers={"X-Account-Id": "shioaji_live"})
        assert r_live_dash.status_code == 200
        assert r_live_dash.json()["global_live_summary"]["degraded"] is True
        assert r_live_dash.json()["global_live_summary"]["total_net_worth_usd"] is None

        r_accts_bad = client.get("/api/accounts")
        assert r_accts_bad.status_code == 200
        assert r_accts_bad.json()["global_live_summary"]["degraded"] is True
        assert r_accts_bad.json()["global_live_summary"]["total_net_worth_usd"] is None
    finally:
        _restore_main_account_manager(main_mod, orig)


def test_global_live_net_worth_audit_r1_regressions(tmp_path: Path):
    """Opus 5.5 Round 1 regression suite covering P1-1, P2-2, P2-3, P2-4, P3-9, P3-10, and P3-11."""
    import asyncio
    import time as time_mod
    import httpx
    import backend.main as main_mod
    from backend.models import (
        CreateCustomETFRequest,
        CustomETFConstituentInput,
        ManualPosition,
        PoolPatchRequest,
        Quote,
    )

    # ---------- 1) P2-4: Brand-new live starts at $0 + balance_unconfirmed=True; legacy $23,127 flagged unconfirmed ----------
    am0 = AccountManager(db_path=tmp_path / "fresh" / "grid_trader.db", enable_live_yahoo=False)
    live0 = am0.get_account("shioaji_live")
    gls0 = am0.get_global_live_portfolio_summary()
    assert gls0["total_net_worth_usd"] == 0.0
    assert gls0["balance_unconfirmed"] is True
    assert gls0["degraded"] is False

    # Simulate legacy untouched live DB row (`version=1, emergency_cash_usd=23127.0, balance_confirmed=None`)
    legacy_json = json.dumps(
        {
            "version": 1,
            "total_capital_usd": 23127.0,
            "core_stock_target_pct": 20.0,
            "emergency_reserve_target_pct": 30.0,
            "wide_grid_target_pct": 50.0,
            "emergency_cash_usd": 23127.0,
            "broker_cash_usd": 0.0,
            "skimmed_cash_pool_usd": 0.0,
            "sgov_parked_usd": 0.0,
        }
    )
    with live0.db._tx() as conn:
        conn.execute("UPDATE kv_store SET value = ? WHERE key = 'pools'", (legacy_json,))
    gls_legacy = am0.get_global_live_portfolio_summary()
    assert gls_legacy["total_net_worth_usd"] == 23127.0
    assert gls_legacy["balance_unconfirmed"] is True

    # Confirming without editing numbers clears `balance_unconfirmed` while preserving $23,127!
    live0.engine.patch_pools(PoolPatchRequest(confirm_balance=True))
    gls_confirmed = am0.get_global_live_portfolio_summary()
    assert gls_confirmed["total_net_worth_usd"] == 23127.0
    assert gls_confirmed["balance_unconfirmed"] is False
    am0.shutdown()

    # ---------- 2) P1-1, P2-2, P2-3, P3-9, P3-11 on full AccountManager + ASGI app ----------
    am = AccountManager(db_path=tmp_path / "full" / "grid_trader.db", enable_live_yahoo=False)
    paper = am.get_account("paper")
    sim = am.get_account("shioaji_sim")
    live = am.get_account("shioaji_live")

    p_live = live.db.get_pools()
    p_live.emergency_cash_usd = 20_000.0
    p_live.broker_cash_usd = 10_000.0
    live.db.save_pools(p_live)
    live.db.save_manual_position(
        ManualPosition(symbol="NVDA", shares=100, avg_cost=120.0, total_cost_basis=12_000.0)
    )
    etf_live = live.engine.create_custom_etf(
        CreateCustomETFRequest(
            ticker="LMON",
            name="背景報價刷新",
            constituents=[
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="TSM", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r1-etf-create",
    )
    etf_o = live.db.get_custom_etf_checked(etf_live["id"])
    assert etf_o is not None
    etf_o.constituents[0].shares = 10
    etf_o.constituents[0].avg_cost = 150.0
    etf_o.constituents[0].total_cost_basis = 1_500.0
    live.db.save_custom_etf(etf_o)

    # Seed a paused bot with shares (`SMH`) to verify P2-3 background valuation refresh
    from backend.models import BotConfig

    live.db.save_bot(
        BotConfig(
            id="bot-paused-held",
            name="Paused Held SMH",
            symbol="SMH",
            broker_mode="shioaji_live",
            status="paused",
            is_paused=True,
            total_shares=5,
            avg_cost=200.0,
            total_cost_basis=1_000.0,
            budget_usd=5_000.0,
        )
    )

    # P2-3 / R2 P2-2: Lock-free `refresh_held_valuation_quotes_unlocked()` MUST prefetch ALL held symbols
    # (manual NVDA, ETF AVGO, paused bot SMH) WITHOUT holding `_engine_lock`!
    prefetched_syms: list[str] = []
    orig_prefetch = live.engine.broker.prefetch_quotes

    def _spy_prefetch(syms_list):
        prefetched_syms.extend(syms_list)
        return orig_prefetch(syms_list)

    live.engine.broker.prefetch_quotes = _spy_prefetch  # type: ignore[method-assign]
    live.engine.refresh_held_valuation_quotes_unlocked(force=True)
    assert {"NVDA", "AVGO", "SMH"}.issubset(set(prefetched_syms)), f"Missed held syms: {prefetched_syms}"
    live.engine.broker.prefetch_quotes = orig_prefetch  # type: ignore[method-assign]

    # P2-2: 3-day-old $100 Shioaji `_snap_cache` entry MUST lose to fresh $200 Yahoo `_quote_cache`!
    now_t = time_mod.time()
    from datetime import datetime as dt_cls, timedelta as td_cls, timezone as tz_cls

    old_ts_iso = (dt_cls.now(tz_cls.utc) - td_cls(days=3)).isoformat()
    fresh_ts_iso = dt_cls.now(tz_cls.utc).isoformat()
    old_snap_q = Quote(
        symbol="NVDA", price=100.0, prev_close=100.0, change_pct=0.0,
        high_52w=150.0, low_52w=90.0, drawdown_pct=-33.0,
        timestamp=old_ts_iso, source="shioaji_us", is_override=False, is_stale=False,
    )
    fresh_yahoo_q = Quote(
        symbol="NVDA", price=200.0, prev_close=195.0, change_pct=2.5,
        high_52w=210.0, low_52w=90.0, drawdown_pct=-4.7,
        timestamp=fresh_ts_iso, source="yahoo", is_override=False, is_stale=False,
    )
    fresh_avgo_q = Quote(
        symbol="AVGO", price=160.0, prev_close=155.0, change_pct=3.2,
        high_52w=180.0, low_52w=100.0, drawdown_pct=-11.0,
        timestamp=fresh_ts_iso, source="yahoo", is_override=False, is_stale=False,
    )
    fresh_smh_q = Quote(
        symbol="SMH", price=220.0, prev_close=215.0, change_pct=2.3,
        high_52w=250.0, low_52w=150.0, drawdown_pct=-12.0,
        timestamp=fresh_ts_iso, source="yahoo", is_override=False, is_stale=False,
    )
    live.engine.broker._snap_cache["NVDA"] = (time_mod.monotonic() - 259_200.0, old_snap_q)  # type: ignore[attr-defined]
    live.market_data._quote_cache["NVDA"] = (now_t, fresh_yahoo_q)
    live.market_data._quote_cache["AVGO"] = (now_t, fresh_avgo_q)
    live.market_data._quote_cache["SMH"] = (now_t, fresh_smh_q)
    # P3-9: Distinct paper vs live FX rates -> global_live_summary MUST ALWAYS carry live FX (33.1)!
    paper.market_data._fx_cache = (now_t, 30.0)
    live.market_data._fx_cache = (now_t, 33.1)

    # Expected live NW: cash 30,000 + NVDA 100*200 (20,000) + AVGO 10*160 (1,600) + SMH 5*220 (1,100) = 52,700
    expected_nw = 52_700.0
    orig = _bind_main_account_manager(main_mod, am)
    main_mod._reset_monitor_executors()
    try:
        client = TestClient(main_mod.app)
        accts_res = client.get("/api/accounts").json()
        assert accts_res["global_live_summary"]["total_net_worth_usd"] == expected_nw
        assert accts_res["global_live_summary"]["usd_twd_rate"] == 33.1
        assert accts_res["global_live_summary"]["valuation_stale"] is False

        for aid_tab in ("paper", "shioaji_sim", "shioaji_live"):
            dd = client.get("/api/dashboard", headers={"X-Account-Id": aid_tab}).json()
            assert dd["global_live_summary"]["total_net_worth_usd"] == expected_nw
            assert dd["global_live_summary"]["usd_twd_rate"] == 33.1
            assert dd["global_live_summary"]["degraded"] is False

        # When ONLY a stale >15m snapshot exists (no Yahoo quote), `valuation_stale` MUST be True!
        live.market_data._quote_cache.pop("NVDA", None)
        gls_stale = am.get_global_live_portfolio_summary()
        assert gls_stale["valuation_stale"] is True
        assert gls_stale["valuation_as_of"] == old_ts_iso
        live.market_data._quote_cache["NVDA"] = (now_t, fresh_yahoo_q)

        # P1-1: Slow `shioaji_sim` DB + 6 concurrent `loadAll` (`/api/accounts` + `/api/dashboard` on `paper`)
        # MUST NOT cause ANY `/api/dashboard` call to falsely degrade live global net worth!
        orig_sim_settings = sim.db.get_settings

        def _slow_sim_settings():
            time_mod.sleep(0.5)
            return orig_sim_settings()

        sim.db.get_settings = _slow_sim_settings  # type: ignore[method-assign]
        try:
            async def _burst_loadall():
                transport = httpx.ASGITransport(app=main_mod.app)
                async with httpx.AsyncClient(transport=transport, base_url="http://testserver") as ac:
                    tasks = []
                    for _ in range(6):
                        tasks.append(ac.get("/api/accounts"))
                        tasks.append(ac.get("/api/dashboard", headers={"X-Account-Id": "paper"}))
                    return await asyncio.gather(*tasks)

            responses = asyncio.run(_burst_loadall())
            dash_resps = [r for i, r in enumerate(responses) if i % 2 == 1]
            assert len(dash_resps) == 6
            for dr in dash_resps:
                assert dr.status_code == 200
                gls_d = dr.json()["global_live_summary"]
                assert gls_d["degraded"] is False, f"False degraded under concurrent load: {gls_d}"
                assert gls_d["total_net_worth_usd"] == expected_nw
        finally:
            sim.db.get_settings = orig_sim_settings  # type: ignore[method-assign]

        # P3-11: Corrupt `manual_positions` row on `shioaji_live` -> live `/api/dashboard` returns HTTP 200
        # (never 500!), reports corrupt_manual_positions_count=1, and BOTH `/api/dashboard` & `/api/accounts`
        # fail closed consistently (`degraded=True, total_net_worth_usd=None`)!
        with live.db._tx() as conn:
            conn.execute(
                "INSERT INTO manual_positions(symbol, data, updated_at) VALUES ('CORRMP', '{broken', ?)",
                (utc_now_iso(),),
            )
        r_live_corrupt = client.get("/api/dashboard", headers={"X-Account-Id": "shioaji_live"})
        assert r_live_corrupt.status_code == 200
        d_lc = r_live_corrupt.json()
        assert d_lc["reconciliation"]["corrupt_manual_positions_count"] == 1
        assert d_lc["global_live_summary"]["degraded"] is True
        assert d_lc["global_live_summary"]["total_net_worth_usd"] is None

        r_paper_corrupt = client.get("/api/dashboard", headers={"X-Account-Id": "paper"})
        assert r_paper_corrupt.status_code == 200
        assert r_paper_corrupt.json()["global_live_summary"]["degraded"] is True
        assert r_paper_corrupt.json()["global_live_summary"]["total_net_worth_usd"] is None

        r_accts_corrupt = client.get("/api/accounts")
        assert r_accts_corrupt.status_code == 200
        assert r_accts_corrupt.json()["global_live_summary"]["degraded"] is True
        assert r_accts_corrupt.json()["global_live_summary"]["total_net_worth_usd"] is None
    finally:
        _restore_main_account_manager(main_mod, orig)
        main_mod._reset_monitor_executors()
        am.shutdown()


def test_global_live_net_worth_audit_r2_regressions(tmp_path: Path):
    """Opus 5.5 Round 2 regression suite covering P2-1..P2-4 and P3-5..P3-11."""
    import asyncio
    import threading
    import time as time_mod
    from datetime import datetime as dt_cls, timedelta as td_cls, timezone as tz_cls
    import httpx
    import backend.main as main_mod
    from backend.brokers.base import BrokerPosition
    from backend.models import BotConfig, ManualPosition, PoolPatchRequest, Quote

    am = AccountManager(db_path=tmp_path / "r2" / "grid_trader.db", enable_live_yahoo=False)
    paper = am.get_account("paper")
    live = am.get_account("shioaji_live")

    # ---------- 1) R2 P2-1: Dashboard bot order MUST match `list_bots()` (`created_at DESC`) ----------
    live.db.save_bot(
        BotConfig(
            id="bot-old",
            name="Old SMH",
            symbol="SMH",
            broker_mode="shioaji_live",
            budget_usd=3_000.0,
            created_at="2026-01-01T00:00:00+00:00",
        )
    )
    live.db.save_bot(
        BotConfig(
            id="bot-new",
            name="New SMH",
            symbol="SMH",
            broker_mode="shioaji_live",
            budget_usd=4_000.0,
            created_at="2026-02-01T00:00:00+00:00",
        )
    )
    listed_ids = [b.id for b in live.db.list_bots()]
    dash_ids = [b["id"] for b in live.engine.get_dashboard_snapshot()["bots"]]
    assert listed_ids == ["bot-new", "bot-old"]
    assert dash_ids == listed_ids

    # ---------- 2) R2 P2-4, P3-5, P3-6: Strict `balance_unconfirmed` semantics ----------
    # Even with API credentials saved & a held position, legacy $23,127 AND fresh unconfirmed stay unconfirmed!
    legacy_json = json.dumps(
        {
            "version": 1,
            "total_capital_usd": 23127.0,
            "core_stock_target_pct": 20.0,
            "emergency_reserve_target_pct": 30.0,
            "wide_grid_target_pct": 50.0,
            "emergency_cash_usd": 23127.0,
            "broker_cash_usd": 0.0,
            "skimmed_cash_pool_usd": 0.0,
            "sgov_parked_usd": 0.0,
        }
    )
    with live.db._tx() as conn:
        conn.execute("UPDATE kv_store SET value = ? WHERE key = 'pools'", (legacy_json,))
    # Save Shioaji API keys -> MUST NOT clear `balance_unconfirmed`!
    s_live = live.db.get_settings()
    s_live.shioaji_api_key = "dummy-live-key"
    s_live.shioaji_secret_key = "dummy-live-sec"
    live.db.save_settings(s_live)
    assert am.get_global_live_portfolio_summary()["balance_unconfirmed"] is True

    # Holding 1 share MUST NOT clear `balance_unconfirmed`!
    live.db.save_manual_position(
        ManualPosition(symbol="NVDA", shares=100, avg_cost=150.0, total_cost_basis=15_000.0)
    )
    assert am.get_global_live_portfolio_summary()["balance_unconfirmed"] is True

    # Unrelated patches (`confirm_balance=False`, `{}`, target %) & internal `save_pools()` MUST NOT confirm!
    live.engine.patch_pools(PoolPatchRequest(confirm_balance=False))
    assert am.get_global_live_portfolio_summary()["balance_unconfirmed"] is True
    live.engine.patch_pools(PoolPatchRequest())
    assert am.get_global_live_portfolio_summary()["balance_unconfirmed"] is True
    live.engine.patch_pools(PoolPatchRequest(core_stock_target_pct=25.0))
    assert am.get_global_live_portfolio_summary()["balance_unconfirmed"] is True
    p_auto = live.db.get_pools()
    p_auto.broker_cash_usd = 1_000.0
    live.db.save_pools(p_auto)  # simulates automated broker cash sync
    assert am.get_global_live_portfolio_summary()["balance_unconfirmed"] is True

    # Explicit cash-field edit via `patch_pools` confirms!
    live.engine.patch_pools(PoolPatchRequest(emergency_cash_usd=0.0, broker_cash_usd=1_000.0))
    assert am.get_global_live_portfolio_summary()["balance_unconfirmed"] is False

    # ---------- 3) R2 P2-2: Lock-free valuation refresh NEVER blocks `_engine_lock` on slow Yahoo ----------
    entered_yahoo = threading.Event()
    orig_md_prefetch = live.market_data.prefetch_quotes

    def _slow_yahoo_prefetch(syms, budget_sec=3.0):
        entered_yahoo.set()
        time_mod.sleep(0.5)
        return {}

    live.market_data.prefetch_quotes = _slow_yahoo_prefetch  # type: ignore[method-assign]
    t_bg = threading.Thread(
        target=live.engine.refresh_held_valuation_quotes_unlocked, kwargs={"force": True}
    )
    t_bg.start()
    assert entered_yahoo.wait(timeout=2.0), "Background valuation refresh never called Yahoo"
    t0_lock = time_mod.monotonic()
    with live.engine._engine_lock:
        lock_wait_s = time_mod.monotonic() - t0_lock
    t_bg.join(timeout=3.0)
    live.market_data.prefetch_quotes = orig_md_prefetch  # type: ignore[method-assign]
    assert lock_wait_s < 0.1, f"_engine_lock blocked for {lock_wait_s:.3f}s during Yahoo refresh!"

    # ---------- 4) R2 P2-3: Off-hours Shioaji stale snap vs Yahoo closing quote MUST agree across ALL tabs ----------
    close_ts = (dt_cls.now(tz_cls.utc) - td_cls(hours=4)).isoformat()
    now_m = time_mod.monotonic()
    now_t = time_mod.time()
    snap_offhours = Quote(
        symbol="NVDA", price=211.0, prev_close=209.0, change_pct=0.96,
        high_52w=220.0, low_52w=100.0, drawdown_pct=-4.1,
        timestamp=close_ts, source="shioaji_us", is_override=False, is_stale=True,
    )
    yahoo_offhours = Quote(
        symbol="NVDA", price=210.0, prev_close=209.0, change_pct=0.48,
        high_52w=220.0, low_52w=100.0, drawdown_pct=-4.5,
        timestamp=close_ts, source="yahoo", is_override=False, is_stale=False,
    )
    live.engine.broker._snap_cache["NVDA"] = (now_m, snap_offhours)  # type: ignore[attr-defined]
    live.market_data._quote_cache["NVDA"] = (now_t, yahoo_offhours)

    # ---------- 5) R2 P3-7: Failed/stale live FX MUST NOT hide fresher real paper FX ----------
    live.market_data._fx_cache = (0.0, 32.5)
    live.market_data._fx_next_retry_ts = now_t + 180.0  # simulates failed live FX fetch
    paper.market_data._fx_cache = (now_t - 30.0, 30.5)
    assert am.get_cached_usd_twd_rate() == 30.5
    # 30-day-old live FX loses to fresh paper FX
    live.market_data._fx_cache = (now_t - 30 * 86400.0, 31.0)
    paper.market_data._fx_cache = (now_t - 10.0, 32.2)
    assert am.get_cached_usd_twd_rate() == 32.2

    orig = _bind_main_account_manager(main_mod, am)
    main_mod._reset_monitor_executors()
    try:
        client = TestClient(main_mod.app)
        # Off-hours: cash $1,000 + 100 NVDA * $211 = $22,100 AND valuation_stale=True on EVERY endpoint!
        expected_offhours_nw = 22_100.0
        accts_oh = client.get("/api/accounts").json()["global_live_summary"]
        assert accts_oh["total_net_worth_usd"] == expected_offhours_nw
        assert accts_oh["valuation_stale"] is True
        for aid_tab in ("shioaji_live", "paper", "shioaji_sim"):
            dd_oh = client.get("/api/dashboard", headers={"X-Account-Id": aid_tab}).json()
            assert dd_oh["global_live_summary"]["total_net_worth_usd"] == expected_offhours_nw
            assert dd_oh["global_live_summary"]["valuation_stale"] is True

        # ---------- 6) R2 P3-10: Burst of 10 concurrent `/api/accounts` + 10 `/api/dashboard` -> ZERO 503s! ----------
        async def _burst_10():
            transport = httpx.ASGITransport(app=main_mod.app)
            async with httpx.AsyncClient(transport=transport, base_url="http://testserver") as ac:
                tasks = []
                for _ in range(10):
                    tasks.append(ac.get("/api/accounts"))
                    tasks.append(ac.get("/api/dashboard", headers={"X-Account-Id": "paper"}))
                return await asyncio.gather(*tasks)

        burst_resps = asyncio.run(_burst_10())
        assert all(r.status_code == 200 for r in burst_resps), [r.status_code for r in burst_resps]

        # ---------- 7) R2 P3-9: Post-save refresh NEVER joins a pre-save slow in-flight read! ----------
        orig_get_summary = am.get_account_summary
        slow_entered = threading.Event()
        slow_once = {"done": False}

        def _slow_first_live_summary(aid, *args, **kwargs):
            if aid == "shioaji_live" and not slow_once["done"]:
                slow_once["done"] = True
                slow_entered.set()
                res = orig_get_summary(aid, *args, **kwargs)
                time_mod.sleep(0.5)
                return res
            return orig_get_summary(aid, *args, **kwargs)

        am.get_account_summary = _slow_first_live_summary  # type: ignore[method-assign]
        try:
            async def _save_during_inflight_read():
                transport = httpx.ASGITransport(app=main_mod.app)
                async with httpx.AsyncClient(transport=transport, base_url="http://testserver") as ac:
                    t_pre = asyncio.create_task(ac.get("/api/accounts"))
                    # Wait for pre-save summary read to start
                    for _ in range(40):
                        if slow_entered.is_set():
                            break
                        await asyncio.sleep(0.02)
                    assert slow_entered.is_set()
                    # Mutate live pools (+8,000 USD: 1,000 -> 9,000 -> total NW 30,100)
                    r_patch = await ac.patch(
                        "/api/pools",
                        json={
                            "broker_cash_usd": 9_000.0,
                            "expected_version": live.db.get_pools().version,
                        },
                        headers={"X-Account-Id": "shioaji_live"},
                    )
                    assert r_patch.status_code == 200
                    # Immediately refresh `/api/accounts` & paper `/api/dashboard` while t_pre is still running!
                    r_post_accts, r_post_dash = await asyncio.gather(
                        ac.get("/api/accounts"),
                        ac.get("/api/dashboard", headers={"X-Account-Id": "paper"}),
                    )
                    await t_pre
                    return r_post_accts, r_post_dash

            r_pa, r_pd = asyncio.run(_save_during_inflight_read())
            assert r_pa.status_code == 200
            assert r_pd.status_code == 200
            assert r_pa.json()["global_live_summary"]["total_net_worth_usd"] == 30_100.0
            assert r_pd.json()["global_live_summary"]["total_net_worth_usd"] == 30_100.0
        finally:
            am.get_account_summary = orig_get_summary  # type: ignore[method-assign]

        # ---------- 8) R2 P3-11: Corrupt `manual_positions` triggers alert & `reconcile_positions()` never crashes ----------
        captured_alerts: list[dict] = []
        orig_notify = live.engine.on_notify_events
        live.engine.on_notify_events = lambda evs: captured_alerts.extend(evs)
        with live.db._tx() as conn:
            conn.execute(
                "INSERT INTO manual_positions(symbol, data, updated_at) VALUES ('BADMP', '{broken', ?)",
                (utc_now_iso(),),
            )
        live.engine.broker._connected = True  # type: ignore[attr-defined]
        live.engine.broker.list_positions = lambda: [BrokerPosition(symbol="NVDA", quantity=100)]  # type: ignore[method-assign]
        live.engine.broker.get_account_balance = lambda: None  # type: ignore[method-assign]
        live.engine.broker.is_healthy = lambda: True  # type: ignore[method-assign]
        rec_out = live.engine.reconcile_positions()
        assert rec_out["status"] == "matched"
        assert any(e.get("event") == "corrupt_manual_position_row_detected" for e in captured_alerts)
        live.engine.broker._connected = False  # type: ignore[attr-defined]
        live.engine.on_notify_events = orig_notify
    finally:
        _restore_main_account_manager(main_mod, orig)
        main_mod._reset_monitor_executors()
        am.shutdown()


def test_global_live_net_worth_audit_r3_regressions(tmp_path: Path):
    """Opus 5.5 Round 3 regression suite covering R3 P3-1 (1.2s reads + save not falsely stuck)
    and R3 P3-2 (held position `current_price` agrees with `market_value_usd / shares`).
    """
    import asyncio
    import time as time_mod
    from datetime import datetime as dt_cls, timedelta as td_cls, timezone as tz_cls
    import httpx
    import backend.main as main_mod
    from backend.models import (
        BotConfig,
        CreateCustomETFRequest,
        CustomETFConstituentInput,
        ManualPosition,
        PoolPatchRequest,
        Quote,
    )

    am = AccountManager(db_path=tmp_path / "r3" / "grid_trader.db", enable_live_yahoo=False)
    live = am.get_account("shioaji_live")
    live.engine.patch_pools(PoolPatchRequest(broker_cash_usd=1_000.0, emergency_cash_usd=0.0))

    # ---------- 1) R3 P3-2: Held bot, manual position, and ETF constituent display `eff_q.price` matching MV! ----------
    live.db.save_manual_position(
        ManualPosition(symbol="NVDA", shares=100, avg_cost=150.0, total_cost_basis=15_000.0)
    )
    live.db.save_bot(
        BotConfig(
            id="bot-held-r3",
            name="Held SMH",
            symbol="SMH",
            broker_mode="shioaji_live",
            budget_usd=5_000.0,
            total_shares=10,
            avg_cost=190.0,
            total_cost_basis=1_900.0,
        )
    )
    etf_res = live.engine.create_custom_etf(
        CreateCustomETFRequest(
            ticker="R3EQ",
            name="價格一致測試",
            constituents=[
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="TSM", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r3-etf-create",
    )
    etf_obj = live.db.get_custom_etf_checked(etf_res["id"])
    assert etf_obj is not None
    etf_obj.constituents[0].shares = 20
    etf_obj.constituents[0].avg_cost = 150.0
    etf_obj.constituents[0].total_cost_basis = 3_000.0
    live.db.save_custom_etf(etf_obj)

    # Shioaji `_snap_cache` is within 5s TTL (`get_quote` returns $201/$211/$161),
    # while Yahoo has a 2-minute-newer market timestamp (`$200`/`$210`/`$160`) -> shared selector picks Yahoo!
    now_m = time_mod.monotonic()
    now_t = time_mod.time()
    older_mkt = (dt_cls.now(tz_cls.utc) - td_cls(minutes=3)).isoformat()
    newer_mkt = (dt_cls.now(tz_cls.utc) - td_cls(seconds=10)).isoformat()
    for sym, snap_p, yahoo_p in (("NVDA", 201.0, 200.0), ("SMH", 211.0, 210.0), ("AVGO", 161.0, 160.0)):
        live.engine.broker._snap_cache[sym] = (  # type: ignore[attr-defined]
            now_m,
            Quote(
                symbol=sym, price=snap_p, prev_close=snap_p, change_pct=1.5,
                high_52w=snap_p + 20, low_52w=snap_p - 20, drawdown_pct=-5.0,
                timestamp=older_mkt, source="shioaji_us", is_override=False, is_stale=False,
            ),
        )
        live.market_data._quote_cache[sym] = (
            now_t,
            Quote(
                symbol=sym, price=yahoo_p, prev_close=yahoo_p, change_pct=0.5,
                high_52w=yahoo_p + 20, low_52w=yahoo_p - 20, drawdown_pct=-6.0,
                timestamp=newer_mkt, source="yahoo", is_override=False, is_stale=False,
            ),
        )
    snap_r3 = live.engine.get_dashboard_snapshot()
    nvda_row = next(m for m in snap_r3["manual_positions"] if m["symbol"] == "NVDA")
    assert nvda_row["current_price"] == 200.0
    assert nvda_row["market_value_usd"] == 20_000.0
    assert nvda_row["change_pct"] == 0.5
    smh_bot = next(b for b in snap_r3["bots"] if b["id"] == "bot-held-r3")
    assert smh_bot["current_price"] == 210.0
    assert smh_bot["market_value_usd"] == 2_100.0
    avgo_const = next(c for c in snap_r3["custom_etfs"][0]["constituents"] if c["symbol"] == "AVGO")
    assert avgo_const["current_price"] == 160.0
    assert avgo_const["market_value_usd"] == 3_200.0

    # ---------- 1b) R4 P3-2: Live holdings with NO real quote MUST return current_price=None, change_pct=None, quote_unavailable=True! ----------
    live.db.save_manual_position(
        ManualPosition(symbol="ZZZQ", shares=100, avg_cost=37.0, total_cost_basis=3_700.0)
    )
    etf_obj2 = live.db.get_custom_etf_checked(etf_res["id"])
    assert etf_obj2 is not None
    etf_obj2.constituents[1].shares = 5
    etf_obj2.constituents[1].avg_cost = 150.0
    etf_obj2.constituents[1].total_cost_basis = 750.0
    live.db.save_custom_etf(etf_obj2)
    # Clear SMH caches so SMH bot also has no real quote (would otherwise show built-in $449.22 placeholder!)
    live.engine.broker._snap_cache.pop("SMH", None)  # type: ignore[attr-defined]
    live.market_data._quote_cache.pop("SMH", None)
    live.market_data._last_live_quotes.pop("SMH", None)

    snap_noq = live.engine.get_dashboard_snapshot()
    zzzq_row = next(m for m in snap_noq["manual_positions"] if m["symbol"] == "ZZZQ")
    assert zzzq_row["current_price"] is None
    assert zzzq_row["change_pct"] is None
    assert zzzq_row["quote_unavailable"] is True
    assert zzzq_row["market_value_usd"] == 3_700.0

    smh_noq = next(b for b in snap_noq["bots"] if b["id"] == "bot-held-r3")
    assert smh_noq["current_price"] is None
    assert smh_noq["change_pct"] is None
    assert smh_noq["quote_unavailable"] is True
    assert smh_noq["market_value_usd"] == 1_900.0

    tsm_noq = next(c for c in snap_noq["custom_etfs"][0]["constituents"] if c["symbol"] == "TSM")
    assert tsm_noq["current_price"] is None
    assert tsm_noq["change_pct"] is None
    assert tsm_noq["quote_unavailable"] is True
    assert tsm_noq["market_value_usd"] == 750.0

    # R5 P3-1: Live watchlist MUST also flag `quote_unavailable=True, source="snapshot"` when no real quote exists!
    wl_noq = live.engine.get_watchlist()
    smh_wl_noq = next(w for w in wl_noq if w.symbol == "SMH")
    assert smh_wl_noq.quote_unavailable is True
    assert smh_wl_noq.source == "snapshot"
    assert smh_wl_noq.is_stale is True

    # Restore SMH fresh quote for the latency test below
    live.market_data._quote_cache["SMH"] = (
        now_t,
        Quote(
            symbol="SMH", price=210.0, prev_close=210.0, change_pct=0.5,
            high_52w=230.0, low_52w=190.0, drawdown_pct=-6.0,
            timestamp=newer_mkt, source="yahoo", is_override=False, is_stale=False,
        ),
    )
    wl_ok = live.engine.get_watchlist()
    smh_wl_ok = next(w for w in wl_ok if w.symbol == "SMH")
    assert smh_wl_ok.quote_unavailable is False
    assert smh_wl_ok.source == "yahoo"
    assert smh_wl_ok.price == 210.0

    # ---------- 2) R3 P3-1 & R4 P3-1: 1.2s healthy reads + early save at 0.1s MUST NOT degrade! ----------
    orig_get_summary = am.get_account_summary

    def _slow_1200ms_live(aid, *args, **kwargs):
        if aid == "shioaji_live":
            time_mod.sleep(1.2)
        return orig_get_summary(aid, *args, **kwargs)

    am.get_account_summary = _slow_1200ms_live  # type: ignore[method-assign]
    orig = _bind_main_account_manager(main_mod, am)
    main_mod._reset_monitor_executors()
    try:
        async def _run_1200ms_early_save_chain():
            transport = httpx.ASGITransport(app=main_mod.app)
            async with httpx.AsyncClient(transport=transport, base_url="http://testserver") as ac:
                t_r1 = asyncio.create_task(ac.get("/api/accounts"))
                # R4 P3-1: Save EARLY (0.1s into a 1.2s read) -> queued read waits ~1.1s + 1.2s = ~2.3s!
                await asyncio.sleep(0.1)
                r_p = await ac.patch(
                    "/api/pools",
                    json={
                        "broker_cash_usd": 4_000.0,
                        "expected_version": live.db.get_pools().version,
                    },
                    headers={"X-Account-Id": "shioaji_live"},
                )
                assert r_p.status_code == 200
                t_r2_accts = asyncio.create_task(ac.get("/api/accounts"))
                t_r2_dash = asyncio.create_task(ac.get("/api/dashboard", headers={"X-Account-Id": "paper"}))
                # Also test a caller arriving at t ~2.1s while queued read is actively executing!
                await asyncio.sleep(2.0)
                r3 = await ac.get("/api/accounts")
                r2_a, r2_d = await asyncio.gather(t_r2_accts, t_r2_dash)
                await t_r1
                return r2_a, r2_d, r3

        r2a_res, r2d_res, r3_res = asyncio.run(_run_1200ms_early_save_chain())
        # Live NW: cash $4,000 + NVDA $20,000 + ZZZQ cost $3,700 + SMH $2,100 + AVGO $3,200 + TSM cost $750 = $33,750
        expected_r4_nw = 33_750.0
        for resp in (r2a_res, r2d_res, r3_res):
            assert resp.status_code == 200
            gls_chk = resp.json()["global_live_summary"]
            assert gls_chk["degraded"] is False, f"Unexpected degrade on healthy queued read: {gls_chk}"
            assert gls_chk["total_net_worth_usd"] == expected_r4_nw
    finally:
        am.get_account_summary = orig_get_summary  # type: ignore[method-assign]
        _restore_main_account_manager(main_mod, orig)
        main_mod._reset_monitor_executors()
        am.shutdown()










