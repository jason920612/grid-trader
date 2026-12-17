"""Phase 13: semi-auto approval removed. Bots trade directly, so user control must stick and nothing may surprise-buy."""

from __future__ import annotations

import json
from pathlib import Path

import pytest
from fastapi.testclient import TestClient
from pydantic import ValidationError

from backend.brokers.base import BrokerConnectionStatus, BrokerOrderResult
from backend.database import utc_now_iso
from backend.engine.account_manager import AccountManager
from backend.engine.market_hours import target_trading_date_for_session
from backend.models import (
    BotConfig,
    CreateBotRequest,
    PendingSignal,
    PreviewBotRequest,
    QueuedCompensationOrder,
    SpotOrderRequest,
    UpdateBotRequest,
)
from backend.notifier import format_event_telegram_html
from backend.tests.test_custom_etf import _frozen_session
from backend.tests.test_multi_account import _bind_main_account_manager, _restore_main_account_manager
from backend.tests.test_strategy_engine import make_engine, make_live_engine

FRI, MON, TUE = "2026-12-04", "2026-12-07", "2026-12-08"


def _req(**kw) -> CreateBotRequest:
    base = dict(
        symbol="SMH",
        anchor_mode="deep_dip",
        budget_usd=10_000.0,
        tranche_weights=[25, 31, 44],
        buy_drops_pct=[0, 10, 20],
        tp1_pct=20.0,
        tp2_pct=30.0,
        trailing_stop_pct=10.0,
        immediate_first_tranche=True,
    )
    return CreateBotRequest(**{**base, **kw})


def _at(eng, session: str, day: str) -> None:
    eng.get_market_session = lambda *_a, **_k: _frozen_session(session, day)


def _live_with_real_queueing(tmp_path: Path):
    """Live engine whose RTH/off-hours decision follows the frozen session instead of the always-open stub."""
    db, md, live, eng = make_live_engine(tmp_path)
    del eng._must_queue_for_rth
    md.set_override("SMH", 100.0)
    _at(eng, "rth", MON)
    return db, md, live, eng


def _fill_open(live, eng, db, price: float) -> None:
    for o in db.list_open_orders():
        upd = live.order_updates[o.broker_order_id]
        upd.status, upd.filled_qty, upd.avg_fill_price = "filled", o.quantity, price
    eng.sync_broker_orders()


def _armed_paper_bot(tmp_path: Path):
    """Paper bot that sold TP1/TP2 and trails its last shares from a $150 high (stop line $135)."""
    db, md, eng = make_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(_req())
    for px in (122.0, 150.0):
        md.set_override("SMH", px)
        eng.evaluate_all_bots()
    bot = db.get_bot(bot.id)
    assert bot.trailing_armed and bot.tp_tiers[2].status == "armed" and bot.total_shares > 0
    return db, md, eng, bot


# ---------- Semi-auto removal ----------


def test_api_models_default_full_auto_and_reject_semi_auto():
    assert CreateBotRequest(symbol="SMH", budget_usd=5000).execution_mode == "full_auto"
    assert UpdateBotRequest().execution_mode is None
    assert UpdateBotRequest(execution_mode="full_auto").execution_mode == "full_auto"
    with pytest.raises(ValidationError, match="已移除半自動"):
        CreateBotRequest(symbol="SMH", budget_usd=5000, execution_mode="semi_auto")
    with pytest.raises(ValidationError, match="已移除半自動"):
        UpdateBotRequest(execution_mode="semi_auto")


def test_legacy_sqlite_rows_migrate_losslessly_on_startup(tmp_path: Path):
    db, _md, eng, bot = _armed_paper_bot(tmp_path)
    now = utc_now_iso()
    raw_bot = json.loads(bot.model_dump_json())
    raw_bot["execution_mode"] = "semi_auto"
    raw_bot["tranches"][1]["status"] = "pending_approval"
    raw_bot["tp_tiers"][2]["status"] = "pending_approval"
    comp = QueuedCompensationOrder(
        id="comp-legacy", source="bot", bot_id=bot.id, symbol="SMH", action="BUY", leg_type="tranche",
        leg_index=2, quantity=1, original_trigger_price=90.0, reason="legacy", created_at=now,
    )
    raw_comp = {**json.loads(comp.model_dump_json()), "execution_mode": "semi_auto"}
    db.save_compensation_order(comp)
    db.save_signal(
        PendingSignal(
            id="sig-legacy", bot_id=bot.id, bot_name=bot.name, symbol="SMH", action="SELL", leg_type="tp_tier",
            leg_index=3, reason="legacy", quantity=1, trigger_price=135.0, limit_price=134.0,
            estimated_notional=134.0, estimated_fee=0.1, created_at=now,
        )
    )
    with db._tx() as conn:
        conn.execute("UPDATE bots SET data = ? WHERE id = ?", (json.dumps(raw_bot), bot.id))
        conn.execute("UPDATE compensation_queue SET data = ? WHERE id = ?", (json.dumps(raw_comp), comp.id))
        # One unreadable signal row must not stop the healthy rows from being expired
        conn.execute(
            "INSERT INTO pending_signals(id, bot_id, status, data, created_at) VALUES ('sig-bad', ?, 'pending', '{bad', ?)",
            (bot.id, now),
        )

    healthy, corrupt = db.list_bots_safe()
    assert corrupt == [] and [b.id for b in healthy] == [bot.id]

    eng.recover_on_startup()

    assert db.get_signal("sig-legacy").status == "expired"
    assert db.get_compensation_order("comp-legacy").execution_mode == "full_auto"
    with db._tx() as conn:
        assert conn.execute("SELECT COUNT(*) AS n FROM pending_signals WHERE status = 'pending'").fetchone()["n"] == 0
        on_disk = json.loads(conn.execute("SELECT data FROM bots WHERE id = ?", (bot.id,)).fetchone()["data"])
    assert on_disk["execution_mode"] == "full_auto"
    assert on_disk["tranches"][1]["status"] == "waiting"
    assert on_disk["tp_tiers"][2]["status"] == "armed"  # trailing stop protection restored, not just "waiting"
    assert on_disk["total_shares"] == bot.total_shares and on_disk["avg_cost"] == bot.avg_cost


def test_legacy_locked_tier3_without_armed_trailing_unlocks_to_waiting():
    tier = {"tier": 3, "label": "T3", "sell_ratio_pct": 33.4, "status": "pending_approval"}
    bot = BotConfig(id="b", name="b", symbol="SMH", budget_usd=1000, tp_tiers=[tier])
    assert bot.tp_tiers[0].status == "waiting"


def test_rth_buy_and_sell_triggers_go_straight_to_broker(tmp_path: Path):
    db, md, live, eng = _live_with_real_queueing(tmp_path)
    bot = eng.create_bot(_req(immediate_first_tranche=False))
    assert live.placed_orders == []
    eng.evaluate_all_bots()
    assert [(r.action, r.quantity) for r in live.placed_orders] == [("BUY", bot.tranches[0].planned_shares)]
    _fill_open(live, eng, db, 100.0)

    md.set_override("SMH", 121.0)  # beyond TP1 (+20%)
    eng.evaluate_all_bots()
    assert [r.action for r in live.placed_orders] == ["BUY", "SELL"]
    assert db.get_bot(bot.id).tp_tiers[0].status == "submitted"
    assert db.list_signals() == [] and db.list_compensation_orders() == []


def test_offhours_immediate_tranche_waits_then_auto_sends_at_open_with_daily_cap(tmp_path: Path):
    """Wave 2 (A1): the immediate first tranche IS the intent (no queue row): off-hours nothing is sent, at the open it
    buys at most reference +2% and is never doubled."""
    db, md, live, eng = _live_with_real_queueing(tmp_path)
    _at(eng, "after_hours", FRI)
    bot = eng.create_bot(_req())
    assert db.list_compensation_orders(status="queued") == [] and live.placed_orders == []
    tr = db.get_bot(bot.id).tranches[0]
    assert tr.immediate_cap_pct == 2.0 and tr.immediate_anchor_price == 100.0

    _at(eng, "rth", MON)
    md.set_override("SMH", 101.0)
    eng.evaluate_all_bots()
    assert [r.action for r in live.placed_orders] == ["BUY"]
    assert live.placed_orders[0].limit_price <= 102.0
    eng.process_compensation_queue()
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == 1  # never doubled
    assert db.list_signals() == []


def test_offhours_tp_gap_down_rests_real_limit_at_target_then_fills_on_rebound(tmp_path: Path):
    """Wave 2 (A2-comp): no software `resting_limit` — a real limit rests at the $120 TP target."""
    db, md, live, eng = _live_with_real_queueing(tmp_path)
    bot = eng.create_bot(_req())
    _fill_open(live, eng, db, 100.0)
    _at(eng, "pre_market", TUE)
    md.set_override("SMH", 121.0)
    eng.evaluate_all_bots()
    comp = db.list_compensation_orders(status="queued")[0]
    assert (comp.action, comp.leg_index) == ("SELL", 1) and len(live.placed_orders) == 1

    _at(eng, "rth", TUE)
    md.set_override("SMH", 110.0)  # far below the $120 target -> rest AT the target, never dump
    eng.process_compensation_queue()
    assert db.get_compensation_order(comp.id).status == "executed"
    assert live.placed_orders[-1].action == "SELL" and live.placed_orders[-1].limit_price == 120.0
    assert db.get_bot(bot.id).tp_tiers[0].status == "submitted"
    assert db.list_compensation_orders(status="resting_limit") == []

    _fill_open(live, eng, db, 120.5)
    assert db.get_bot(bot.id).tp_tiers[0].status == "filled"
    assert db.list_signals() == []


def test_signal_endpoints_are_retired_and_semi_auto_is_422(tmp_path: Path):
    import backend.main as main_mod

    am = AccountManager(db_path=tmp_path / "gt.db", enable_live_yahoo=False)
    orig = _bind_main_account_manager(main_mod, am)
    main_mod._reset_monitor_executors()
    try:
        client = TestClient(main_mod.app)
        hdr = {"X-Account-Id": "paper", "X-Idempotency-Key": "p13-semi-auto-01"}
        assert client.get("/api/signals", headers=hdr).json() == []
        assert client.get("/api/signals?status=pending", headers=hdr).json() == []
        for verb in ("approve", "dismiss"):
            assert client.post(f"/api/signals/x/{verb}", headers=hdr).status_code == 410
        r = client.post(
            "/api/bots", json={"symbol": "SMH", "budget_usd": 5000, "execution_mode": "semi_auto"}, headers=hdr
        )
        assert r.status_code == 422 and "半自動" in r.text
        dash = client.get("/api/dashboard", headers=hdr).json()
        assert dash["pending_signals"] == [] and dash["summary"]["pending_signals_count"] == 0
        assert am.get_account("paper").db.list_bots() == []
    finally:
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)


# ---------- A user cancel must stick ----------


def test_user_cancelled_buy_is_not_resent_until_next_trading_day(tmp_path: Path):
    db, _md, live, eng = _live_with_real_queueing(tmp_path)
    bot = eng.create_bot(_req())
    res = eng.cancel_order_by_id(db.list_open_orders()[0].id)
    assert res["cancelled_confirmed"] is True and MON in res["message"]
    for _ in range(3):
        eng.evaluate_all_bots()
    assert len(live.placed_orders) == 1  # price is still at the trigger, yet nothing is re-sent
    held = db.get_bot(bot.id).tranches[0]
    assert held.status == "waiting" and held.user_hold_date == MON

    _at(eng, "rth", TUE)
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == 2


def test_async_confirmed_cancel_keeps_hold_and_resume_clears_it(tmp_path: Path):
    db, _md, live, eng = _live_with_real_queueing(tmp_path)
    bot = eng.create_bot(_req())
    order = db.list_open_orders()[0]
    live.cancel_order = lambda _oid: (True, "已受理")  # broker confirms later
    assert eng.cancel_order_by_id(order.id)["cancelled_confirmed"] is False
    update = live.order_updates[order.broker_order_id]
    update.status, update.cancel_quantity = "cancelled", update.order_qty - update.filled_qty
    eng.evaluate_all_bots()
    assert db.get_bot(bot.id).tranches[0].status == "waiting"
    assert len(live.placed_orders) == 1

    eng.toggle_bot_pause(bot.id, paused=True)
    eng.toggle_bot_pause(bot.id, paused=False)
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == 2


def test_user_cancelled_take_profit_is_held_for_the_day(tmp_path: Path):
    db, md, live, eng = _live_with_real_queueing(tmp_path)
    bot = eng.create_bot(_req())
    _fill_open(live, eng, db, 100.0)
    md.set_override("SMH", 121.0)
    eng.evaluate_all_bots()
    eng.cancel_order_by_id(db.list_open_orders()[0].id)
    eng.evaluate_all_bots()
    assert [r.action for r in live.placed_orders] == ["BUY", "SELL"]
    assert db.get_bot(bot.id).tp_tiers[0].user_hold_date == MON
    _at(eng, "rth", TUE)
    eng.evaluate_all_bots()
    assert [r.action for r in live.placed_orders] == ["BUY", "SELL", "SELL"]


def test_user_cancelled_queue_item_is_not_requeued(tmp_path: Path):
    db, _md, live, eng = _live_with_real_queueing(tmp_path)
    _at(eng, "pre_market", MON)
    bot = eng.create_bot(_req(immediate_first_tranche=False))
    eng.evaluate_all_bots()  # off-hours touch of the T1 price -> queued for the open
    item = eng.cancel_compensation_order(db.list_compensation_orders(status="queued")[0].id)
    assert item.status == "cancelled_user" and MON in item.resolution_note
    eng.evaluate_all_bots()
    _at(eng, "rth", MON)
    eng.evaluate_all_bots()
    assert db.list_compensation_orders(status="queued") == [] and live.placed_orders == []
    assert db.get_bot(bot.id).tranches[0].user_hold_date == MON


def _broker_side_cancel(live, db) -> None:
    for o in db.list_open_orders():
        update = live.order_updates[o.broker_order_id]
        update.status, update.cancel_quantity = "cancelled", update.order_qty - update.filled_qty


def test_contract_only_gridtrader_cancel_holds_external_cancel_is_resent(tmp_path: Path):
    """User decision: 直接補回，只有從 GridTrader 取消的才真的取消."""
    db, md, live, eng = _live_with_real_queueing(tmp_path)
    bot = eng.create_bot(_req())

    # BUY: cancelled in the broker app -> no hold, re-sent the same day
    _broker_side_cancel(live, db)
    eng.evaluate_all_bots()
    eng.evaluate_all_bots()
    assert [r.action for r in live.placed_orders] == ["BUY", "BUY"]
    assert db.get_bot(bot.id).tranches[0].user_hold_date is None
    _fill_open(live, eng, db, 100.0)

    # TP1 SELL: same contract
    md.set_override("SMH", 121.0)
    eng.evaluate_all_bots()
    _broker_side_cancel(live, db)
    eng.evaluate_all_bots()
    eng.evaluate_all_bots()
    assert [r.action for r in live.placed_orders[2:]] == ["SELL", "SELL"]
    assert db.get_bot(bot.id).tp_tiers[0].user_hold_date is None

    # The re-sent order cancelled from GridTrader -> really cancelled for the day
    eng.cancel_order_by_id(db.list_open_orders()[0].id)
    for _ in range(3):
        eng.evaluate_all_bots()
    assert len(live.placed_orders) == 4 and db.list_open_orders() == []
    assert db.get_bot(bot.id).tp_tiers[0].user_hold_date == MON


def test_contract_trailing_stop_external_cancel_is_resent_gridtrader_cancel_holds(tmp_path: Path):
    db, md, live, eng = _live_with_real_queueing(tmp_path)
    bot = eng.create_bot(_req())
    _fill_open(live, eng, db, 100.0)
    for px in (121.0, 150.0):
        md.set_override("SMH", px)
        eng.evaluate_all_bots()
        _fill_open(live, eng, db, px)
    eng.evaluate_all_bots()
    assert db.get_bot(bot.id).tp_tiers[2].status == "armed"
    n0 = len(live.placed_orders)

    md.set_override("SMH", 134.0)
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == n0 + 1
    _broker_side_cancel(live, db)
    eng.evaluate_all_bots()
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == n0 + 2

    eng.cancel_order_by_id(db.list_open_orders()[0].id)
    for _ in range(3):
        eng.evaluate_all_bots()
    assert len(live.placed_orders) == n0 + 2
    assert db.get_bot(bot.id).tp_tiers[2].user_hold_date == MON


# ---------- Sell-only mode ----------


def test_buy_paused_stops_buys_but_keeps_take_profit_running(tmp_path: Path):
    db, md, live, eng = _live_with_real_queueing(tmp_path)
    bot = eng.create_bot(_req())
    _fill_open(live, eng, db, 100.0)
    md.set_override("SMH", 89.0)
    eng.evaluate_all_bots()
    assert len(db.list_open_orders()) == 1  # T2 working

    updated = eng.update_bot(bot.id, UpdateBotRequest(buy_paused=True))
    assert updated.buy_paused and not updated.is_paused and updated.status == "holding"
    assert db.list_open_orders() == []
    md.set_override("SMH", 78.0)
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == 2

    md.set_override("SMH", 121.0)
    eng.evaluate_all_bots()
    assert live.placed_orders[-1].action == "SELL"
    eng.cancel_order_by_id(db.list_open_orders()[0].id)

    md.set_override("SMH", 89.0)
    eng.update_bot(bot.id, UpdateBotRequest(buy_paused=False))
    eng.evaluate_all_bots()
    assert live.placed_orders[-1].action == "BUY"


def test_buy_paused_cancels_queued_open_buy(tmp_path: Path):
    db, _md, live, eng = _live_with_real_queueing(tmp_path)
    _at(eng, "pre_market", MON)
    bot = eng.create_bot(_req(immediate_first_tranche=False))
    eng.evaluate_all_bots()
    comp_id = db.list_compensation_orders(status="queued")[0].id
    eng.update_bot(bot.id, UpdateBotRequest(buy_paused=True))
    assert db.get_compensation_order(comp_id).status == "cancelled_user"
    # Even a row that slipped back into the queue is refused at the open
    stray = db.get_compensation_order(comp_id).model_copy(update={"id": "comp-stray", "status": "queued"})
    db.save_compensation_order(stray)
    _at(eng, "rth", MON)
    eng.process_compensation_queue()
    assert db.get_compensation_order("comp-stray").status == "cancelled_user"
    assert live.placed_orders == []


def test_manual_sell_all_never_rebuys_while_exiting_or_after_flat(tmp_path: Path):
    db, md, live, eng = _live_with_real_queueing(tmp_path)
    bot = eng.create_bot(_req())
    _fill_open(live, eng, db, 100.0)
    eng.place_manual_bot_order(bot.id, "SELL")
    assert live.placed_orders[-1].action == "SELL"
    md.set_override("SMH", 85.0)  # T2 trigger hit while the exit order is still working
    eng.evaluate_all_bots()
    assert [r.action for r in live.placed_orders] == ["BUY", "SELL"]

    _fill_open(live, eng, db, live.placed_orders[-1].limit_price)
    flat = db.get_bot(bot.id)
    assert flat.total_shares == 0 and flat.cycle_count == 2 and flat.buy_paused
    md.set_override("SMH", 70.0)  # new-cycle triggers all hit
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == 2


# ---------- Reservations fire only on their own trading day ----------


def test_reservation_missed_by_kill_switch_rolls_forward_and_counts_a_trading_day(tmp_path: Path):
    """Wave 2 (A1/A11): a reservation whose day passed is never dropped — it rolls to the next real trading day
    (manual intents count the day against their 30-day limit) and fires there."""
    db, _md, live, eng = _live_with_real_queueing(tmp_path)
    _at(eng, "pre_market", MON)
    q = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", quantity=5, order_type="LMT", limit_price=100.0)
    )
    comp_id = q["compensation"]["id"]
    assert q["compensation"]["target_et_date"] == MON
    s = db.get_settings()
    s.kill_switch = True
    db.save_settings(s)
    _at(eng, "rth", MON)
    assert eng.process_compensation_queue() == []
    s.kill_switch = False
    db.save_settings(s)

    _at(eng, "rth", TUE)
    eng.process_compensation_queue()
    assert len(live.placed_orders) == 1 and live.placed_orders[0].limit_price <= 100.0
    item = db.get_compensation_order(comp_id)
    assert item.status == "executed" and item.target_et_date == TUE and item.intent_days_used == 1


def test_reservation_survives_outage_within_its_own_day(tmp_path: Path):
    db, _md, live, eng = _live_with_real_queueing(tmp_path)
    _at(eng, "pre_market", MON)
    eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", quantity=5, order_type="LMT", limit_price=100.0)
    )
    online = live.get_status
    live.get_status = lambda: BrokerConnectionStatus(
        broker_type="shioaji_live", connected=False, account_id="", mode_label="LIVE", message="斷線"
    )
    _at(eng, "rth", MON)
    eng.process_compensation_queue()
    assert live.placed_orders == []
    live.get_status = online
    eng.process_compensation_queue()
    assert len(live.placed_orders) == 1


@pytest.mark.parametrize("market", ["US", "TW"])
def test_target_trading_date_matches_real_calendar(market: str):
    """Real sessions (not frozen fakes): weekend and after-close reservations target the next trading day."""
    from datetime import datetime, timezone

    from backend.engine import market_hours as mh

    cases = {
        "US": [((2026, 12, 4, 22, 0), MON), ((2026, 12, 5, 15, 0), MON), ((2026, 12, 7, 12, 0), MON), ((2026, 12, 7, 16, 0), MON)],
        "TW": [((2026, 12, 4, 7, 0), MON), ((2026, 12, 5, 4, 0), MON), ((2026, 12, 7, 0, 0), MON), ((2026, 12, 7, 3, 0), MON)],
    }[market]
    fn = mh.get_us_market_session if market == "US" else mh.get_tw_market_session
    for parts, expected in cases:
        sess = fn(datetime(*parts, tzinfo=timezone.utc))
        assert target_trading_date_for_session(sess, market) == expected, (parts, sess.session)


# ---------- Trailing stop must still hold at the open ----------


@pytest.mark.parametrize("open_price, sells", [(140.0, False), (130.0, True), (100.0, True)])
def test_offhours_trailing_stop_only_sells_if_still_below_line_at_open(tmp_path: Path, open_price: float, sells: bool):
    """Wave 2 (A2): an off-hours print through the line enters the single `exiting` state (no queue row); at the
    open a rebound above the line reverts to `armed`, otherwise the exit sells."""
    db, md, eng, bot = _armed_paper_bot(tmp_path)
    s = db.get_settings()
    s.enforce_rth_in_paper = True
    db.save_settings(s)
    _at(eng, "pre_market", MON)
    md.set_override("SMH", 134.0)  # thin off-hours print through the $135 line
    eng.evaluate_all_bots()
    assert db.list_compensation_orders(status="queued") == []
    t3 = db.get_bot(bot.id).tp_tiers[2]
    assert t3.status == "exiting" and t3.exit_active and db.list_open_orders() == []

    _at(eng, "rth", MON)
    md.set_override("SMH", open_price)
    evs = eng.evaluate_all_bots()
    after = db.get_bot(bot.id)
    if sells:
        assert after.total_shares == 0
        return
    assert after.total_shares == bot.total_shares and after.tp_tiers[2].status == "armed"
    rev = next(e for e in evs if e.get("event") == "trailing_exit_reverted")
    assert "續抱" in format_event_telegram_html(rev)
    md.set_override("SMH", 134.0)  # still protected: a real intraday break sells
    eng.evaluate_all_bots()
    assert db.get_bot(bot.id).total_shares == 0


# ---------- Plans that buy everything, or nothing ----------


def test_preview_discloses_tranches_that_buy_immediately(tmp_path: Path):
    _db, md, eng = make_engine(tmp_path)
    md.set_override("SMH", 70.0)

    def prev(**kw):
        return eng.preview_bot(PreviewBotRequest(symbol="SMH", budget_usd=10_000, reference_high=100.0, **kw))

    all_in = prev(anchor_mode="swing_high", buy_drops_pct=[6, 13, 21])
    assert all_in["immediate_tranches"] == [1, 2, 3]
    assert all_in["immediate_cost_usd"] > 8_000
    assert prev(anchor_mode="swing_high", buy_drops_pct=[6, 13, 40])["immediate_tranches"] == [1, 2]
    assert prev(anchor_mode="deep_dip", buy_drops_pct=[0, 10, 20])["immediate_tranches"] == [1]
    waiting = prev(anchor_mode="deep_dip", buy_drops_pct=[5, 10, 20])
    assert waiting["immediate_tranches"] == [] and waiting["immediate_cost_usd"] == 0


def test_bot_that_could_never_trade_is_refused(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    md.set_override("SMH", 600.0)
    with pytest.raises(ValueError, match="永遠不會下單"):
        eng.create_bot(_req(budget_usd=2_000.0))  # T1 = $500 < 1 share
    with pytest.raises(ValueError, match="每批皆不足 1 股"):
        eng.create_bot(_req(budget_usd=300.0))
    assert db.list_bots() == []
    # swing_high tranches are independent, so a 0-share T1 is still a working bot
    assert eng.create_bot(_req(budget_usd=2_000.0, anchor_mode="swing_high", buy_drops_pct=[6, 13, 21],
                               reference_high=600.0, immediate_first_tranche=False)).id


# ---------- Taiwan minimum-fee split must not leave the first tranche half-built ----------


def _tw_engine(tmp_path: Path, statuses: list[str]):
    ctx = AccountManager(db_path=tmp_path / "tw.db", enable_live_yahoo=False).get_account("paper_tw")
    eng = ctx.engine
    s = ctx.db.get_settings()
    s.enforce_rth_in_paper = True
    s.velocity_guard_enabled = False
    ctx.db.save_settings(s)
    pools = ctx.db.get_pools()
    pools.broker_cash_usd = 1_000_000.0
    ctx.db.save_pools(pools)
    ctx.market_data.set_override("2330", 100.0)
    sent: list = []

    def _place(req):
        sent.append(req)
        st = statuses[min(len(sent), len(statuses)) - 1]
        return BrokerOrderResult(
            broker_order_id="" if st == "unknown" else f"TW-{len(sent)}", status=st,
            fill_price=req.limit_price if st == "filled" else None, notional_usd=0.0, fee_usd=0.0, message=st,
        )

    eng.broker.place_order = _place
    return ctx, eng, sent


TW_REQ = dict(symbol="2330", budget_usd=151_000.0, tranche_weights=[100], buy_drops_pct=[5])


def test_tw_immediate_tranche_sends_every_split_leg(tmp_path: Path):
    ctx, eng, sent = _tw_engine(tmp_path, ["filled"])
    _at(eng, "rth", MON)
    bot = eng.create_bot(_req(**TW_REQ))  # trigger is 5% below market: later ticks would never buy the rest
    assert len(sent) >= 2 and sum(r.quantity for r in sent) == bot.tranches[0].planned_shares
    assert bot.tranches[0].status == "filled" and bot.total_shares == bot.tranches[0].planned_shares


def test_tw_open_tranche_rests_every_split_leg_at_its_price(tmp_path: Path):
    """Wave 2 (A5): TW never queues bot legs — when the session opens the tranche rests as real ROD orders at its
    own trigger price, whole lots + odd remainder together."""
    ctx, eng, sent = _tw_engine(tmp_path, ["filled", "filled", "submitted"])  # the stub fills blindly: TPs only rest
    _at(eng, "pre_market", MON)
    bot = eng.create_bot(_req(**{**TW_REQ, "immediate_first_tranche": False}))
    eng.evaluate_all_bots()
    assert sent == [] and ctx.db.list_compensation_orders(status="queued") == []
    _at(eng, "rth", MON)
    eng.evaluate_all_bots()
    buys = [r for r in sent if r.action == "BUY"]
    planned = bot.tranches[0].planned_shares
    assert [r.quantity for r in buys] == [(planned // 1000) * 1000, planned % 1000]
    assert all(r.limit_price == bot.tranches[0].trigger_price for r in buys)
    assert ctx.db.get_bot(bot.id).total_shares == planned


def test_tw_split_sends_common_and_odd_lots_and_notifies_every_leg(tmp_path: Path):
    ctx, eng, sent = _tw_engine(tmp_path, ["submitted"])
    notified: list[dict] = []
    eng.on_notify_events = notified.extend
    _at(eng, "rth", MON)
    bot = eng.create_bot(_req(**TW_REQ))
    qtys = [r.quantity for r in sent]
    assert any(q >= 1000 for q in qtys) and any(q < 1000 for q in qtys)
    assert sum(qtys) == bot.tranches[0].planned_shares
    assert bot.tranches[0].status == "submitted"  # what the create-bot toast reads
    subs = [e for e in notified if e["event"] == "order_submitted"]
    assert [e["order"]["quantity"] for e in subs] == qtys
    assert all(str(q) in format_event_telegram_html(e) for q, e in zip(qtys, subs))
    eng.evaluate_all_bots()
    assert len(sent) == len(qtys)  # legs still working: nothing doubled


def test_tw_split_unknown_leg_reports_first_leg_and_stops(tmp_path: Path):
    ctx, eng, sent = _tw_engine(tmp_path, ["unknown"])
    notified: list[dict] = []
    eng.on_notify_events = notified.extend
    _at(eng, "rth", MON)
    bot = eng.create_bot(_req(**{**TW_REQ, "budget_usd": 300_000.0, "immediate_first_tranche": False}))
    tr = ctx.db.get_bot(bot.id).tranches[0]
    res = eng._execute_buy_all_legs(bot, tr, 2500, 100.0, "拆單測試")
    assert [r.quantity for r in sent] == [2000]  # the odd remainder (500) is never sent after an unknown leg
    assert res["event"] == "order_unknown"
    assert [e["event"] for e in res["split_results"]] == ["order_unknown"]
    assert [e["event"] for e in notified] == ["order_unknown"]
    assert ctx.db.get_bot(bot.id).tranches[0].status == "unknown"


def test_tw_create_bot_unknown_second_leg_still_notifies_first(tmp_path: Path):
    _ctx, eng, sent = _tw_engine(tmp_path, ["submitted", "unknown"])
    notified: list[dict] = []
    eng.on_notify_events = notified.extend
    _at(eng, "rth", MON)
    bot = eng.create_bot(_req(**TW_REQ))
    assert len(sent) == 2 and bot.tranches[0].status == "unknown"
    by_kind = {e["event"]: e["order"]["quantity"] for e in notified}
    assert by_kind == {"order_submitted": sent[0].quantity, "order_unknown": sent[1].quantity}


def test_tw_split_stops_at_unknown_leg_and_locks_tranche(tmp_path: Path):
    ctx, eng, sent = _tw_engine(tmp_path, ["filled", "unknown"])
    _at(eng, "rth", MON)
    bot = eng.create_bot(_req(**{**TW_REQ, "budget_usd": 300_000.0}))
    assert len(sent) == 2
    assert ctx.db.get_bot(bot.id).tranches[0].status == "unknown"
    eng.evaluate_all_bots()
    assert len([r for r in sent if r.action == "BUY"]) == 2  # the locked tranche is never re-sent
