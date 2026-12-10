"""Comprehensive Round 2 hardening & regression test suite covering ALL P0, P1, and P2 audit items."""

from __future__ import annotations

from datetime import date, datetime, timedelta, timezone
from pathlib import Path
import sqlite3
import types

import pytest
from fastapi.testclient import TestClient

from backend.brokers.base import (
    BrokerAccountBalance,
    BrokerOrderRequest,
    BrokerOrderResult,
    BrokerOrderUpdate,
)
from backend.brokers.paper import MarketDataProvider, PaperBroker
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.database import Database, utc_now_iso
from backend.engine.market_hours import get_nyse_holidays
from backend.engine.strategy_engine import StrategyEngine
from backend.models import (
    CreateBotRequest,
    PoolPatchRequest,
    QueuedCompensationOrder,
    SpotOrderRequest,
    UpdateBotRequest,
)
from backend.notifier import esc, format_event_telegram_html
from backend.secrets_store import SecretsStore
from backend.tests.test_strategy_engine import MockLiveBroker, make_engine, make_live_engine


# ---------------------------------------------------------------------------
# P0-1: Path Traversal blocked in serve_spa + Secrets encrypted outside SQLite
# ---------------------------------------------------------------------------


def test_p0_1_path_traversal_blocked_and_secrets_encrypted_outside_sqlite(tmp_path: Path):
    import backend.main as main_mod

    # 1) Verify SecretsStore encrypts secrets outside SQLite & scrubs legacy DB plaintext
    db_file = tmp_path / "grid_trader.db"
    db = Database(db_file)
    s = db.get_settings()
    s.shioaji_api_key = "SUPER-SECRET-API-KEY-123"
    s.shioaji_secret_key = "SUPER-SECRET-KEY-999"
    s.shioaji_ca_password = "PFX-PASSWORD-777"
    s.shioaji_person_id = "A123456789"
    s.telegram_bot_token = "123456:ABC-DEF-TG-TOKEN"
    db.save_settings(s)

    # Raw SQLite file MUST NOT contain any of the secrets!
    raw_sqlite = db_file.read_bytes()
    for secret in (
        b"SUPER-SECRET-API-KEY-123",
        b"SUPER-SECRET-KEY-999",
        b"PFX-PASSWORD-777",
        b"A123456789",
        b"123456:ABC-DEF-TG-TOKEN",
    ):
        assert secret not in raw_sqlite, f"Plaintext secret leaked into SQLite: {secret!r}"

    # Encrypted store file exists and ALSO does not contain plaintext!
    enc_file = tmp_path / ".gridtrader_secrets.enc"
    assert enc_file.exists()
    raw_enc = enc_file.read_bytes()
    assert b"SUPER-SECRET-API-KEY-123" not in raw_enc

    # Re-opening DB loads secrets back transparently from encrypted store
    db2 = Database(db_file)
    s2 = db2.get_settings()
    assert s2.shioaji_api_key == "SUPER-SECRET-API-KEY-123"
    assert s2.shioaji_ca_password == "PFX-PASSWORD-777"
    assert s2.telegram_bot_token == "123456:ABC-DEF-TG-TOKEN"

    # Tampered ciphertext fails HMAC-SHA256 verification cleanly (never silently corrupts)
    import base64

    store = SecretsStore(tmp_path)
    raw_blob = bytearray(base64.b64decode(enc_file.read_bytes()))
    raw_blob[-1] ^= 0xFF
    enc_file.write_bytes(base64.b64encode(bytes(raw_blob)))
    assert all(v == "" for v in store.load_all().values())

    # 2) Verify HTTP path traversal in serve_spa NEVER serves files outside FRONTEND_DIST
    orig_db, orig_md, orig_eng = main_mod.db, main_mod.market_data, main_mod.engine
    try:
        iso_db, iso_md, iso_eng = make_engine(tmp_path / "iso")
        main_mod.db, main_mod.market_data, main_mod.engine = iso_db, iso_md, iso_eng
        client = TestClient(main_mod.app)
        for evil in (
            "/..%2F..%2Fdata%2Fgrid_trader.db",
            "/..%2F..%2Fbackend%2Fmain.py",
            "/..%5C..%5Cdata%5Cgrid_trader.db",
        ):
            resp = client.get(evil)
            assert b"SQLite format 3" not in resp.content
            assert b"FastAPI entry point" not in resp.content

        # Unknown /api/* returns 404 JSON (NOT index.html!)
        r_api = client.get("/api/nonexistent_endpoint_xyz")
        assert r_api.status_code == 404
        assert r_api.headers["content-type"].startswith("application/json")
    finally:
        main_mod.db, main_mod.market_data, main_mod.engine = orig_db, orig_md, orig_eng


# ---------------------------------------------------------------------------
# P0-2 & P0-9: Timeout/Unknown submit -> NO fabricated ID, NO retry, reconciles
# ---------------------------------------------------------------------------


def test_p0_2_unknown_submit_locks_leg_prevents_retry_and_reconciles(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)

    # First place_order raises / returns status="unknown" with empty broker_order_id
    def unknown_place(req: BrokerOrderRequest) -> BrokerOrderResult:
        live.placed_orders.append(req)
        return BrokerOrderResult(
            broker_order_id="",
            status="unknown",
            fill_price=None,
            notional_usd=0.0,
            fee_usd=0.0,
            message="網路逾時，委託狀態不明",
        )

    live.place_order = unknown_place  # type: ignore[method-assign]

    bot = eng.create_bot(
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
    assert len(live.placed_orders) == 1
    b1 = db.get_bot(bot.id)
    assert b1 is not None and b1.tranches[0].status == "unknown"
    ords = db.list_orders()
    assert len(ords) == 1 and ords[0].status == "unknown" and ords[0].broker_order_id == ""

    # Re-evaluating bots MUST NOT re-fire a duplicate order!
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == 1

    # Now broker trade list reveals the order DID reach the exchange and filled!
    live.list_all_trades = lambda: [  # type: ignore[method-assign]
        BrokerOrderUpdate(
            broker_order_id="REAL-EXCH-999",
            symbol="SMH",
            action="BUY",
            status="filled",
            order_qty=ords[0].quantity,
            filled_qty=ords[0].quantity,
            avg_fill_price=100.0,
            limit_price=ords[0].limit_price,
            message="交易所確認已成交",
        )
    ]
    evs = eng.sync_broker_orders()
    assert any(e.get("event") == "order_filled" for e in evs)
    b2 = db.get_bot(bot.id)
    assert b2 is not None and b2.total_shares == ords[0].quantity
    assert b2.tranches[0].status == "filled"


# ---------------------------------------------------------------------------
# P0-3: Broker-confirmed cancel (cancel_pending locks funds/shares; late fill settles!)
# ---------------------------------------------------------------------------


def test_p0_3_cancel_pending_keeps_locked_and_recovers_late_fill(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)

    # Make cancel_order return True WITHOUT immediately marking broker status == "cancelled"
    # (just like real Shioaji async cancel_order!)
    live.cancel_order = lambda _oid: (True, "撤單請求已送出，等待交易所確認")  # type: ignore[method-assign]

    bot = eng.create_bot(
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
    ord1 = db.list_open_orders()[0]
    res = eng.cancel_order_by_id(ord1.id)
    assert res["status"] == "cancel_pending"

    # Tranche & order remain locked in cancel_pending (NOT reverted to waiting!)
    b_mid = db.get_bot(bot.id)
    assert b_mid is not None and b_mid.tranches[0].status == "cancel_pending"
    assert db.get_order_by_id(ord1.id).status == "cancel_pending"
    assert eng._get_staged_buy_reserved_usd() > 0

    # Evaluating again MUST NOT place a second order while cancel is unconfirmed
    placed_before = len(live.placed_orders)
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == placed_before

    # Exchange actually FILLED the order right before cancel arrived -> late fill settles cleanly!
    live.order_updates[ord1.broker_order_id].status = "filled"
    live.order_updates[ord1.broker_order_id].filled_qty = ord1.quantity
    live.order_updates[ord1.broker_order_id].avg_fill_price = 99.8
    evs = eng.sync_broker_orders()
    assert any(e.get("event") == "order_filled" for e in evs)
    b_after = db.get_bot(bot.id)
    assert b_after is not None and b_after.total_shares == ord1.quantity
    assert b_after.tranches[0].status == "filled"


# ---------------------------------------------------------------------------
# P0-4 & P2-18: update_bot acquires lock, rejects dirty grid, rejects invalid params
# ---------------------------------------------------------------------------


def test_p0_4_and_p2_18_update_bot_validation_and_dirty_grid_guard(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(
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
    # While T1 has an open order, changing budget_usd MUST be rejected!
    with pytest.raises(ValueError, match="在途"):
        eng.update_bot(bot.id, UpdateBotRequest(budget_usd=20000.0))

    # Invalid tp2 <= tp1 MUST raise ValueError (both in Pydantic AND single-field merged check!)
    with pytest.raises(ValueError, match="第 2 階停利"):
        eng.update_bot(bot.id, UpdateBotRequest(tp1_pct=25.0, tp2_pct=20.0))
    with pytest.raises(ValueError, match="第 2 階停利"):
        eng.update_bot(bot.id, UpdateBotRequest(tp1_pct=50.0))

    # Invalid buy_drops_pct (>= 95%) MUST raise ValueError
    with pytest.raises(ValueError):
        eng.update_bot(bot.id, UpdateBotRequest(buy_drops_pct=[0.0, 10.0, 99.0]))


# ---------------------------------------------------------------------------
# P0-5: Manual bot SELL respects free shares & overfill credits cash + alerts
# ---------------------------------------------------------------------------


def test_p0_5_manual_bot_sell_free_shares_and_overfill_cash_credit(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(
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
    o_buy = db.list_open_orders()[0]
    live.order_updates[o_buy.broker_order_id].status = "filled"
    live.order_updates[o_buy.broker_order_id].filled_qty = o_buy.quantity
    live.order_updates[o_buy.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()

    b = db.get_bot(bot.id)
    assert b is not None and b.total_shares == o_buy.quantity

    # Place a manual partial sell for 10 shares -> remains open in live broker
    eng.place_manual_bot_order(bot.id, "SELL", quantity=10)
    assert eng._get_free_bot_sell_shares(db.get_bot(bot.id)) == b.total_shares - 10

    # Attempting to sell more than free shares MUST be blocked!
    with pytest.raises(ValueError, match="超過可賣股數"):
        eng.place_manual_bot_order(bot.id, "SELL", quantity=b.total_shares)

    # Now test overfill settlement: suppose bot only had 5 shares left locally but broker fills 10
    o_sell = [o for o in db.list_open_orders() if o.action == "SELL"][0]
    b_mod = db.get_bot(bot.id)
    b_mod.total_shares = 5
    b_mod.total_cost_basis = 500.0
    db.save_bot(b_mod)

    cash_before = db.get_pools().broker_cash_usd
    notified: list[dict] = []
    eng.on_notify_events = lambda evs: notified.extend(evs)

    live.order_updates[o_sell.broker_order_id].status = "filled"
    live.order_updates[o_sell.broker_order_id].filled_qty = 10
    live.order_updates[o_sell.broker_order_id].avg_fill_price = 120.0
    eng.sync_broker_orders()

    # Overfill MUST credit cash for ALL 10 sold shares AND fire sell_overfill_alert!
    cash_after = db.get_pools().broker_cash_usd + db.get_pools().skimmed_cash_pool_usd
    assert cash_after > cash_before + 1150.0  # Full 10 * $120 minus fees credited!
    assert any(ev.get("event") == "sell_overfill_alert" for ev in notified)


# ---------------------------------------------------------------------------
# P0-6: Tier 3 Trailing Stop bypasses gap-down lock AND reprices intraday
# ---------------------------------------------------------------------------


def test_p0_6_trailing_stop_bypasses_gap_down_lock_and_intraday_reprices(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            tp1_pct=15.0,
            tp2_pct=25.0,
            trailing_stop_pct=8.0,
            immediate_first_tranche=True,
        )
    )
    # Fill buy & mark T1/T2 filled so Tier 3 trailing stop is armed
    o_buy = db.list_open_orders()[0]
    live.order_updates[o_buy.broker_order_id].status = "filled"
    live.order_updates[o_buy.broker_order_id].filled_qty = o_buy.quantity
    live.order_updates[o_buy.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()

    b = db.get_bot(bot.id)
    assert b is not None
    b.tp_tiers[0].status = "filled"
    b.tp_tiers[1].status = "filled"
    b.trailing_armed = True
    b.trailing_high_price = 150.0
    b.tp_tiers[2].status = "armed"
    b.tp_tiers[2].planned_shares = b.total_shares
    b.tp_tiers[2].target_price = 138.0
    db.save_bot(b)

    # Queue an off-hours Tier 3 trailing stop at $138, then market gaps DOWN -15% to $95 (BELOW avg_cost $100!)
    comp = QueuedCompensationOrder(
        id="comp-t3-gap",
        source="bot",
        bot_id=b.id,
        bot_name=b.name,
        symbol="SMH",
        action="SELL",
        order_type="LMT",
        leg_type="tp_tier",
        leg_index=3,
        is_trailing_stop=True,
        quantity=b.total_shares,
        original_trigger_price=138.0,
        max_drop_pct=2.0,
        slippage_limit_pct=0.3,
        execution_mode="full_auto",
        reason="移動停利觸發",
        queued_session="after_hours",
        scheduled_open_tw="22:32",
        created_at=utc_now_iso(),
    )
    db.save_compensation_order(comp)
    md.set_override("SMH", 95.0)
    eng.process_compensation_queue(force_simulate_open=True)

    c_after = db.get_compensation_order("comp-t3-gap")
    # MUST execute immediately (NOT cancelled on avg_cost floor, NOT resting at $138!)
    assert c_after is not None and c_after.status == "executed"
    t3_ords = [o for o in db.list_open_orders() if o.leg_type == "tp_tier" and o.leg_index == 3]
    assert len(t3_ords) == 1 and t3_ords[0].limit_price <= 95.0

    # Now test intraday Tier 3 repricing: age the unfilled T3 order > 60s and drop price to $92.5
    t3_ord = t3_ords[0]
    t3_ord.created_at = (datetime.now(timezone.utc) - timedelta(seconds=90)).isoformat()
    db.save_order(t3_ord)
    md.set_override("SMH", 92.5)
    evs = eng.evaluate_all_bots()
    # Wave 2 (A2): single `exiting` state chases the last real trade down (no attempt cap)
    assert any(e.get("event") == "trailing_exit_repriced" for e in evs)
    assert db.get_bot(bot.id).tp_tiers[2].status == "exiting"
    new_open = [o for o in db.list_open_orders() if o.leg_type == "tp_tier" and o.leg_index == 3]
    assert len(new_open) == 1 and new_open[0].limit_price < t3_ord.limit_price


# ---------------------------------------------------------------------------
# P0-7: Simulated price override CANNOT leak into live/sim broker + clear allowed
# ---------------------------------------------------------------------------


def test_p0_7_override_purged_and_rejected_in_live_broker(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 50.0)
    live.expose_override_quote = True  # type: ignore[attr-defined]
    q = live.get_quote("SMH")
    assert q.is_override is True
    assert eng._is_quote_tradable(q) is False

    # ShioajiUSBroker ignores overrides completely via get_raw_quote_no_override
    sj_broker = ShioajiUSBroker(settings=db.get_settings(), market_data=md)
    q_sj = sj_broker.get_quote("SMH")
    assert q_sj.is_override is False
    assert q_sj.price != 50.0


# ---------------------------------------------------------------------------
# P0-8: Separate DB per broker mode + switch guard + paper reset
# ---------------------------------------------------------------------------


def test_p0_8_separate_dbs_per_broker_mode_and_switch_guard(tmp_path: Path):
    db_path = tmp_path / "grid_trader.db"
    db = Database(db_path)
    md = MarketDataProvider(enable_live_yahoo=False)
    eng = StrategyEngine(db=db, market_data=md)
    md.set_override("SMH", 100.0)

    # Create a bot with shares in Paper mode
    eng.create_bot(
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
    assert len(db.list_bots()) == 1

    # Switching to shioaji_live without confirm_live_switch -> blocked!
    with pytest.raises(ValueError, match="二次確認"):
        eng.validate_broker_mode_switch("shioaji_live", confirm_live_switch=False)

    # Multi-account isolation: with confirm_live_switch=True, switching to shioaji_live is allowed
    # WITHOUT wiping Paper bots, and live mode uses a physically separate SQLite DB with $0 cash!
    eng.validate_broker_mode_switch("shioaji_live", confirm_live_switch=True)
    s = db.get_settings()
    s.broker_type = "shioaji_live"
    db.save_settings(s)
    eng.reload_broker()
    assert db.active_mode == "shioaji_live"
    assert (tmp_path / "grid_trader_paper.db").exists()
    assert (tmp_path / "grid_trader_shioaji_live.db").exists()
    assert db.get_pools().broker_cash_usd == 0.0
    assert db.list_bots() == []

    # Paper reset MUST be refused in live mode!
    with pytest.raises(ValueError):
        eng.reset_paper_sandbox()

    # Switching back to Paper shows original Paper bot is 100% preserved, and reset_paper_sandbox wipes Paper only!
    s_back = db.get_settings()
    s_back.broker_type = "paper"
    db.save_settings(s_back)
    eng.reload_broker()
    assert db.active_mode == "paper"
    assert len(db.list_bots()) == 1
    eng.reset_paper_sandbox()
    assert db.list_bots() == []


# ---------------------------------------------------------------------------
# P0-9: DAY order rollover -> needs_review (NOT auto-cancelled) + manual resolve
# ---------------------------------------------------------------------------


def test_p0_9_day_rollover_marks_needs_review_and_manual_resolve(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(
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
    ord1 = db.list_open_orders()[0]
    # Simulate broker dropping yesterday's order from update_status & list_all_trades
    ord1.submitted_et_date = "2020-01-02"
    db.save_order(ord1)
    live.order_updates.clear()
    live.list_all_trades = lambda: []  # type: ignore[method-assign]

    evs = eng.sync_broker_orders()
    assert any(e.get("event") == "order_needs_review" for e in evs)
    o_after = db.get_order_by_id(ord1.id)
    assert o_after is not None and o_after.status == "needs_review"
    # Bot leg MUST stay locked ("unknown"), NOT auto-reverted to "waiting"!
    assert db.get_bot(bot.id).tranches[0].status == "unknown"

    # Manual resolve unlocks the leg and marks cancelled
    eng.resolve_review_order(ord1.id, action="mark_cancelled", note="已核對大戶投未成交")
    assert db.get_order_by_id(ord1.id).status == "cancelled"
    assert db.get_bot(bot.id).tranches[0].status == "waiting"


# ---------------------------------------------------------------------------
# P0-10: delete_bot refuses unconfirmed cancel & requires explicit transfer for shares
# ---------------------------------------------------------------------------


def test_p0_10_delete_bot_guards_unconfirmed_cancel_and_transfers_shares(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(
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
    # 1) Unconfirmed cancel -> delete_bot MUST refuse!
    live.cancel_order = lambda _oid: (True, "等待確認")  # type: ignore[method-assign]
    with pytest.raises(ValueError, match="未確認撤銷"):
        eng.delete_bot(bot.id)
    assert db.get_bot(bot.id) is not None

    # 2) Fill the buy order -> bot now holds shares
    o1 = db.list_open_orders()[0]
    live.order_updates[o1.broker_order_id].status = "filled"
    live.order_updates[o1.broker_order_id].filled_qty = o1.quantity
    live.order_updates[o1.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()

    # Deleting holding bot without transfer_shares_to_manual=True MUST fail!
    with pytest.raises(ValueError, match="仍持有"):
        eng.delete_bot(bot.id, transfer_shares_to_manual=False)

    # Deleting WITH transfer_shares_to_manual=True migrates shares to manual_positions!
    assert eng.delete_bot(bot.id, transfer_shares_to_manual=True) is True
    assert db.get_bot(bot.id) is None
    mp = db.get_manual_position("SMH")
    assert mp is not None and mp.shares == o1.quantity and mp.avg_cost == 100.0


# ---------------------------------------------------------------------------
# P1-1 & P1-2: Kill Switch cancels ALL open orders (incl. spot) + is_paused persists
# ---------------------------------------------------------------------------


def test_p1_1_and_p1_2_kill_switch_cancels_all_and_pause_persists_across_fills(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    md.set_override("NVDA", 120.0)

    bot = eng.create_bot(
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
    # Make cancel async/unconfirmed so an in-flight order fills AFTER pause!
    orig_cancel = live.cancel_order
    live.cancel_order = lambda _oid: (True, "等待交易所確認")  # type: ignore[method-assign]
    eng.toggle_bot_pause(bot.id)
    assert db.get_bot(bot.id).is_paused is True

    # Late fill arrives while paused -> bot.is_paused and bot.status == "paused" MUST survive!
    o_bot = db.list_open_orders()[0]
    live.order_updates[o_bot.broker_order_id].status = "filled"
    live.order_updates[o_bot.broker_order_id].filled_qty = o_bot.quantity
    live.order_updates[o_bot.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()
    b_after = db.get_bot(bot.id)
    assert b_after is not None and b_after.is_paused is True and b_after.status == "paused"

    # Restore synchronous cancel and verify Kill Switch cancels ALL open orders (incl. spot!)
    live.cancel_order = orig_cancel  # type: ignore[method-assign]

    # Place a manual spot order & trigger emergency_cancel_all_open_orders (Kill Switch)
    eng.place_spot_order(
        SpotOrderRequest(symbol="NVDA", action="BUY", order_type="LMT", quantity=5, limit_price=118.0),
        bypass_rth_queue=True,
    )
    assert len(db.list_open_orders()) == 1
    summary = eng.emergency_cancel_all_open_orders("測試急停全撤")
    assert summary["cancelled"] == 1
    assert db.list_open_orders() == []


# ---------------------------------------------------------------------------
# P1-3 & P1-4: Comp BUY double-buy guard + direct-execution final checks & overdraft alert
# ---------------------------------------------------------------------------


def test_p1_3_and_p1_4_comp_buy_double_guard_and_overdraft_alert(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=True,
        )
    )
    assert len(live.placed_orders) == 1
    assert db.get_bot(bot.id).tranches[0].status == "submitted"
    # Queue a compensation BUY for tranche 1, while tranche 1 ALREADY has a live order at the broker!
    comp = QueuedCompensationOrder(
        id="comp-dup-buy",
        source="bot",
        bot_id=bot.id,
        bot_name=bot.name,
        symbol="SMH",
        action="BUY",
        order_type="LMT",
        leg_type="tranche",
        leg_index=1,
        quantity=25,
        original_trigger_price=100.0,
        execution_mode="full_auto",
        reason="重複測試",
        queued_session="after_hours",
        scheduled_open_tw="22:32",
        created_at=utc_now_iso(),
    )
    db.save_compensation_order(comp)
    eng.process_compensation_queue(force_simulate_open=True)
    # Must be auto-cancelled, NOT double-bought!
    assert db.get_compensation_order("comp-dup-buy").status == "cancelled_user"
    assert len(live.placed_orders) == 1

    # Broker cancels the order by itself -> tranche unlocks. Paused bot MUST NOT re-send it!
    o1 = db.list_open_orders()[0]
    live.order_updates[o1.broker_order_id].status = "cancelled"
    eng.sync_broker_orders()
    b_p = db.get_bot(bot.id)
    assert b_p.tranches[0].status == "waiting"
    b_p.is_paused = True
    b_p.status = "paused"
    db.save_bot(b_p)
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == 1

    # Resume bot & drain cash below order cost -> trigger is blocked by the cash gate, manual buy rejects too!
    b_p.is_paused = False
    b_p.status = "monitoring"
    db.save_bot(b_p)
    pools = db.get_pools()
    pools.broker_cash_usd = 50.0
    db.save_pools(pools)
    eng.evaluate_all_bots()
    with pytest.raises(ValueError, match="不足"):
        eng.place_manual_bot_order(bot.id, "BUY")
    assert len(live.placed_orders) == 1

    # Restore cash -> next tick auto-sends -> drain cash before fill arrives -> negative overdraft alert fires!
    pools.broker_cash_usd = 5000.0
    db.save_pools(pools)
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == 2
    pools.broker_cash_usd = 100.0
    db.save_pools(pools)

    notified: list[dict] = []
    eng.on_notify_events = lambda evs: notified.extend(evs)
    o = db.list_open_orders()[0]
    live.order_updates[o.broker_order_id].status = "filled"
    live.order_updates[o.broker_order_id].filled_qty = o.quantity
    live.order_updates[o.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()
    assert db.get_pools().broker_cash_usd < 0.0  # Real overdraft preserved, NOT clamped to 0!
    assert any(ev.get("event") == "cash_overdraft_alert" for ev in notified)


# ---------------------------------------------------------------------------
# P1-5 & P1-6: Atomic rollback + exact cumulative delta fees & cancelled partial volume
# ---------------------------------------------------------------------------


def test_p1_5_and_p1_6_atomic_rollback_and_cumulative_delta_fees_and_volume(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)

    # 1) Atomic transaction rolls back completely on mid-tx error
    cash_init = db.get_pools().broker_cash_usd
    with pytest.raises(RuntimeError):
        with db.atomic():
            p = db.get_pools()
            p.broker_cash_usd = 1.0
            db.save_pools(p)
            raise RuntimeError("Simulated power failure mid-settlement")
    assert db.get_pools().broker_cash_usd == cash_init

    # 2) Partial fill then cancel: volume preserved in order_fills & delta fees exact!
    # Push monthly volume to $49,000 so a 25-share ($2,500) BUY crosses the $50,000 cap!
    s = db.get_settings()
    s.monthly_fee_cap_usd = 50000.0
    s.fee_rate_pct = 0.08
    s.overflow_fee_rate_pct = 1.0
    s.overflow_min_fee_usd = 10.0
    db.save_settings(s)

    # Record $49,000 prior fill in current month
    db.record_order_fill("ord-prior", "BRK-PRIOR", "QQQ", "BUY", 490, 490, 100.0, 49000.0, 39.2)

    bot = eng.create_bot(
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
    o = db.list_open_orders()[0]
    # Partial fill #1: 5 shares @ $100 ($500 -> still inside $50k cap -> 0.08% = $0.40)
    live.order_updates[o.broker_order_id].status = "partially_filled"
    live.order_updates[o.broker_order_id].filled_qty = 5
    live.order_updates[o.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()
    assert db.get_monthly_traded_volume_usd() == pytest.approx(49500.0, abs=0.01)

    # Partial fill #2: +10 shares (cum 15 @ $100 -> $1,500 total crosses $50k by $500!)
    live.order_updates[o.broker_order_id].filled_qty = 15
    live.order_updates[o.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()
    assert db.get_monthly_traded_volume_usd() == pytest.approx(50500.0, abs=0.01)

    # Remainder cancelled -> partial volume MUST STILL be counted in monthly volume!
    live.order_updates[o.broker_order_id].status = "cancelled"
    eng.sync_broker_orders()
    assert db.get_order_by_id(o.id).status == "cancelled"
    assert db.get_monthly_traded_volume_usd() == pytest.approx(50500.0, abs=0.01)
    # Booked fee for the 15 shares equals exact cumulative fee (NOT double-charged overflow minimum!)
    o_final = db.get_order_by_id(o.id)
    assert o_final.booked_fee_usd == pytest.approx(o_final.fee_usd, abs=0.02)


# ---------------------------------------------------------------------------
# P1-7: Cash reconciliation pending_settlement guard prevents auto-sync corruption
# ---------------------------------------------------------------------------


def test_p1_7_cash_reconcile_skips_auto_sync_when_pending_settlement_nonzero(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    s = db.get_settings()
    s.auto_sync_broker_cash = True
    db.save_settings(s)

    cash_before = db.get_pools().broker_cash_usd
    live.balance = BrokerAccountBalance(
        currency="USD",
        available_cash_usd=cash_before - 5000.0,
        total_cash_usd=cash_before - 5000.0,
        pending_settlement_usd=5000.0,
    )
    recon = eng.reconcile_positions()
    assert recon["cash"]["auto_synced"] is False
    assert db.get_pools().broker_cash_usd == cash_before


# ---------------------------------------------------------------------------
# P1-8, P1-9, P1-11: Shioaji US rules, degraded state, tentative price correction
# ---------------------------------------------------------------------------


def test_p1_8_p1_9_p1_11_shioaji_us_rules_degraded_and_price_correction(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)

    # 1) P1-8: Shioaji mode rejects MKT BUY and ATC+MKT
    with pytest.raises(ValueError, match="買進市價單"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="MKT", quantity=1),
            bypass_rth_queue=True,
        )
    with pytest.raises(ValueError, match="ATC"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="SELL", order_type="MKT", tif="ATC", quantity=1),
            bypass_rth_queue=True,
        )

    # 2) P1-9: ShioajiUSBroker blocks place_order when degraded
    sj = ShioajiUSBroker(settings=db.get_settings(), market_data=md)
    sj._connected = True
    sj._degraded = True
    res_deg = sj.place_order(
        BrokerOrderRequest(symbol="SMH", action="BUY", quantity=1, limit_price=100.0)
    )
    assert res_deg.status == "rejected"

    # 3) P1-11: Tentative fill price corrected once deals arrive!
    bot = eng.create_bot(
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
    o = db.list_open_orders()[0]
    cash_before = db.get_pools().broker_cash_usd
    # First update has tentative price = $100.30 (limit price) while deals haven't arrived
    live.order_updates[o.broker_order_id] = BrokerOrderUpdate(
        broker_order_id=o.broker_order_id,
        symbol="SMH",
        action="BUY",
        status="filled",
        order_qty=o.quantity,
        filled_qty=o.quantity,
        avg_fill_price=100.30,
        deals_qty=0,
        price_is_tentative=True,
    )
    eng.sync_broker_orders()
    assert db.get_order_by_id(o.id).tentative_fill_price is True
    cash_after_tentative = db.get_pools().broker_cash_usd

    # Second update delivers actual deals @ $99.50 -> cash & bot avg_cost adjusted!
    live.order_updates[o.broker_order_id] = BrokerOrderUpdate(
        broker_order_id=o.broker_order_id,
        symbol="SMH",
        action="BUY",
        status="filled",
        order_qty=o.quantity,
        filled_qty=o.quantity,
        avg_fill_price=99.50,
        deals_qty=o.quantity,
        price_is_tentative=False,
    )
    evs = eng.sync_broker_orders()
    assert any(e.get("event") == "order_price_corrected" for e in evs)
    assert db.get_order_by_id(o.id).tentative_fill_price is False
    assert db.get_order_by_id(o.id).fill_price == pytest.approx(99.50, abs=0.01)
    assert db.get_bot(bot.id).avg_cost == pytest.approx(99.50, abs=0.01)
    # Refund of (100.30 - 99.50) * qty (+ fee diff) returned to broker_cash_usd!
    assert db.get_pools().broker_cash_usd > cash_after_tentative
    assert db.get_pools().broker_cash_usd < cash_before


# ---------------------------------------------------------------------------
# P1-12: Missing LMT price & 25% fat-finger collar rejected
# ---------------------------------------------------------------------------


def test_p1_12_spot_lmt_missing_price_and_fat_finger_collar(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    md.set_override("SMH", 100.0)

    # Missing LMT price MUST raise ValueError (never silently use market price!)
    with pytest.raises(ValueError, match="限價"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=5, limit_price=None),
            bypass_rth_queue=True,
        )

    # Fat-finger > 25% deviation MUST raise ValueError!
    with pytest.raises(ValueError, match="胖手指"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=5, limit_price=200.0),
            bypass_rth_queue=True,
        )


# ---------------------------------------------------------------------------
# P1-13: Pools PATCH optimistic locking returns 409 on stale version
# ---------------------------------------------------------------------------


def test_p1_13_pools_patch_optimistic_version_locking(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    p0 = db.get_pools()
    v0 = p0.version

    # Patch emergency_cash_usd with valid version succeeds & increments version
    res = eng.patch_pools(PoolPatchRequest(emergency_cash_usd=25000.0, expected_version=v0))
    assert res["emergency_cash_usd"] == 25000.0
    assert res["version"] == v0 + 1
    assert res["broker_cash_usd"] == p0.broker_cash_usd  # Untouched field preserved!

    # Stale version v0 MUST raise ValueError (mapped to HTTP 409 in main.py)
    with pytest.raises(ValueError, match="版本"):
        eng.patch_pools(PoolPatchRequest(sgov_parked_usd=5000.0, expected_version=v0))


# ---------------------------------------------------------------------------
# P1-14, P2-10, P2-12: WS ?pin= rejected, XFF spoof ignored, global PIN cap, settings bounds & bullet reject
# ---------------------------------------------------------------------------


def test_p1_14_p2_10_p2_12_auth_hardening_and_settings_validation(tmp_path: Path):
    import backend.main as main_mod

    orig_db, orig_md, orig_eng = main_mod.db, main_mod.market_data, main_mod.engine
    main_mod._pin_failures.clear()
    main_mod._global_pin_failures.clear()
    main_mod._pin_verify_cache.clear()
    main_mod._ws_tickets.clear()
    try:
        db, md, eng = make_engine(tmp_path)
        s = db.get_settings()
        s.access_pin_hash = main_mod._hash_pin("9876")
        s.access_pin = ""
        db.save_settings(s)

        main_mod.db = db
        main_mod.market_data = md
        main_mod.engine = eng
        client = TestClient(main_mod.app)

        # 1) Spoofing X-Forwarded-For MUST NOT bypass per-IP rate limit!
        for i in range(8):
            r = client.post(
                "/api/auth/verify",
                json={"pin": "0000"},
                headers={"X-Forwarded-For": f"10.0.0.{i + 1}"},
            )
            assert r.status_code == 401
        r_blocked = client.post(
            "/api/auth/verify",
            json={"pin": "9876"},
            headers={"X-Forwarded-For": "10.0.0.99"},
        )
        assert r_blocked.status_code == 429

        main_mod._pin_failures.clear()
        main_mod._global_pin_failures.clear()
        hdrs = {"X-Access-Pin": "9876"}

        # 2) WebSocket ?pin= query param MUST be rejected (4401); only ?ticket= accepted!
        with pytest.raises(Exception):
            with client.websocket_connect("/ws?pin=9876") as _ws:
                pass
        tk = client.post("/api/auth/ws-ticket", headers=hdrs).json()["ticket"]
        with client.websocket_connect(f"/ws?ticket={tk}") as ws:
            ws.send_text("ping")
            assert ws.receive_json() == {"type": "pong"}

        # 3) P2-10: Out-of-bounds settings rejected (422/400)
        assert client.put("/api/settings", json={"fee_rate_pct": -5.0}, headers=hdrs).status_code in (400, 422)
        assert client.put("/api/settings", json={"broker_type": "invalid_broker"}, headers=hdrs).status_code in (400, 422)
        assert (
            client.put(
                "/api/settings",
                json={"proximity_stage_pct": 5.0, "proximity_withdraw_pct": 2.0},
                headers=hdrs,
            ).status_code
            == 400
        )

        # 4) P2-12: Bullet character inside ANY secret field returns HTTP 400!
        r_bullet = client.put(
            "/api/settings",
            json={"shioaji_api_key": "••••••••"},
            headers=hdrs,
        )
        assert r_bullet.status_code == 400
    finally:
        main_mod.db, main_mod.market_data, main_mod.engine = orig_db, orig_md, orig_eng
        main_mod._pin_failures.clear()
        main_mod._global_pin_failures.clear()
        main_mod._pin_verify_cache.clear()
        main_mod._ws_tickets.clear()


# ---------------------------------------------------------------------------
# P2-1, P2-3, P2-5, P2-7, P2-19: Startup recovery, NYSE 2027-12-31, Paper LMT book, Telegram esc, Manual PnL
# ---------------------------------------------------------------------------


def test_p2_1_startup_recovery_of_stuck_processing_compensations(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    comp = QueuedCompensationOrder(
        id="comp-stuck-1",
        source="spot",
        symbol="SMH",
        action="BUY",
        order_type="LMT",
        leg_type="spot",
        quantity=5,
        original_trigger_price=100.0,
        execution_mode="full_auto",
        status="processing",
        reason="斷電前處理中",
        queued_session="after_hours",
        scheduled_open_tw="22:32",
        created_at=utc_now_iso(),
    )
    db.save_compensation_order(comp)
    evs = eng.recover_on_startup()
    assert any(e.get("event") == "compensation_recovered" for e in evs)
    # No order existed -> safely restored back to queued!
    assert db.get_compensation_order("comp-stuck-1").status == "queued"


def test_p2_3_nyse_holiday_2027_dec_31_is_trading_day():
    # Jan 1, 2028 is Saturday -> NYSE Rule 7.2 does NOT close on Dec 31, 2027!
    holidays_2027 = get_nyse_holidays(2027)
    assert date(2027, 12, 31) not in holidays_2027


def test_p2_5_paper_broker_realistic_limit_order_book(tmp_path: Path):
    md = MarketDataProvider(enable_live_yahoo=False)
    md.set_override("SMH", 100.0)
    broker = PaperBroker(market_data=md)

    # Non-marketable BUY limit @ $95 MUST rest as "submitted" (NOT instantly fill at $95!)
    res = broker.place_order(
        BrokerOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=10, limit_price=95.0)
    )
    assert res.status == "submitted"
    assert res.fill_price is None

    # Price drops to $96 -> still resting!
    md.set_override("SMH", 96.0)
    upd1 = broker.get_order_status(res.broker_order_id)
    assert upd1 is not None and upd1.status == "submitted"

    # Price crosses to $94.50 -> fills!
    md.set_override("SMH", 94.50)
    upd2 = broker.get_order_status(res.broker_order_id)
    assert upd2 is not None and upd2.status == "filled" and upd2.avg_fill_price == 94.50


def test_p2_7_telegram_html_escaping_handles_less_than_equal():
    assert "&lt;=" in esc("價位 <= $100 & > $90")
    html_msg = format_event_telegram_html(
        {
            "event": "trailing_exit_started",
            "symbol": "SMH",
            "reason": "跌幅 <= -3.5% & 出場 <測試>",
        }
    )
    assert html_msg is not None
    assert "<=" not in html_msg
    assert "&lt;=" in html_msg
    assert "&amp;" in html_msg
    assert "&lt;測試&gt;" in html_msg


def test_p2_19_manual_realized_pnl_persists_after_full_close(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    md.set_override("NVDA", 100.0)
    eng.place_spot_order(
        SpotOrderRequest(symbol="NVDA", action="BUY", order_type="LMT", quantity=10, limit_price=100.0),
        bypass_rth_queue=True,
    )
    md.set_override("NVDA", 120.0)
    eng.place_spot_order(
        SpotOrderRequest(symbol="NVDA", action="SELL", order_type="LMT", quantity=10, limit_price=120.0),
        bypass_rth_queue=True,
    )
    # Position row deleted on full exit, YET dashboard total_realized_pnl_usd retains the profit!
    assert db.get_manual_position("NVDA") is None
    snap = eng.get_dashboard_snapshot()
    assert snap["summary"]["total_realized_pnl_usd"] > 190.0
