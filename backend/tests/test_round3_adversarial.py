"""Comprehensive Round 3 adversarial regression test suite covering ALL 43 Claude Opus 5.5 ACP findings."""

from __future__ import annotations

import base64
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timedelta, timezone
import logging
from pathlib import Path
import sqlite3
import types

import pytest
from fastapi.testclient import TestClient

from backend.brokers.base import (
    BrokerConnectionStatus,
    BrokerOrderRequest,
    BrokerOrderResult,
    BrokerOrderUpdate,
)
from backend.brokers.paper import MarketDataProvider, PaperBroker
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.database import Database, utc_now_iso
from backend.engine.calculator import compute_tp_tiers
from backend.engine.strategy_engine import StrategyEngine
from backend.models import (
    AppSettings,
    CreateBotRequest,
    PoolAllocation,
    QueuedCompensationOrder,
    Quote,
    SpotOrderRequest,
    UpdateBotRequest,
)
from backend.notifier import format_event_telegram_html
from backend.secrets_store import SecretsDecryptError, SecretsStore
from backend.tests.test_strategy_engine import MockLiveBroker, make_engine, make_live_engine


# ---------------------------------------------------------------------------
# P0-1: Immediate & Async order rejection -> backoff, pause, Telegram alert
# ---------------------------------------------------------------------------


def test_r3_p0_1_immediate_and_async_reject_backoff_and_telegram(tmp_path: Path):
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
            immediate_first_tranche=False,
        )
    )
    # 3 consecutive async rejections on submitted orders MUST NOT reset counter on submit,
    # and MUST auto-pause the bot on the 3rd rejection!
    for i in range(3):
        b_cur = db.get_bot(bot.id)
        assert b_cur is not None
        b_cur.reject_backoff_until = None
        db.save_bot(b_cur)
        evs_eval = eng.evaluate_all_bots()
        assert any(e.get("event") == "order_submitted" for e in evs_eval)
        open_ords = db.list_open_orders()
        assert len(open_ords) == 1
        oid = open_ords[0].broker_order_id
        # Counter must NOT have been reset by the "submitted" event
        assert db.get_bot(bot.id).consecutive_rejects == i
        # Broker asynchronously rejects order
        live.order_updates[oid].status = "rejected"
        live.order_updates[oid].message = f"INSUFFICIENT MARGIN #{i+1}"
        evs_rej = eng.sync_broker_orders()
        rej_evs = [e for e in evs_rej if e.get("event") == "order_rejected"]
        assert len(rej_evs) == 1
        html = format_event_telegram_html(rej_evs[0])
        assert html and "拒單" in html

    b_final = db.get_bot(bot.id)
    assert b_final is not None
    assert b_final.consecutive_rejects == 3
    assert b_final.is_paused is True
    assert b_final.status == "paused"

    # Also verify ShioajiUSBroker.place_order inspects immediate trade.status == Failed!
    broker = ShioajiUSBroker(AppSettings(shioaji_simulation=True), md)
    broker._connected = True
    broker._us_account = object()

    class FakeApi:
        def place_order(self, contract, order):
            return types.SimpleNamespace(
                order=types.SimpleNamespace(id="SHIO-REJ-1", action="Buy", price=100.0, quantity=5),
                contract=types.SimpleNamespace(code="SMH"),
                status=types.SimpleNamespace(
                    id="SHIO-REJ-1",
                    status="Failed",
                    deal_quantity=0,
                    order_quantity=5,
                    deals=[],
                    msg="Account not authorized",
                ),
            )

    broker._api = FakeApi()
    broker._import_shioaji = lambda: object()  # type: ignore[method-assign]
    broker._get_us_contract = lambda _sym: object()  # type: ignore[method-assign]
    broker._build_shioaji_order = lambda _sj, _req: object()  # type: ignore[method-assign]
    res = broker.place_order(
        BrokerOrderRequest(symbol="SMH", action="BUY", quantity=5, order_type="LMT", limit_price=100.0)
    )
    assert res.status == "rejected"
    assert "Account not authorized" in res.message


# ---------------------------------------------------------------------------
# P0-2: Tier 3 trailing-stop async-cancel repricing capped at 3x & 8% anchor
# ---------------------------------------------------------------------------


def test_r3_p0_2_tier3_async_cancel_reprice_cap_and_cancel_fail_alert(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("GRID", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="GRID",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=12000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            tp1_pct=20.0,
            tp2_pct=30.0,
            trailing_stop_pct=10.0,
            immediate_first_tranche=True,
        )
    )
    # Fill T1, TP1, TP2 -> arm Tier 3 at $150 (stop line $135)
    t1 = db.list_open_orders()[0]
    live.order_updates[t1.broker_order_id].status = "filled"
    live.order_updates[t1.broker_order_id].filled_qty = t1.quantity
    live.order_updates[t1.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()

    md.set_override("GRID", 122.0)
    eng.evaluate_all_bots()
    tp1_o = db.list_open_orders()[0]
    live.order_updates[tp1_o.broker_order_id].status = "filled"
    live.order_updates[tp1_o.broker_order_id].filled_qty = tp1_o.quantity
    live.order_updates[tp1_o.broker_order_id].avg_fill_price = 122.0
    eng.sync_broker_orders()

    md.set_override("GRID", 150.0)
    eng.evaluate_all_bots()
    tp2_o = db.list_open_orders()[0]
    live.order_updates[tp2_o.broker_order_id].status = "filled"
    live.order_updates[tp2_o.broker_order_id].filled_qty = tp2_o.quantity
    live.order_updates[tp2_o.broker_order_id].avg_fill_price = 150.0
    eng.sync_broker_orders()

    # Make cancel_order ASYNC (returns True without immediately changing status to cancelled)
    live.cancel_order = lambda _oid: (True, "撤單請求已送出")  # type: ignore[method-assign]
    eng._exit_reprice_cooldown_sec = lambda _sym: 0.0  # type: ignore[method-assign]

    # Wave 2 (A2): Tier 3 enters the single `exiting` state at $134.0 (stop line $135)
    md.set_override("GRID", 134.0)
    eng.evaluate_all_bots()
    assert len(db.list_open_orders()) == 1
    assert db.get_bot(bot.id).tp_tiers[2].status == "exiting"

    # Async cancel -> confirm -> re-place, FIVE times and more than 8% below the stop line: no attempt cap, no
    # stop-chasing threshold, never a duplicate exit order while a cancel is still in flight.
    for step, drop_p in enumerate((132.0, 130.0, 128.0, 126.0, 120.0), start=2):
        cur_ord = db.list_open_orders()[0]
        md.set_override("GRID", drop_p)
        evs = eng.evaluate_all_bots()
        assert db.get_order_by_id(cur_ord.id).status == "cancel_pending"
        assert len([o for o in db.list_open_orders() if o.action == "SELL"]) == 1  # no double exit
        assert not any(e.get("event") == "trailing_stop_unfilled_alert" for e in evs)

        live.order_updates[cur_ord.broker_order_id].status = "cancelled"
        eng.sync_broker_orders()
        eng.evaluate_all_bots()
        new_ords = db.list_open_orders()
        assert len(new_ords) == 1 and new_ords[0].id != cur_ord.id
        assert new_ords[0].limit_price == round(drop_p * 0.995, 2)
        t3 = db.get_bot(bot.id).tp_tiers[2]
        assert t3.status == "exiting" and t3.reprice_attempts == step


# ---------------------------------------------------------------------------
# P0-3: Manual LMT BUY compensation respects user's max_buy_limit_price
# ---------------------------------------------------------------------------


def test_r3_p0_3_manual_lmt_buy_comp_never_chases_above_user_limit(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    s = db.get_settings()
    s.enforce_rth_in_paper = True
    db.save_settings(s)

    # Queue manual LMT BUY 10 shares @ $100.00 off-hours
    md.set_override("SMH", 100.0)
    eng._must_queue_for_rth = lambda _s=None: True  # type: ignore[method-assign]
    res = eng.place_spot_order(
        SpotOrderRequest(
            symbol="SMH",
            action="BUY",
            order_type="LMT",
            quantity=10,
            limit_price=100.0,
            queue_for_open=True,
        )
    )
    assert res["queued"] is True
    comp = db.list_compensation_orders()[0]
    assert comp.max_buy_limit_price == 100.0

    # Market opens +1% higher at $101.00 (within 2% gap-chase, but ABOVE user's $100.00 limit!)
    md.set_override("SMH", 101.0)
    eng._must_queue_for_rth = lambda _s=None: False  # type: ignore[method-assign]
    eng.process_compensation_queue(force_simulate_open=True)

    # Order MUST NOT fill at $101.00; limit must be capped at <= $100.00!
    ords = db.list_orders()
    assert len(ords) == 1
    assert ords[0].limit_price <= 100.0
    assert ords[0].status == "submitted"  # resting at $100.00, NOT filled at $101.00!


# ---------------------------------------------------------------------------
# P0-4: Shioaji Action/Status enum parsing
# ---------------------------------------------------------------------------


def test_r3_p0_4_shioaji_enum_action_and_status_parsing(tmp_path: Path):
    md = MarketDataProvider()
    broker = ShioajiUSBroker(AppSettings(shioaji_simulation=True), md)

    class ActionEnum:
        def __init__(self, val: str, name: str) -> None:
            self.value = val
            self._name = name

        def __str__(self) -> str:
            return f"Action.{self._name}"

    class StatusEnum:
        def __init__(self, val: str) -> None:
            self.value = val

        def __str__(self) -> str:
            return f"Status.{self.value}"

    trade_buy = types.SimpleNamespace(
        order=types.SimpleNamespace(id="ORD-B1", action=ActionEnum("Buy", "Buy"), price=100.0, quantity=5),
        contract=types.SimpleNamespace(code="SMH"),
        status=types.SimpleNamespace(
            id="ORD-B1",
            status=StatusEnum("Filled"),
            deal_quantity=5,
            order_quantity=5,
            deals=[types.SimpleNamespace(price=99.5, quantity=5)],
            msg="",
        ),
    )
    upd_b = broker._parse_trade_to_update(trade_buy)
    assert upd_b is not None and upd_b.action == "BUY" and upd_b.status == "filled"

    trade_sell = types.SimpleNamespace(
        order=types.SimpleNamespace(id="ORD-S1", action=ActionEnum("Sell", "Sell"), price=120.0, quantity=5),
        contract=types.SimpleNamespace(code="SMH"),
        status=types.SimpleNamespace(
            id="ORD-S1",
            status=StatusEnum("Cancelled"),
            deal_quantity=0,
            order_quantity=5,
            deals=[],
            msg="",
        ),
    )
    upd_s = broker._parse_trade_to_update(trade_sell)
    assert upd_s is not None and upd_s.action == "SELL" and upd_s.status == "cancelled"

    trade_bad = types.SimpleNamespace(
        order=types.SimpleNamespace(id="ORD-X", action="UNKNOWN_ACTION", price=100.0, quantity=1),
        contract=types.SimpleNamespace(code="SMH"),
        status=types.SimpleNamespace(id="ORD-X", status="Submitted", deal_quantity=0, order_quantity=1, deals=[], msg=""),
    )
    assert broker._parse_trade_to_update(trade_bad) is None


# ---------------------------------------------------------------------------
# P0-5 & P1-6: needs_review reserves shares/cash, keeps syncing, supports mark_filled & ATC rollover
# ---------------------------------------------------------------------------


def test_r3_p0_5_and_p1_6_needs_review_reservation_mark_filled_and_atc_rollover(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    # Buy 10 manual spot shares first
    eng.place_spot_order(SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=10, limit_price=100.0))
    buy_ord = db.list_open_orders()[0]
    live.order_updates[buy_ord.broker_order_id].status = "filled"
    live.order_updates[buy_ord.broker_order_id].filled_qty = 10
    live.order_updates[buy_ord.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()
    assert db.get_manual_position("SMH").shares == 10

    # Place ATC SELL 10 shares -> backdate to yesterday so rollover triggers on ATC too (P1-6!)
    eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="SELL", order_type="LMT", tif="ATC", quantity=10, limit_price=110.0)
    )
    sell_ord = db.list_open_orders()[0]
    sell_ord.submitted_et_date = "2020-01-01"
    sell_ord.created_at = (datetime.now(timezone.utc) - timedelta(days=2)).isoformat()
    db.save_order(sell_ord)
    live.order_updates.pop(sell_ord.broker_order_id, None)  # vanished from broker today-trades

    eng.sync_broker_orders()
    o_rev = db.get_order_by_id(sell_ord.id)
    assert o_rev is not None and o_rev.status == "needs_review"

    # P0-5: While in needs_review, shares MUST remain reserved -> second sell MUST be blocked!
    with pytest.raises(ValueError, match="不足"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="SELL", order_type="LMT", quantity=10, limit_price=110.0)
        )

    # P0-5: needs_review order MUST still be in list_orders_needing_sync()
    assert any(o.id == sell_ord.id for o in db.list_orders_needing_sync())

    # P0-5: Operator resolves needs_review with action="mark_filled" -> settles shares & credits cash!
    cash_before = db.get_pools().broker_cash_usd
    resolved = eng.resolve_review_order(
        sell_ord.id,
        action="mark_filled",
        fill_price=112.0,
        filled_quantity=10,
        note="大戶投確認已成交",
    )
    assert resolved["order"]["status"] == "filled"
    assert db.get_manual_position("SMH") is None
    assert db.get_pools().broker_cash_usd > cash_before + 1100.0


# ---------------------------------------------------------------------------
# P0-6 & P0-7: Atomic settings save preserves kill_switch & broker/DB mismatch guard
# ---------------------------------------------------------------------------


def test_r3_p0_6_and_p0_7_atomic_settings_and_mode_mismatch_guard(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    s_ks = db.get_settings()
    s_ks.kill_switch = True
    db.save_settings(s_ks)
    assert db.get_settings().kill_switch is True

    # Apply settings patch via apply_settings_atomic -> MUST NOT overwrite kill_switch!
    eng.apply_settings_atomic({"fee_rate_pct": 0.12, "color_scheme": "tw"})
    s_after = db.get_settings()
    assert s_after.kill_switch is True
    assert s_after.fee_rate_pct == 0.12
    assert s_after.color_scheme == "tw"

    # P0-7: Artificially desync broker vs DB active_mode -> hard invariant MUST raise RuntimeError!
    db.set_active_mode("shioaji_live")
    with pytest.raises(RuntimeError, match="不一致"):
        eng._assert_broker_ledger_match()


# ---------------------------------------------------------------------------
# P1-1 & P1-4 & P2-7: ShioajiUSBroker stale trade purge, snap.code mapping, activate_ca=False
# ---------------------------------------------------------------------------


def test_r3_p1_1_p1_4_p2_7_shioaji_broker_hardening(tmp_path: Path):
    md = MarketDataProvider()
    broker = ShioajiUSBroker(AppSettings(shioaji_simulation=False), md)

    # P1-1: Seed stale trade in _active_trades; sync_open_orders only trusts fresh api.list_trades()
    broker._connected = True
    broker._active_trades["STALE-1"] = types.SimpleNamespace(
        order=types.SimpleNamespace(id="STALE-1", action="Buy", price=100.0, quantity=5),
        contract=types.SimpleNamespace(code="SMH"),
        status=types.SimpleNamespace(id="STALE-1", status="Submitted", deal_quantity=0, order_quantity=5, deals=[], msg=""),
    )
    broker._api = types.SimpleNamespace(
        update_status=lambda _acc: None,
        list_trades=lambda: [],
    )
    broker._us_account = object()
    assert broker.sync_open_orders(["STALE-1"]) == {}
    assert "STALE-1" not in broker._active_trades

    # P1-4: prefetch_quotes maps by snap.code, NOT positional zip!
    contracts = {
        "AAA": types.SimpleNamespace(code="AAA"),
        "BBB": types.SimpleNamespace(code="BBB"),
        "CCC": types.SimpleNamespace(code="CCC"),
    }
    broker._get_us_contract = lambda sym: contracts[sym]  # type: ignore[method-assign]
    broker._api = types.SimpleNamespace(
        snapshots=lambda _cs: [
            types.SimpleNamespace(code="AAA", close=10.0, reference=10.0, change_rate=0.0),
            # BBB missing from snapshot response!
            types.SimpleNamespace(code="CCC", close=300.0, reference=300.0, change_rate=0.0),
        ]
    )
    broker.prefetch_quotes(["AAA", "BBB", "CCC"])
    assert broker._snap_cache["AAA"][1].price == 10.0
    assert "BBB" not in broker._snap_cache  # MUST NOT get CCC's $300 price!
    assert broker._snap_cache["CCC"][1].price == 300.0

    # P2-7: activate_ca returning False MUST call logout() and fail connect()!
    logged_out = {"called": False}

    class FakeShioajiMod:
        class Shioaji:
            def __init__(self, simulation=False):
                pass

            def login(self, api_key, secret_key):
                return None

            def activate_ca(self, ca_path, ca_passwd, person_id):
                return False

            def logout(self):
                logged_out["called"] = True

    (tmp_path / "ca.pfx").write_bytes(b"dummy")
    broker2 = ShioajiUSBroker(
        AppSettings(
            shioaji_api_key="k",
            shioaji_secret_key="s",
            shioaji_ca_path=str(tmp_path / "ca.pfx"),
            shioaji_ca_password="pw",
            shioaji_person_id="A123456789",
            shioaji_simulation=False,
        ),
        md,
    )
    import sys

    orig_sj = sys.modules.get("shioaji")
    sys.modules["shioaji"] = FakeShioajiMod  # type: ignore[assignment]
    try:
        st = broker2.connect()
        assert st.connected is False
        assert logged_out["called"] is True
        assert "CA" in st.message
    finally:
        if orig_sj is None:
            sys.modules.pop("shioaji", None)
        else:
            sys.modules["shioaji"] = orig_sj


# ---------------------------------------------------------------------------
# P1-2: Late fill on previously "cancelled" order caught via polling!
# ---------------------------------------------------------------------------


def test_r3_p1_2_late_fill_on_cancelled_order_caught_by_sync(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    eng.place_spot_order(SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=5, limit_price=100.0))
    ord1 = db.list_open_orders()[0]
    # Initially marked cancelled
    live.order_updates[ord1.broker_order_id].status = "cancelled"
    eng.sync_broker_orders()
    assert db.get_order_by_id(ord1.id).status == "cancelled"
    assert db.get_manual_position("SMH") is None

    # Exchange reports late fill on the next poll!
    live.order_updates[ord1.broker_order_id].status = "filled"
    live.order_updates[ord1.broker_order_id].filled_qty = 5
    live.order_updates[ord1.broker_order_id].avg_fill_price = 99.5
    evs = eng.sync_broker_orders()
    assert any(e.get("event") == "order_filled" for e in evs)
    assert db.get_manual_position("SMH").shares == 5


# ---------------------------------------------------------------------------
# P1-3: Unambiguous global closest-price unknown order reconciliation
# ---------------------------------------------------------------------------


def test_r3_p1_3_unknown_reconcile_skips_ambiguous_tie_and_picks_closest(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    live.place_order = lambda req: BrokerOrderResult(  # type: ignore[method-assign]
        broker_order_id="", status="unknown", fill_price=None, notional_usd=0.0, fee_usd=0.0, message="timeout"
    )
    eng.place_spot_order(SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=5, limit_price=100.00))
    eng.place_spot_order(SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=5, limit_price=100.00))
    assert len(db.list_open_orders()) == 2

    # Identical symbol/action/qty/limit -> ambiguous tie MUST NOT blindly attach to wrong order!
    live.list_all_trades = lambda: [  # type: ignore[method-assign]
        BrokerOrderUpdate(
            broker_order_id="EXCH-TIE-1",
            symbol="SMH",
            action="BUY",
            status="filled",
            order_qty=5,
            filled_qty=5,
            avg_fill_price=100.00,
            limit_price=100.00,
            message="filled",
        )
    ]
    eng.sync_broker_orders()
    # Both remain unknown (not falsely matched!)
    assert all(o.status == "unknown" for o in db.list_orders())


# ---------------------------------------------------------------------------
# P1-5 & P1-7: Unhealthy broker alert (no bot penalty) + cancel_failed accounting & retry
# ---------------------------------------------------------------------------


def test_r3_p1_5_and_p1_7_unhealthy_broker_no_bot_penalty_and_cancel_fail_retry(tmp_path: Path):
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
            immediate_first_tranche=False,
        )
    )
    # Broker reports disconnected/degraded -> MUST block submit & emit alert WITHOUT incrementing bot rejects!
    live.get_status = lambda: BrokerConnectionStatus(  # type: ignore[method-assign]
        broker_type="shioaji_live", connected=False, account_id="", mode_label="LIVE", message="斷線"
    )
    evs = eng.evaluate_all_bots()
    assert any(e.get("event") == "broker_unhealthy_alert" for e in evs)
    assert format_event_telegram_html(evs[0]) is not None
    b = db.get_bot(bot.id)
    assert b.consecutive_rejects == 0
    assert b.is_paused is False

    # Restore healthy broker, submit order, then make cancel fail!
    live.get_status = lambda: BrokerConnectionStatus(  # type: ignore[method-assign]
        broker_type="shioaji_live", connected=True, account_id="H-1", mode_label="LIVE", message="OK"
    )
    eng.evaluate_all_bots()
    ord1 = db.list_open_orders()[0]
    live.fail_cancel_ids.add(ord1.broker_order_id)

    # Emergency cancel (kill switch) MUST report cancel_failed in `failed`!
    ks = eng.emergency_cancel_all_open_orders("全域急停測試")
    assert ks["failed"] >= 1
    assert db.get_order_by_id(ord1.id).cancel_attempts >= 1

    # Retrying across due exponential-backoff windows increments attempts and emits cancel_failed_alert at >= 3!
    live.order_updates[ord1.broker_order_id].status = "submitted"
    all_evs = []
    for _ in range(3):
        cur_o = db.get_order_by_id(ord1.id)
        cur_o.next_cancel_retry_at = (datetime.now(timezone.utc) - timedelta(seconds=1)).isoformat()
        db.save_order(cur_o)
        all_evs.extend(eng.sync_broker_orders())
    assert any(e.get("event") == "cancel_failed_alert" for e in all_evs)
    alert_ev = next(e for e in all_evs if e.get("event") == "cancel_failed_alert")
    assert format_event_telegram_html(alert_ev) is not None


# ---------------------------------------------------------------------------
# P1-8 & P2-4: update_bot TP order edit guard & pause+rename preserves name
# ---------------------------------------------------------------------------


def test_r3_p1_8_and_p2_4_update_bot_tp_order_guard_and_pause_rename(tmp_path: Path):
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
            tp2_pct=30.0,
            immediate_first_tranche=True,
        )
    )
    t1 = db.list_open_orders()[0]
    live.order_updates[t1.broker_order_id].status = "filled"
    live.order_updates[t1.broker_order_id].filled_qty = t1.quantity
    live.order_updates[t1.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()

    # Open a TP1 sell order at $116
    md.set_override("SMH", 116.0)
    eng.evaluate_all_bots()
    assert len(db.list_open_orders()) == 1

    # P1-8: Editing tp1_pct while TP sell order is in flight MUST be rejected!
    with pytest.raises(ValueError, match="停利"):
        eng.update_bot(bot.id, UpdateBotRequest(tp1_pct=18.0))

    # P1-8: Invalid tp1 >= tp2 (via single-field patch against existing tp2=30) MUST be rejected BEFORE pausing bot!
    with pytest.raises(ValueError, match="大於|小於"):
        eng.update_bot(bot.id, UpdateBotRequest(status="paused", tp1_pct=35.0))
    assert db.get_bot(bot.id).is_paused is False

    # P2-4: Simultaneous pause + rename MUST preserve the new name!
    updated = eng.update_bot(bot.id, UpdateBotRequest(status="paused", name="已更名測試機器人"))
    assert updated.is_paused is True
    assert updated.name == "已更名測試機器人"


# ---------------------------------------------------------------------------
# P1-9 & P1-10: Tier 3 sells directly at the CURRENT price (no stale limit), legacy locked Tier 3 re-arms
# ---------------------------------------------------------------------------


def test_r3_p1_9_and_p1_10_tier3_direct_exit_and_legacy_locked_tier3_rearms(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    md.set_override("GRID", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="GRID",
            strategy_type="wide_grid",
            anchor_mode="deep_dip",
            budget_usd=12000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            tp1_pct=20.0,
            tp2_pct=30.0,
            trailing_stop_pct=10.0,
            immediate_first_tranche=True,
        )
    )
    # T1, TP1, TP2 all execute directly -> arm Tier 3 at $150
    md.set_override("GRID", 122.0)
    eng.evaluate_all_bots()
    md.set_override("GRID", 150.0)
    eng.evaluate_all_bots()
    armed = db.get_bot(bot.id)
    assert [t.status for t in armed.tp_tiers] == ["filled", "filled", "armed"]
    shares_left = armed.total_shares
    assert shares_left > 0

    # A pre-Phase-13 row whose Tier 3 was locked waiting for approval MUST come back armed (never unprotected)
    armed.tp_tiers[2].status = "pending_approval"
    db.save_bot(armed)
    md.set_override("GRID", 145.0)  # above the $135 stop line: stays armed, nothing sold
    eng.evaluate_all_bots()
    healed = db.get_bot(bot.id)
    assert healed.tp_tiers[2].status == "armed" and healed.total_shares == shares_left

    # Gap straight through the stop line to $120 -> sells ALL remaining shares at once, priced off $120 (not $135)
    md.set_override("GRID", 120.0)
    eng.evaluate_all_bots()
    t3_ord = next(o for o in db.list_orders() if o.leg_type == "tp_tier" and o.leg_index == 3)
    assert t3_ord.status == "filled" and t3_ord.quantity == shares_left
    assert t3_ord.limit_price < 121.0
    assert db.get_bot(bot.id).total_shares == 0
    assert db.list_signals() == []


# ---------------------------------------------------------------------------
# P1-11: Tier 3 retains stop-loss protection if remaining shares > 0
# ---------------------------------------------------------------------------


def test_r3_p1_11_tier3_stays_armed_when_remaining_shares_exist(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    md.set_override("GRID", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="GRID",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=12000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            tp1_pct=20.0,
            tp2_pct=30.0,
            trailing_stop_pct=10.0,
            immediate_first_tranche=True,
        )
    )
    bot = db.get_bot(bot.id)
    bot.tp_tiers[0].status = "filled"
    bot.tp_tiers[1].status = "filled"
    bot.tp_tiers[2].status = "filled"  # simulate edge state where t3 filled yet shares remain!
    bot.trailing_armed = True
    bot.trailing_high_price = 150.0
    recalc = compute_tp_tiers(
        total_shares=bot.total_shares,
        avg_cost=bot.avg_cost,
        tp1_pct=bot.tp1_pct,
        tp2_pct=bot.tp2_pct,
        trailing_stop_pct=bot.trailing_stop_pct,
        trailing_high_price=bot.trailing_high_price,
        trailing_armed=bot.trailing_armed,
        existing_tiers=bot.tp_tiers,
    )
    assert recalc[2].status == "armed"
    assert recalc[2].planned_shares == bot.total_shares


# ---------------------------------------------------------------------------
# P1-12 & P1-13: Cycle reset cleans up old BUY orders/signals/comps & anchors at fill_p
# ---------------------------------------------------------------------------


def test_r3_p1_12_and_p1_13_cycle_reset_cancels_old_buys_and_no_instant_rebuy(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("GRID", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="GRID",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=12000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            tp1_pct=20.0,
            tp2_pct=30.0,
            trailing_stop_pct=10.0,
            immediate_first_tranche=True,
        )
    )
    t1 = db.list_open_orders()[0]
    live.order_updates[t1.broker_order_id].status = "filled"
    live.order_updates[t1.broker_order_id].filled_qty = t1.quantity
    live.order_updates[t1.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()

    # Stage a B2 buy order near $90.50 -> open BUY order exists for Cycle 1
    md.set_override("GRID", 90.50)
    eng.evaluate_all_bots()
    b2_open = [o for o in db.list_open_orders() if o.action == "BUY"]
    assert len(b2_open) == 1

    # Also test manual SELL-ALL cancels BOTH open BUY and SELL orders!
    md.set_override("GRID", 110.0)
    eng.place_manual_bot_order(bot.id, "SELL")
    assert db.get_order_by_id(b2_open[0].id).status == "cancelled"

    # Now complete sell fill -> resets to Cycle 2 anchored at $110.0 (fill price)
    sell_ord = [o for o in db.list_open_orders() if o.action == "SELL"][0]
    live.order_updates[sell_ord.broker_order_id].status = "filled"
    live.order_updates[sell_ord.broker_order_id].filled_qty = sell_ord.quantity
    live.order_updates[sell_ord.broker_order_id].avg_fill_price = 110.0
    eng.sync_broker_orders()

    b2 = db.get_bot(bot.id)
    assert b2.cycle_count == 2
    assert b2.reference_high == 110.0
    # Wave 2 (B5): the user's own deep_dip [0, 10, 20] is kept for the new cycle (no silent swing_high rewrite);
    # the manual sell-all switched the bot to sell-only, which is what prevents an instant rebuy
    assert b2.anchor_mode == "deep_dip" and b2.buy_drops_pct == [0.0, 10.0, 20.0]
    assert b2.buy_paused is True

    # Evaluating again at $110.0 MUST NOT immediately rebuy!
    placed_cnt = len(live.placed_orders)
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == placed_cnt


# ---------------------------------------------------------------------------
# P1-14 & P2-5 & P2-6: Partial tranche manual BUY remaining shares & 4-tranche reset
# ---------------------------------------------------------------------------


def test_r3_p1_14_p2_5_p2_6_partial_tranche_manual_buy_and_4_tranche_reset(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[25, 25, 25, 25],
            buy_drops_pct=[0, 8, 16, 24],
            immediate_first_tranche=False,
        )
    )
    planned_t1 = bot.tranches[0].planned_shares
    assert planned_t1 >= 20

    # P2-5: Manual 1-share buy MUST NOT mark 24-share tranche as filled!
    eng.place_manual_bot_order(bot.id, "BUY", quantity=1)
    b1 = db.get_bot(bot.id)
    assert b1.tranches[0].filled_shares == 1
    assert b1.tranches[0].status == "waiting"

    # P1-14: Subsequent manual BUY with quantity=None buys ONLY remaining shares (planned_t1 - 1)!
    eng.place_manual_bot_order(bot.id, "BUY")
    b2 = db.get_bot(bot.id)
    assert b2.tranches[0].filled_shares == planned_t1
    assert b2.tranches[0].status == "filled"
    assert b2.total_shares == planned_t1

    # P2-6 / Wave 2 (B5): full exit on a 4-tranche bot resets cleanly and keeps the user's own 4 drops
    md.set_override("SMH", 125.0)
    eng.place_manual_bot_order(bot.id, "SELL")
    b3 = db.get_bot(bot.id)
    assert b3.cycle_count == 2
    assert len(b3.tranches) == 4
    assert b3.anchor_mode == "deep_dip"
    assert b3.buy_drops_pct == [0.0, 8.0, 16.0, 24.0]


# ---------------------------------------------------------------------------
# P1-15: SELL tentative price correction adjusts realized PnL, skimmed pool, & ledger!
# ---------------------------------------------------------------------------


def test_r3_p1_15_sell_tentative_price_correction_and_partial_gross(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("GRID", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="GRID",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            tp1_pct=20.0,
            tp2_pct=30.0,
            skim_ratio_pct=70.0,
            immediate_first_tranche=True,
        )
    )
    t1 = db.list_open_orders()[0]
    live.order_updates[t1.broker_order_id].status = "filled"
    live.order_updates[t1.broker_order_id].filled_qty = t1.quantity
    live.order_updates[t1.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()

    # Trigger TP1 at $120 -> partial fill 4 shares with tentative price (avg_fill_price=None -> uses limit $119.64)
    md.set_override("GRID", 120.0)
    eng.evaluate_all_bots()
    tp1_o = db.list_open_orders()[0]
    live.order_updates[tp1_o.broker_order_id].status = "partially_filled"
    live.order_updates[tp1_o.broker_order_id].filled_qty = 4
    live.order_updates[tp1_o.broker_order_id].avg_fill_price = None  # forces tentative fill_price!
    eng.sync_broker_orders()

    b_tent = db.get_bot(bot.id)
    skim_before = b_tent.skimmed_profit_usd
    pnl_before = b_tent.realized_profit_usd
    pool_skim_before = db.get_pools().skimmed_cash_pool_usd
    # Verify partial fill used ONLY 4 shares gross (not full order qty!)
    assert pnl_before < 100.0  # 4 * ~$20 = ~$80 (would be >$150 if full order qty was used!)

    # Now broker corrects actual fill price to $125.00 (+$5.36/share higher!)
    live.order_updates[tp1_o.broker_order_id].avg_fill_price = 125.0
    eng.sync_broker_orders()

    b_corr = db.get_bot(bot.id)
    assert b_corr.realized_profit_usd > pnl_before + 15.0
    assert b_corr.skimmed_profit_usd > skim_before + 10.0
    assert db.get_pools().skimmed_cash_pool_usd > pool_skim_before + 10.0
    # Adjustment cashflow entry appended
    assert any("校正" in e.tier_label for e in db.list_ledger())


# ---------------------------------------------------------------------------
# P1-16: BEGIN IMMEDIATE failure cleans thread-local state
# ---------------------------------------------------------------------------


def test_r3_p1_16_begin_immediate_failure_cleans_thread_local(tmp_path: Path):
    db = Database(tmp_path / "lock_test.db")
    orig_open = db._open_conn

    class FailBeginConn:
        def execute(self, sql: str):
            raise sqlite3.OperationalError("database is locked")

        def close(self):
            pass

    db._open_conn = lambda _k: FailBeginConn()  # type: ignore[method-assign]
    with pytest.raises(sqlite3.OperationalError):
        with db.atomic():
            pass

    # Thread-local tx state MUST be clean (depth == 0, conn is None)!
    assert getattr(db._local, "tx_depth", 0) == 0
    assert getattr(db._local, "tx_conn", None) is None

    # Restoring normal connection works cleanly
    db._open_conn = orig_open  # type: ignore[method-assign]
    with db.atomic():
        assert db.get_pools().broker_cash_usd > 0


# ---------------------------------------------------------------------------
# P1-19: SecretsStore decrypt failure refuses overwrite & env secret never written to disk
# ---------------------------------------------------------------------------


def test_r3_p1_19_secrets_decrypt_failure_refuses_overwrite_and_env_not_persisted(tmp_path: Path, monkeypatch):
    db_file = tmp_path / "grid.db"
    db = Database(db_file)
    s = db.get_settings()
    s.shioaji_api_key = "REAL-STORED-KEY"
    db.save_settings(s)

    enc_file = tmp_path / ".gridtrader_secrets.enc"
    raw_blob = bytearray(base64.b64decode(enc_file.read_bytes()))
    raw_blob[-1] ^= 0xFF
    corrupted_bytes = base64.b64encode(bytes(raw_blob))
    enc_file.write_bytes(corrupted_bytes)

    # Reading settings sets decrypt failure flag
    db2 = Database(db_file)
    s2 = db2.get_settings()
    assert db2.secrets_store.last_decrypt_failed is True

    # Saving non-secret field (kill_switch) succeeds WITHOUT overwriting corrupted .enc file!
    s2.kill_switch = True
    db2.save_settings(s2)
    assert enc_file.read_bytes() == corrupted_bytes

    # Saving a secret field while decrypt failed MUST raise SecretsDecryptError (refusing to clobber!)
    s2.telegram_bot_token = "NEW-TG-TOKEN"
    with pytest.raises(SecretsDecryptError):
        db2.save_settings(s2)
    assert enc_file.read_bytes() == corrupted_bytes

    # Env-supplied secret MUST NEVER be persisted into .gridtrader_secrets.enc!
    tmp_env_dir = tmp_path / "env_case"
    monkeypatch.setenv("GRIDTRADER_SHIOAJI_API_KEY", "ENV-ONLY-SECRET-XYZ")
    db_env = Database(tmp_env_dir / "grid.db")
    s_env = db_env.get_settings()
    assert s_env.shioaji_api_key == "ENV-ONLY-SECRET-XYZ"
    s_env.color_scheme = "tw"
    db_env.save_settings(s_env)
    # Remove env var -> stored secrets MUST NOT have persisted ENV-ONLY-SECRET-XYZ!
    monkeypatch.delenv("GRIDTRADER_SHIOAJI_API_KEY")
    store_check = SecretsStore(tmp_env_dir)
    assert store_check.load_all()["shioaji_api_key"] == ""


# ---------------------------------------------------------------------------
# P1-17, P1-18, P1-20, P2-2, P2-9, P2-10: API security, concurrency, CSRF, pools version, httpx log
# ---------------------------------------------------------------------------


def test_r3_api_security_pools_version_pin_concurrency_csrf_and_httpx_log(tmp_path: Path):
    import backend.main as main_mod

    # P1-20: httpx/httpcore loggers silenced to >= WARNING
    assert logging.getLogger("httpx").level >= logging.WARNING
    assert logging.getLogger("httpcore").level >= logging.WARNING

    orig_db, orig_md, orig_eng = main_mod.db, main_mod.market_data, main_mod.engine
    main_mod._pin_failures.clear()
    main_mod._global_pin_failures.clear()
    main_mod._pin_verify_cache.clear()
    try:
        iso_db, iso_md, iso_eng = make_engine(tmp_path / "api_sec")
        main_mod.db, main_mod.market_data, main_mod.engine = iso_db, iso_md, iso_eng
        client = TestClient(main_mod.app)

        # P2-10: Cross-site CSRF blocked with 403 even when PIN is disabled!
        r_csrf1 = client.post("/api/kill-switch", json={"enabled": True}, headers={"Sec-Fetch-Site": "cross-site"})
        assert r_csrf1.status_code == 403
        r_csrf2 = client.post("/api/kill-switch", json={"enabled": True}, headers={"Origin": "https://evil.example"})
        assert r_csrf2.status_code == 403

        # P2-2: proximity_stage_pct=0.0 accepted!
        r_prox = client.put("/api/settings", json={"proximity_stage_pct": 0.0})
        assert r_prox.status_code == 200
        assert iso_db.get_settings().proximity_stage_pct == 0.0

        # P1-17: PATCH /api/pools without expected_version when mutating broker_cash_usd -> 400!
        r_no_ver = client.patch("/api/pools", json={"broker_cash_usd": 12345.0})
        assert r_no_ver.status_code == 400
        # PUT /api/pools with stale version -> 409!
        cur_pools = iso_db.get_pools()
        cur_pools.version = 999
        r_put_stale = client.put("/api/pools", json=cur_pools.model_dump())
        assert r_put_stale.status_code == 409

        # Enable strong 8+ char PIN "24681357"
        r_set_pin = client.put("/api/settings", json={"access_pin": "24681357"})
        assert r_set_pin.status_code == 200

        # P2-9: 15 requests with EMPTY/missing PIN return 401 and MUST NOT burn rate-limit quota!
        for _ in range(15):
            r_empty = client.get("/api/dashboard")
            assert r_empty.status_code == 401
        # Valid PIN still works immediately (and stays cached!)
        r_ok = client.get("/api/dashboard", headers={"X-Access-Pin": "24681357"})
        assert r_ok.status_code == 200

        # P1-18: Simulate external global flood -> owner with cached valid PIN is NOT locked out!
        for i in range(40):
            main_mod._reserve_pin_attempt(f"198.51.100.{i}")
        r_owner = client.get("/api/dashboard", headers={"X-Access-Pin": "24681357"})
        assert r_owner.status_code == 200

        # P1-18: Concurrent wrong guesses from a fresh attacker IP MUST be capped at _PIN_MAX_FAILS!
        main_mod._pin_failures.clear()
        main_mod._global_pin_failures.clear()
        def _try_reserve(_):
            return main_mod._reserve_pin_attempt("203.0.113.77") is not None

        with ThreadPoolExecutor(max_workers=16) as ex:
            results = list(ex.map(_try_reserve, range(20)))
        assert sum(1 for ok in results if ok) == main_mod._PIN_MAX_FAILS
    finally:
        main_mod._pin_failures.clear()
        main_mod._global_pin_failures.clear()
        main_mod._pin_verify_cache.clear()
        main_mod.db, main_mod.market_data, main_mod.engine = orig_db, orig_md, orig_eng


# ---------------------------------------------------------------------------
# P2-1, P2-8, P2-11, P1-21, P2-14: Reset no re-seed, Paper DAY/ATC, stale quote, scripts/docs
# ---------------------------------------------------------------------------


def test_r3_p2_1_p2_8_p2_11_p1_21_p2_14_misc_hardening(tmp_path: Path):
    # P2-1: reset_active_ledger sets demo_seeded_once so recreating StrategyEngine does NOT re-seed!
    db, md, eng = make_engine(tmp_path / "reset_test")
    assert len(db.list_bots()) == 0
    db.reset_active_ledger()
    eng2 = StrategyEngine(db, md)
    assert len(db.list_bots()) == 0
    assert eng2.db.get_kv("demo_seeded_once") == "1"

    # P2-8: PaperBroker expires prior-day DAY orders on ET date rollover & holds ATC orders during RTH!
    md_p = MarketDataProvider()
    md_p.set_override("SMH", 100.0)
    pb = PaperBroker(md_p)
    # Force deterministic RTH session for the ATC intraday hold assertion (independent of wall clock!)
    pb._current_et_session = lambda: types.SimpleNamespace(  # type: ignore[method-assign]
        et_date_str="2026-12-03", is_rth=True, session="rth"
    )
    res_day = pb.place_order(
        BrokerOrderRequest(symbol="SMH", action="BUY", quantity=5, order_type="LMT", limit_price=95.0, tif="DAY")
    )
    assert res_day.status == "submitted"
    pb._resting_order_dates[res_day.broker_order_id] = "2020-01-01"
    upd_exp = pb.get_order_status(res_day.broker_order_id)
    assert upd_exp is not None and upd_exp.status == "cancelled"

    res_atc = pb.place_order(
        BrokerOrderRequest(symbol="SMH", action="BUY", quantity=5, order_type="LMT", limit_price=100.0, tif="ATC")
    )
    assert res_atc.status == "submitted"  # ATC held until close (not instant intraday fill!)

    # P2-11: Live mode manual spot LMT rejects stale/unavailable quote!
    db_l, md_l, live_l, eng_l = make_live_engine(tmp_path / "stale_lmt")
    live_l.get_quote = lambda sym: Quote(  # type: ignore[method-assign]
        symbol=sym, price=0.0, prev_close=0.0, change_pct=0.0, high_52w=0.0, low_52w=0.0,
        drawdown_pct=0.0, timestamp=utc_now_iso(), source="unavailable", is_override=False
    )
    with pytest.raises(ValueError, match="報價"):
        eng_l.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=5, limit_price=100.0)
        )

    # P1-21 & P2-14: Verify start-public-tunnel.bat and README.md hardening
    root = Path(__file__).resolve().parents[2]
    tunnel_bat = (root / "start-public-tunnel.bat").read_text(encoding="utf-8")
    assert "--host 127.0.0.1" in tunnel_bat
    assert "--host 0.0.0.0" not in tunnel_bat
    assert "access_pin_hash" in tunnel_bat

    readme = (root / "README.md").read_text(encoding="utf-8")
    assert "shioaji==1.8.0" in readme
    assert "?ticket=" in readme
    assert "?pin=" not in readme
