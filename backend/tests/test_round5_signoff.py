"""Round 5 zero-issue sign-off regression test suite covering ALL 12 Claude Opus 5.5 Round 3 findings."""

from __future__ import annotations

from datetime import datetime, timedelta, timezone
from decimal import Decimal
from pathlib import Path
import types

import pytest
from fastapi.testclient import TestClient

from backend.brokers.base import (
    BrokerAccountBalance,
    BrokerOrderRequest,
    BrokerOrderResult,
    BrokerOrderUpdate,
)
from backend.brokers.paper import PaperBroker
from backend.database import utc_now_iso
from backend.engine.market_hours import get_us_market_session
from backend.models import (
    CreateBotRequest,
    OrderRecord,
    QueuedCompensationOrder,
    SpotOrderRequest,
)
from backend.tests.test_round4_convergence import _setup_armed_tier3
from backend.tests.test_strategy_engine import make_engine, make_live_engine


def _reverse_current(eng, order_id, note=""):
    revision = eng.db.get_order_by_id(order_id).review_revision()
    return eng.reverse_manual_fill(order_id, note=note, expected_revision=revision)


# ---------------------------------------------------------------------------
# P1-1: Reversal clears filled_quantity & order_fills so re-entry AND
# subsequent broker sync fills both settle cleanly with exact monthly volume!
# ---------------------------------------------------------------------------


def test_r5_p1_1_reverse_then_reenter_and_reverse_then_broker_sync_fill(tmp_path: Path):
    # Scenario A: Mistaken manual fill @ $90 -> reverse -> re-enter @ $99 -> monthly volume exact!
    db, md, live, eng = make_live_engine(tmp_path / "p1_1_a")
    md.set_override("SMH", 100.0)
    cash_init = db.get_pools().broker_cash_usd

    ord_a = OrderRecord(
        id="ord-p1-1a",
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
        quantity=10,
        limit_price=100.0,
        notional_usd=1000.0,
        fee_usd=0.80,
        status="unknown",
        submitted_et_date=eng.get_market_session().et_date_str,
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db.save_order(ord_a)

    # 1) Wrong manual fill @ $90
    eng.resolve_review_order(ord_a.id, action="mark_filled", fill_price=90.0, filled_quantity=10)
    assert db.get_manual_position("SMH").shares == 10
    assert abs(db.get_monthly_traded_volume_usd() - 900.0) < 0.02

    # 2) Reverse mistaken manual fill
    _reverse_current(eng, ord_a.id, note="輸入錯誤改沖銷")
    rev_o = db.get_order_by_id(ord_a.id)
    assert rev_o.status == "needs_review"
    assert rev_o.filled_quantity == 0
    assert rev_o.cum_filled_value_usd == 0.0
    assert rev_o.booked_fee_usd == 0.0
    assert rev_o.manually_filled is False
    assert rev_o.manual_fill_reversed is True
    assert db.get_manual_position("SMH") is None
    assert abs(db.get_pools().broker_cash_usd - cash_init) < 0.02
    assert abs(db.get_monthly_traded_volume_usd() - 0.0) < 0.02

    # 3) Re-enter CORRECT manual fill @ $99 -> MUST SUCCEED with exact volume ($990, NOT $1890)!
    eng.resolve_review_order(ord_a.id, action="mark_filled", fill_price=99.0, filled_quantity=10,
                             expected_revision=db.get_order_by_id(ord_a.id).review_revision(),
                             idempotency_key="remark-85")
    pos = db.get_manual_position("SMH")
    assert pos is not None and pos.shares == 10
    assert abs(db.get_monthly_traded_volume_usd() - 990.0) < 0.02
    o_fixed = db.get_order_by_id(ord_a.id)
    assert o_fixed.status == "filled" and o_fixed.filled_quantity == 10
    assert o_fixed.manually_filled is True and o_fixed.manual_fill_reversed is False

    # Scenario B: Reversal on order bound to real broker_order_id -> later broker fill settles cleanly!
    db2, md2, live2, eng2 = make_live_engine(tmp_path / "p1_1_b")
    md2.set_override("SMH", 100.0)
    ord_b = OrderRecord(
        id="ord-p1-1b",
        broker_order_id="REAL-SYNC-99",
        broker_type="shioaji_live",
        bot_id=None,
        bot_name="手動現股交易",
        leg_type="spot",
        leg_index=0,
        symbol="SMH",
        action="BUY",
        order_type="LMT",
        tif="DAY",
        quantity=10,
        limit_price=100.0,
        notional_usd=1000.0,
        fee_usd=0.80,
        status="needs_review",
        submitted_et_date=eng2.get_market_session().et_date_str,
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db2.save_order(ord_b)
    eng2.resolve_review_order(ord_b.id, action="mark_filled", fill_price=90.0, filled_quantity=10)
    _reverse_current(eng2, ord_b.id)
    assert db2.get_order_by_id(ord_b.id).filled_quantity == 0

    # Real broker fill arrives later @ $98
    live2.order_updates["REAL-SYNC-99"] = BrokerOrderUpdate(
        account_identity=live2.order_account_identity(),
        broker_order_id="REAL-SYNC-99",
        symbol="SMH",
        action="BUY",
        status="filled",
        order_qty=10,
        filled_qty=10,
        avg_fill_price=98.0,
        limit_price=100.0,
        deals_qty=10,
        exact_cum_gross=Decimal("980.00"),
        trade_date_ymd=ord_b.submitted_et_date,
    )
    evs = eng2.sync_broker_orders()
    assert any(e.get("event") == "order_filled" for e in evs)
    assert db2.get_manual_position("SMH").shares == 10
    assert abs(db2.get_monthly_traded_volume_usd() - 980.0) < 0.02


# ---------------------------------------------------------------------------
# P1-2: Reversing manual fill on a partially broker-filled order reverses
# ONLY the manual delta and preserves broker-confirmed shares & fills!
# ---------------------------------------------------------------------------


def test_r5_p1_2_reverse_manual_fill_preserves_prior_broker_partial_fill(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    st = db.get_settings()
    st.velocity_guard_enabled = False
    db.save_settings(st)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=9600.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=True,
        )
    )
    o = db.list_open_orders()[0]
    full_qty = o.quantity
    assert full_qty >= 20

    # 1) Broker confirms partial fill of 10 shares @ $100
    live.order_updates[o.broker_order_id].status = "partial_filled"
    live.order_updates[o.broker_order_id].filled_qty = 10
    live.order_updates[o.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()

    bot_after_10 = db.get_bot(bot.id)
    assert bot_after_10.total_shares == 10
    cash_after_10 = db.get_pools().broker_cash_usd
    vol_after_10 = db.get_monthly_traded_volume_usd()
    assert abs(vol_after_10 - 1000.0) < 0.02

    # 2) Order rolls over to needs_review; operator manually marks remaining shares filled (cum=full_qty) @ $98
    o_cur = db.get_order_by_id(o.id)
    o_cur.status = "needs_review"
    db.save_order(o_cur)
    eng.resolve_review_order(o.id, action="mark_filled", fill_price=98.0, filled_quantity=full_qty)
    assert db.get_bot(bot.id).total_shares == full_qty

    # 3) Operator reverses mistaken manual fill -> ONLY the manual delta is reversed; 10 broker shares intact!
    res = _reverse_current(eng, o.id, note="剩餘14股其實未成交")
    assert res["ok"] is True
    bot_rev = db.get_bot(bot.id)
    assert bot_rev.total_shares == 10
    assert abs(bot_rev.avg_cost - bot_after_10.avg_cost) < 0.02
    assert abs(db.get_pools().broker_cash_usd - cash_after_10) < 0.02
    assert abs(db.get_monthly_traded_volume_usd() - vol_after_10) < 0.02

    o_rev = db.get_order_by_id(o.id)
    assert o_rev.filled_quantity == 10
    assert abs(o_rev.cum_filled_value_usd - 1000.0) < 0.02
    assert o_rev.status == "needs_review"


# ---------------------------------------------------------------------------
# P1-3: Reversing a manual SELL-ALL restores Cycle 1 + tp_tiers + status
# (both exact snapshot path AND fallback path after a later trade)!
# ---------------------------------------------------------------------------


def test_r5_p1_3_reverse_sell_all_restores_cycle_and_tp_tiers_and_fallback(tmp_path: Path):
    # Scenario A: Exact snapshot restore after full SELL-ALL rolled Cycle 1 -> Cycle 2
    db, md, live, eng = make_live_engine(tmp_path / "p1_3_exact")
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=9600.0,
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

    bot_pre = db.get_bot(bot.id)
    sh = bot_pre.total_shares
    assert bot_pre.cycle_count == 1 and sh >= 20
    cash_pre = db.get_pools().broker_cash_usd
    skim_pre = db.get_pools().skimmed_cash_pool_usd

    # Create unknown manual SELL-ALL sh shares @ $120
    md.set_override("SMH", 120.0)
    sell_ord = OrderRecord(
        id="ord-sell-all-1",
        broker_order_id="",
        broker_type="shioaji_live",
        bot_id=bot.id,
        bot_name=bot.name,
        leg_type="manual_bot",
        leg_index=0,
        cycle_count=1,
        symbol="SMH",
        action="SELL",
        order_type="LMT",
        tif="DAY",
        quantity=sh,
        limit_price=120.0,
        notional_usd=round(sh * 120.0, 2),
        fee_usd=2.31,
        status="unknown",
        submitted_et_date=eng.get_market_session().et_date_str,
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db.save_order(sell_ord)

    eng.resolve_review_order(sell_ord.id, action="mark_filled", fill_price=120.0, filled_quantity=sh)
    bot_c2 = db.get_bot(bot.id)
    assert bot_c2.cycle_count == 2 and bot_c2.total_shares == 0
    assert all(t.planned_shares == 0 for t in bot_c2.tp_tiers)

    # Reverse -> MUST restore Cycle 1, sh shares, non-zero tp_tiers, status="holding", and exact cash+skimmed!
    rev = _reverse_current(eng, sell_ord.id, note="未成交賣出誤補登")
    assert rev["ok"] is True
    bot_restored = db.get_bot(bot.id)
    assert bot_restored.cycle_count == 1
    assert bot_restored.total_shares == sh
    assert bot_restored.status == "holding"
    assert sum(t.planned_shares for t in bot_restored.tp_tiers) == sh
    assert bot_restored.tp_tiers[2].planned_shares > 0
    assert abs(db.get_pools().broker_cash_usd - cash_pre) < 0.02
    assert abs(db.get_pools().skimmed_cash_pool_usd - skim_pre) < 0.02
    assert abs(sum(c.realized_profit_usd for c in db.list_ledger())) < 0.02

    # Scenario B (R4 strict scope): If a later Cycle 2 trade occurred after mark_filled, reversal MUST be refused!
    eng.resolve_review_order(sell_ord.id, action="mark_filled", fill_price=120.0, filled_quantity=sh,
                             expected_revision=db.get_order_by_id(sell_ord.id).review_revision(),
                             idempotency_key="remark-281")
    assert db.get_bot(bot.id).cycle_count == 2
    pools_c2 = db.get_pools()
    settled_c2 = round(pools_c2.broker_cash_usd + pools_c2.skimmed_cash_pool_usd, 2)
    live.balance = BrokerAccountBalance(
        currency="USD",
        available_cash_usd=settled_c2,
        total_cash_usd=settled_c2,
    )
    md.set_override("SMH", 100.0)
    eng.place_manual_bot_order(bot.id, "BUY", quantity=6)
    o_c2 = db.list_open_orders()[0]
    live.order_updates[o_c2.broker_order_id].status = "filled"
    live.order_updates[o_c2.broker_order_id].filled_qty = 6
    live.order_updates[o_c2.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()
    assert db.get_bot(bot.id).total_shares == 6

    with pytest.raises(ValueError, match="後續異動|後續委託|禁止自動沖銷"):
        _reverse_current(eng, sell_ord.id, note="已開新倉後沖銷")
    assert db.get_bot(bot.id).total_shares == 6


# ---------------------------------------------------------------------------
# P2-1 & P2-2: Reverse T1 BUY clears anchor/trailing; reverse spot SELL
# restores exact original avg_cost and zeroes manual realized PnL!
# ---------------------------------------------------------------------------


def test_r5_p2_1_and_p2_2_reverse_t1_anchor_and_spot_sell_exact_pnl(tmp_path: Path):
    # P2-1: deep_dip anchor bot -> T1 manual fill -> reverse clears anchor, trailing_high, tp_tiers!
    db, md, live, eng = make_live_engine(tmp_path / "p2_1")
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
    orig_t2_trigger = bot.tranches[1].trigger_price

    t1_ord = OrderRecord(
        id="ord-t1-unk",
        broker_order_id="",
        broker_type="shioaji_live",
        bot_id=bot.id,
        bot_name=bot.name,
        leg_type="tranche",
        leg_index=1,
        cycle_count=1,
        symbol="SMH",
        action="BUY",
        order_type="LMT",
        tif="DAY",
        quantity=bot.tranches[0].planned_shares,
        limit_price=100.0,
        notional_usd=2500.0,
        fee_usd=2.0,
        status="unknown",
        submitted_et_date=eng.get_market_session().et_date_str,
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db.save_order(t1_ord)
    eng.resolve_review_order(t1_ord.id, action="mark_filled", fill_price=92.0, filled_quantity=t1_ord.quantity)
    bot_filled = db.get_bot(bot.id)
    assert bot_filled.t1_anchor_price == 92.0
    assert bot_filled.trailing_high_price == 92.0
    assert bot_filled.tranches[1].trigger_price != orig_t2_trigger

    _reverse_current(eng, t1_ord.id)
    bot_rev = db.get_bot(bot.id)
    assert bot_rev.total_shares == 0
    assert bot_rev.t1_anchor_price is None
    assert bot_rev.trailing_high_price == 0.0
    assert bot_rev.trailing_armed is False
    assert bot_rev.status == "monitoring"
    assert bot_rev.tranches[1].trigger_price == orig_t2_trigger
    assert all(t.planned_shares == 0 for t in bot_rev.tp_tiers)

    # P2-2: Manual spot SELL with $500 profit -> reverse restores original $100 avg_cost & $0 total realized PnL!
    db2, md2, live2, eng2 = make_live_engine(tmp_path / "p2_2")
    md2.set_override("SMH", 100.0)
    eng2.place_spot_order(SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=10, limit_price=100.0))
    o_b = db2.list_open_orders()[0]
    live2.order_updates[o_b.broker_order_id].status = "filled"
    live2.order_updates[o_b.broker_order_id].filled_qty = 10
    live2.order_updates[o_b.broker_order_id].avg_fill_price = 100.0
    eng2.sync_broker_orders()

    pos_before = db2.get_manual_position("SMH")
    assert pos_before.shares == 10 and abs(pos_before.avg_cost - 100.0) < 0.2
    cash_before_sell = db2.get_pools().broker_cash_usd

    md2.set_override("SMH", 150.0)
    spot_sell = OrderRecord(
        id="ord-spot-sell-unk",
        broker_order_id="",
        broker_type="shioaji_live",
        bot_id=None,
        bot_name="手動現股交易",
        leg_type="spot",
        leg_index=0,
        symbol="SMH",
        action="SELL",
        order_type="LMT",
        tif="DAY",
        quantity=10,
        limit_price=150.0,
        notional_usd=1500.0,
        fee_usd=1.21,
        status="unknown",
        submitted_et_date=eng2.get_market_session().et_date_str,
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db2.save_order(spot_sell)
    eng2.resolve_review_order(spot_sell.id, action="mark_filled", fill_price=150.0, filled_quantity=10)
    assert db2.get_manual_position("SMH") is None
    assert db2.get_total_manual_realized_pnl_usd() > 490.0

    _reverse_current(eng2, spot_sell.id, note="現股賣出誤補登")
    pos_restored = db2.get_manual_position("SMH")
    assert pos_restored is not None and pos_restored.shares == 10
    assert abs(pos_restored.avg_cost - pos_before.avg_cost) < 0.02
    assert abs(pos_restored.total_cost_basis - pos_before.total_cost_basis) < 0.02
    assert abs(db2.get_total_manual_realized_pnl_usd()) < 0.02
    assert abs(db2.get_pools().broker_cash_usd - cash_before_sell) < 0.02


# ---------------------------------------------------------------------------
# P1-4: Broker offline sends ZERO alerts on empty compensation queue,
# sends ONCE on disconnect (no double push via _notified), suppresses within
# 600s, and sends ONCE on recovery!
# ---------------------------------------------------------------------------


def test_r5_p1_4_broker_offline_no_empty_queue_spam_single_alert_and_recovery(tmp_path: Path, monkeypatch: pytest.MonkeyPatch):
    import backend.main as main_mod

    pushed: list[dict] = []
    db, md, live, eng = make_live_engine(tmp_path)
    monkeypatch.setattr(eng, "_in_broker_maintenance_window", lambda: False)
    eng.on_notify_events = lambda evs: pushed.extend(evs)

    # Broker goes offline
    healthy_flag = {"ok": False}
    live.is_healthy = lambda: healthy_flag["ok"]  # type: ignore[method-assign]
    live.ensure_connected = lambda: healthy_flag["ok"]  # type: ignore[method-assign]
    assert live.is_healthy() is False

    # 1) Empty compensation queue MUST return [] and send ZERO alerts!
    for _ in range(5):
        evs_empty = eng.process_compensation_queue(True)
        assert evs_empty == []
    assert len(pushed) == 0

    # 2) Queue one compensation item -> tick 1 sends ONE alert (marked _notified=True); ticks 2..5 suppressed!
    comp = QueuedCompensationOrder(
        id="comp-p1-4",
        source="spot",
        leg_type="spot",
        reason="測試離線補償單",
        symbol="SMH",
        action="BUY",
        quantity=5,
        original_trigger_price=100.0,
        max_chase_pct=3.0,
        status="queued",
        created_at=utc_now_iso(),
    )
    db.save_compensation_order(comp)

    evs1 = eng.process_compensation_queue(True)
    assert len(evs1) == 1 and evs1[0]["event"] == "broker_unhealthy_alert"
    assert evs1[0].get("_notified") is True
    assert len(pushed) == 1 and pushed[0]["event"] == "broker_unhealthy_alert"

    # Verify main.enqueue_telegram_events skips already-notified events (ZERO double push!)
    queued_tg: list[str] = []
    orig_enq = main_mod.enqueue_telegram_html
    orig_db = main_mod.db
    try:
        main_mod.db = db
        main_mod.enqueue_telegram_html = lambda _s, html: queued_tg.append(html)
        main_mod.enqueue_telegram_events(evs1)
        assert queued_tg == []
    finally:
        main_mod.enqueue_telegram_html = orig_enq
        main_mod.db = orig_db

    # Ticks 2..5 within 600s cooldown -> suppressed (returns [], ZERO additional notifications or WS spam!)
    for _ in range(4):
        evs_next = eng.process_compensation_queue(True)
        assert evs_next == []
    sup_ev = eng._check_broker_healthy_for_order()
    assert sup_ev is not None and sup_ev["event"] == "broker_unhealthy_suppressed"
    assert len(pushed) == 1

    # 3) Broker recovers -> ensure_broker_connected_safe emits ONE broker_recovered_alert!
    healthy_flag["ok"] = True
    assert eng.ensure_broker_connected_safe() is True
    assert len(pushed) == 2 and pushed[1]["event"] == "broker_recovered_alert"

    # Subsequent syncs while healthy emit ZERO extra recovery alerts
    eng.sync_broker_orders()
    assert len(pushed) == 2


# ---------------------------------------------------------------------------
# P2-3 & P2-4: Paper off-hours effective_et_date survives restart AND
# Paper ATC waits for closing auction on effective_et_date (never fills early)!
# ---------------------------------------------------------------------------


def test_r5_p2_3_and_p2_4_paper_effective_date_across_restart_and_atc_timing(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    s = db.get_settings()
    s.enforce_rth_in_paper = False
    db.save_settings(s)
    md.set_override("SMH", 100.0)

    # Monday 2026-12-07 21:30 ET (overnight_23h -> targets Tuesday 2026-12-08!)
    mon_night = get_us_market_session(datetime(2026, 12, 8, 2, 30, tzinfo=timezone.utc))
    assert mon_night.et_date_str == "2026-12-07" and mon_night.session == "overnight_23h"
    tue_2am = get_us_market_session(datetime(2026, 12, 8, 7, 0, tzinfo=timezone.utc))
    assert tue_2am.et_date_str == "2026-12-08" and tue_2am.session == "overnight_23h"
    tue_rth = get_us_market_session(datetime(2026, 12, 8, 16, 0, tzinfo=timezone.utc))
    assert tue_rth.et_date_str == "2026-12-08" and tue_rth.session == "rth"
    tue_close = get_us_market_session(datetime(2026, 12, 8, 21, 5, tzinfo=timezone.utc))
    assert tue_close.et_date_str == "2026-12-08" and tue_close.session == "after_hours"
    wed_rth = get_us_market_session(datetime(2026, 12, 9, 15, 0, tzinfo=timezone.utc))
    assert wed_rth.et_date_str == "2026-12-09"

    cur_sess = {"s": mon_night}
    eng.get_market_session = lambda: cur_sess["s"]  # type: ignore[method-assign]
    assert isinstance(eng.broker, PaperBroker)
    eng.broker._current_et_session = lambda: cur_sess["s"]  # type: ignore[method-assign]

    # P2-3: Place resting non-marketable DAY BUY @ $90 on Monday night -> effective_et_date MUST be 2026-12-08!
    eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", tif="DAY", quantity=5, limit_price=90.0)
    )
    day_ord = db.list_open_orders()[0]
    assert day_ord.submitted_et_date == "2026-12-07"
    assert day_ord.effective_et_date == "2026-12-08"

    # Simulate process restart (wipe in-memory Paper resting maps) and advance past ET midnight to Tue 02:00 ET!
    eng.broker._resting_orders.clear()
    eng.broker._resting_order_dates.clear()
    cur_sess["s"] = tue_2am
    eng.sync_broker_orders()
    assert db.get_order_by_id(day_ord.id).status == "submitted"  # MUST NOT expire before Tuesday's RTH!

    # P2-4: Place marketable ATC BUY @ $105 during Monday night / Tuesday 02:00 ET -> MUST NOT fill synchronously!
    cur_sess["s"] = mon_night
    res_atc = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", tif="ATC", quantity=5, limit_price=105.0)
    )
    assert res_atc["submitted"] is True
    atc_ord = [o for o in db.list_open_orders() if o.tif == "ATC"][0]
    assert atc_ord.status == "submitted" and atc_ord.effective_et_date == "2026-12-08"

    # Check Tue 02:00 ET (same date overnight_23h BEFORE open!) -> MUST STILL stay submitted!
    cur_sess["s"] = tue_2am
    eng.sync_broker_orders()
    assert db.get_order_by_id(atc_ord.id).status == "submitted"

    # Check Tue 11:00 ET (mid-RTH) -> MUST STILL stay submitted!
    cur_sess["s"] = tue_rth
    eng.sync_broker_orders()
    assert db.get_order_by_id(atc_ord.id).status == "submitted"

    # Check Tue 16:05 ET (after_hours closing auction on effective_et_date) -> FILLS cleanly!
    cur_sess["s"] = tue_close
    eng.sync_broker_orders()
    assert db.get_order_by_id(atc_ord.id).status == "filled"
    assert db.get_manual_position("SMH").shares == 5

    # Advance to Wed 2026-12-09 -> Monday night's DAY order (effective Tue) NOW expires!
    cur_sess["s"] = wed_rth
    eng.sync_broker_orders()
    assert db.get_order_by_id(day_ord.id).status == "cancelled"


# ---------------------------------------------------------------------------
# P2-7: Kill switch & fresh Tier 3 stop-loss trigger reset stale reprice_anchor!
# ---------------------------------------------------------------------------


def test_r5_p2_7_kill_switch_and_fresh_tier3_trigger_reset_reprice_anchor(tmp_path: Path):
    db, md, live, eng, bot = _setup_armed_tier3(tmp_path)
    # Trigger Tier 3 at $135 -> sets reprice_anchor_price (~$134.32 after 0.5% slippage)
    md.set_override("GRID", 135.0)
    evs1 = eng.evaluate_all_bots()
    assert any(e.get("event") == "order_submitted" for e in evs1)
    anchor1 = db.get_bot(bot.id).tp_tiers[2].reprice_anchor_price
    assert anchor1 is not None and anchor1 > 130.0

    # Engage Kill Switch -> cancels open orders AND clears Tier 3 reprice_anchor_price!
    eng.emergency_cancel_all_open_orders("急停測試")
    bot_ks = db.get_bot(bot.id)
    assert bot_ks.tp_tiers[2].reprice_anchor_price is None
    assert bot_ks.tp_tiers[2].reprice_attempts == 0

    # Wave 2 (A2): the kill-switch sweep cancels the exit ORDER, not the protective exit INTENT. Price drops >8%
    # below the old order to $120 -> the single `exiting` state re-places at the latest trade -0.5% (no 8% stop).
    assert bot_ks.tp_tiers[2].status == "exiting"
    md.set_override("GRID", 120.0)
    evs2 = eng.evaluate_all_bots()
    assert any(e.get("event") == "order_submitted" for e in evs2)
    bot_fresh = db.get_bot(bot.id)
    assert bot_fresh.tp_tiers[2].status == "exiting"
    new_exit = [o for o in db.list_open_orders() if o.action == "SELL"]
    assert len(new_exit) == 1 and new_exit[0].limit_price == round(120.0 * 0.995, 2)


# ---------------------------------------------------------------------------
# P2-5, P2-6, P2-8: WebSocket Host/Origin allowlist, rejected/unknown bot order HTTP 400,
# persistent device session (survives restart + idle + global flood, revokes
# on PIN change), 1h global lockout, and CF-Connecting-IP opt-in gating!
# ---------------------------------------------------------------------------


def test_r5_p2_5_p2_6_p2_8_ws_origin_bot_order_http_and_persistent_session(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
):
    import backend.main as main_mod

    orig_db, orig_md, orig_eng = main_mod.db, main_mod.market_data, main_mod.engine
    main_mod._pin_failures.clear()
    main_mod._global_pin_failures.clear()
    main_mod._global_pin_failures_1h.clear()
    main_mod._pin_verify_cache.clear()
    try:
        db, md, live, eng = make_live_engine(tmp_path / "sec5")
        main_mod.db, main_mod.market_data, main_mod.engine = db, md, eng
        # Use 127.0.0.1 client peer so loopback CF-Connecting-IP / X-Real-IP gating is exercised end-to-end!
        client = TestClient(main_mod.app, client=("127.0.0.1", 50000))

        # P2-5: Even with PIN DISABLED, /ws rejects untrusted Host, Origin, and cross-site!
        with pytest.raises(Exception):
            with client.websocket_connect("/ws", headers={"Host": "evil.example:8000"}):
                pass
        with pytest.raises(Exception):
            with client.websocket_connect("/ws", headers={"Origin": "https://evil.example"}):
                pass
        with pytest.raises(Exception):
            with client.websocket_connect("/ws", headers={"Sec-Fetch-Site": "cross-site"}):
                pass
        with client.websocket_connect("/ws") as ws:
            ws.send_text("ping")
            assert ws.receive_json() == {"type": "pong"}

        # P2-6: POST /api/bots/{id}/manual-order returns HTTP 400 on order_rejected & order_unknown (NOT 200!)
        md.set_override("SMH", 100.0)
        bot = eng.create_bot(
            CreateBotRequest(
                symbol="SMH",
                strategy_type="wide_grid",
                anchor_mode="deep_dip",
                budget_usd=10000.0,
                tranche_weights=[25, 31, 44],
                buy_drops_pct=[0, 10, 20],
                immediate_first_tranche=False,
            )
        )
        orig_place = live.place_order
        live.place_order = lambda _req: BrokerOrderResult(
            broker_order_id="", status="rejected", fill_price=None, notional_usd=0.0, fee_usd=0.0, message="餘額不足拒單"
        )  # type: ignore[method-assign]
        r_rej = client.post(
            f"/api/bots/{bot.id}/manual-order",
            json={"action": "BUY", "quantity": 10},
            headers={"X-Idempotency-Key": "r5-p2-6-rejected"},
        )
        assert r_rej.status_code == 400 and "餘額不足" in r_rej.json()["detail"]
        assert r_rej.headers.get("X-Order-Outcome") is None  # definite rejection: safe to retry

        # Unknown broker submission -> also HTTP 400 (NOT 200!) and flagged so the client never blindly retries
        live.place_order = lambda _req: BrokerOrderResult(
            broker_order_id="", status="unknown", fill_price=None, notional_usd=0.0, fee_usd=0.0, message="送單逾時不明"
        )  # type: ignore[method-assign]
        r_unk = client.post(
            f"/api/bots/{bot.id}/manual-order",
            json={"action": "BUY", "quantity": 10},
            headers={"X-Idempotency-Key": "r5-p2-6-unknown"},
        )
        assert r_unk.status_code == 400 and r_unk.headers.get("X-Order-Outcome") == "unknown"
        assert db.get_bot(bot.id).tranches[0].status == "unknown"  # leg locked until reconciled
        # The removed approval endpoints are gone for good and can never send an order
        assert client.post("/api/signals/any/approve").status_code == 410
        live.place_order = orig_place  # type: ignore[method-assign]

        # P2-8 (a): Enable 8+ char PIN -> stores access_pin_len in config DB & issues persistent session_token!
        r_pin = client.put("/api/settings", json={"access_pin": "StrongPin88"})
        assert r_pin.status_code == 200
        owner_tok = r_pin.json().get("session_token")
        assert owner_tok and len(owner_tok.split(".")) == 3
        assert int(db.get_config_kv("access_pin_len") or 0) == len("StrongPin88")

        # Simulate server restart + >30m idle (wipe RAM cache AND rotate in-memory cache key!)
        main_mod._pin_verify_cache.clear()
        main_mod._PIN_CACHE_KEY = b"R" * 32

        # P2-8 (b): Without GRIDTRADER_TRUST_CF_HEADER=1, forged CF-Connecting-IP headers are IGNORED!
        monkeypatch.delenv("GRIDTRADER_TRUST_CF_HEADER", raising=False)
        for i in range(8):
            r_spoof = client.post(
                "/api/auth/verify",
                json={"pin": f"wrongpin{i}"},
                headers={"CF-Connecting-IP": f"198.51.100.{i + 1}"},
            )
            assert r_spoof.status_code == 401
        # 9th attempt with a brand-new forged CF-Connecting-IP MUST hit per-IP 429 (NOT bypass!)
        r_spoof9 = client.post(
            "/api/auth/verify",
            json={"pin": "wrongpin99"},
            headers={"CF-Connecting-IP": "198.51.100.99"},
        )
        assert r_spoof9.status_code == 429

        # P2-8 (c): With GRIDTRADER_TRUST_CF_HEADER=1, distributed attacker flood hits global 30/5m & 60/1h lockouts,
        # YET owner with persistent X-Session-Token STILL accesses /api/dashboard & /api/kill-switch (200 OK)!
        monkeypatch.setenv("GRIDTRADER_TRUST_CF_HEADER", "1")
        main_mod._pin_failures.clear()
        main_mod._global_pin_failures.clear()
        main_mod._global_pin_failures_1h.clear()
        for i in range(30):
            r_atk = client.post(
                "/api/auth/verify",
                json={"pin": f"botnet{i:04d}"},
                headers={"CF-Connecting-IP": f"203.0.113.{(i % 20) + 1}"},
            )
            assert r_atk.status_code == 401
        # Unauthenticated guess now hits 429 global lockout
        assert (
            client.post(
                "/api/auth/verify",
                json={"pin": "StrongPin88"},
                headers={"CF-Connecting-IP": "203.0.113.200"},
            ).status_code
            == 429
        )
        # Owner with persistent X-Session-Token (even after restart/cache wipe & global flood) gets 200 OK!
        assert client.get("/api/dashboard", headers={"X-Session-Token": owner_tok}).status_code == 200
        assert (
            client.post("/api/kill-switch", json={"enabled": False}, headers={"X-Session-Token": owner_tok}).status_code
            == 200
        )

        # Verify 1-hour global lockout (60/1h) holds even after 5-minute window clears!
        main_mod._global_pin_failures.clear()
        for i in range(30):
            assert (
                client.post(
                    "/api/auth/verify",
                    json={"pin": f"wave2_{i:04d}"},
                    headers={"CF-Connecting-IP": f"192.0.2.{(i % 20) + 1}"},
                ).status_code
                == 401
            )
        main_mod._global_pin_failures.clear()  # Simulate 5m window passing while 1h window still has 60!
        assert (
            client.post(
                "/api/auth/verify",
                json={"pin": "after5min"},
                headers={"CF-Connecting-IP": "192.0.2.250"},
            ).status_code
            == 429
        )

        # P2-8 (d): Changing PIN IMMEDIATELY revokes old session token & issues a new valid one!
        r_chg = client.put(
            "/api/settings",
            json={"access_pin": "NewStrongPin99"},
            headers={"X-Session-Token": owner_tok},
        )
        assert r_chg.status_code == 200
        new_tok = r_chg.json().get("session_token")
        assert new_tok and new_tok != owner_tok
        # Even while 1h global lockout is active, revoked old token is rejected and new token works!
        assert client.get("/api/dashboard", headers={"X-Session-Token": owner_tok}).status_code in (401, 429)
        assert client.get("/api/dashboard", headers={"X-Session-Token": new_tok}).status_code == 200
        # After lockout window clears, revoked old token cleanly returns 401!
        main_mod._pin_failures.clear()
        main_mod._global_pin_failures.clear()
        main_mod._global_pin_failures_1h.clear()
        assert client.get("/api/dashboard", headers={"X-Session-Token": owner_tok}).status_code == 401
        assert client.get("/api/dashboard", headers={"X-Session-Token": new_tok}).status_code == 200

        # Verify start-public-tunnel.bat contains access_pin_len >= 8, GRIDTRADER_TRUST_CF_HEADER=1, AND tunnel-status check!
        bat_txt = (Path(__file__).resolve().parents[2] / "start-public-tunnel.bat").read_text(encoding="utf-8")
        assert "access_pin_len" in bat_txt and ">= 8" in bat_txt
        assert "GRIDTRADER_TRUST_CF_HEADER=1" in bat_txt
        assert "/api/internal/tunnel-status" in bat_txt

        # R4 P2-4: Pre-existing saved-PIN device upgrades to persistent session via POST /api/auth/session,
        # and active session renews cleanly via POST /api/auth/session!
        r_upgrade = client.post("/api/auth/session", headers={"X-Access-Pin": "NewStrongPin99"})
        assert r_upgrade.status_code == 200
        up_tok = r_upgrade.json().get("session_token")
        assert up_tok and r_upgrade.json().get("expires_at", 0) > 0
        r_renew = client.post("/api/auth/session", headers={"X-Session-Token": up_tok})
        assert r_renew.status_code == 200 and r_renew.json().get("session_token")

        # R4 P2-5: Loopback-only /api/internal/tunnel-status reflects GRIDTRADER_TRUST_CF_HEADER and blocks proxy headers!
        monkeypatch.delenv("GRIDTRADER_TRUST_CF_HEADER", raising=False)
        r_ts_off = client.get("/api/internal/tunnel-status")
        assert r_ts_off.status_code == 200 and r_ts_off.json()["trust_cf_header"] is False
        monkeypatch.setenv("GRIDTRADER_TRUST_CF_HEADER", "1")
        r_ts_on = client.get("/api/internal/tunnel-status")
        assert r_ts_on.status_code == 200 and r_ts_on.json()["trust_cf_header"] is True
        # Any request arriving through Cloudflare / Nginx proxy MUST be rejected with 403!
        assert client.get("/api/internal/tunnel-status", headers={"CF-Connecting-IP": "1.2.3.4"}).status_code == 403
        assert client.get("/api/internal/tunnel-status", headers={"X-Real-IP": "1.2.3.4"}).status_code == 403
        assert client.get("/api/internal/tunnel-status", headers={"X-Forwarded-For": "1.2.3.4"}).status_code == 403
    finally:
        main_mod.db, main_mod.market_data, main_mod.engine = orig_db, orig_md, orig_eng
        main_mod._pin_failures.clear()
        main_mod._global_pin_failures.clear()
        main_mod._global_pin_failures_1h.clear()
        main_mod._pin_verify_cache.clear()


# ---------------------------------------------------------------------------
# Round 4 Opus 5.5 Live-Reproduced Scenarios (P1-1, P1-2, P1-3, P2-1, P2-2, P2-3)
# ---------------------------------------------------------------------------


def test_r5_opus_r4_p1_1_partial_manual_then_broker_fill_blocks_reversal(tmp_path: Path):
    """R4 P1-1: Manual partial fill (10/23) + subsequent broker fill (23/23) -> reversal MUST be refused (no 38-share double-book!)."""
    db, md, live, eng = make_live_engine(tmp_path)
    st = db.get_settings()
    st.velocity_guard_enabled = False
    db.save_settings(st)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=9600.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=True,
        )
    )
    o = db.list_open_orders()[0]
    full_qty = o.quantity
    assert full_qty >= 20

    # Order goes needs_review; operator manually enters partial 10 shares
    o.status = "needs_review"
    db.save_order(o)
    eng.resolve_review_order(o.id, action="mark_filled", fill_price=100.0, filled_quantity=10)
    assert db.get_bot(bot.id).total_shares == 10

    # Later broker reports full fill (cum=full_qty) -> system books remaining (full_qty - 10) shares
    live.order_updates[o.broker_order_id].status = "filled"
    live.order_updates[o.broker_order_id].filled_qty = full_qty
    live.order_updates[o.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()
    assert db.get_bot(bot.id).total_shares == full_qty

    # Reversal MUST be refused because broker already reported subsequent fills on this order!
    with pytest.raises(ValueError, match="後續成交|禁止自動沖銷"):
        _reverse_current(eng, o.id)
    assert db.get_bot(bot.id).total_shares == full_qty
    assert db.get_order_by_id(o.id).filled_quantity == full_qty


def test_r5_opus_r4_p1_2_and_p2_1_reversal_preserves_user_config_and_resumed_state(tmp_path: Path):
    """R4 P1-2 & P2-1: Reversal NEVER reverts execution_mode/name/skim_ratio_pct edits AND NEVER re-pauses a resumed bot!"""
    from backend.models import UpdateBotRequest

    db, md, live, eng = make_live_engine(tmp_path)
    st = db.get_settings()
    st.velocity_guard_enabled = False
    db.save_settings(st)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=9600.0,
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

    # Pause bot BEFORE manual fill (P2-1!)
    eng.toggle_bot_pause(bot.id)
    assert db.get_bot(bot.id).is_paused is True and db.get_bot(bot.id).status == "paused"

    # Manual fill on unknown SELL
    sell_ord = OrderRecord(
        id="ord-r4-p1-2",
        broker_order_id="",
        broker_type="shioaji_live",
        bot_id=bot.id,
        bot_name=bot.name,
        leg_type="manual_bot",
        leg_index=0,
        cycle_count=1,
        symbol="SMH",
        action="SELL",
        order_type="LMT",
        tif="DAY",
        quantity=5,
        limit_price=110.0,
        notional_usd=550.0,
        fee_usd=0.45,
        status="unknown",
        submitted_et_date=eng.get_market_session().et_date_str,
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db.save_order(sell_ord)
    eng.resolve_review_order(sell_ord.id, action="mark_filled", fill_price=110.0, filled_quantity=5)

    # AFTER mark_filled: user switches to sell-only, skim_ratio -> 20%, renames, AND resumes bot!
    eng.update_bot(
        bot.id,
        UpdateBotRequest(name="只賣不買", buy_paused=True, skim_ratio_pct=20.0),
    )
    eng.toggle_bot_pause(bot.id)
    b_mid = db.get_bot(bot.id)
    assert b_mid.is_paused is False and b_mid.buy_paused is True

    # Reverse -> position restores to full shares, while user config & resumed active state MUST stay intact!
    _reverse_current(eng, sell_ord.id)
    b_end = db.get_bot(bot.id)
    assert b_end.total_shares == o_buy.quantity
    assert b_end.buy_paused is True
    assert b_end.skim_ratio_pct == 20.0
    assert b_end.name == "只賣不買"
    assert b_end.is_paused is False
    assert b_end.status == "holding"


def test_r5_opus_r4_p1_3_and_p2_2_isolated_cash_delta_and_cancelled_b2_cleanup(tmp_path: Path):
    """R4 P1-3 & P2-2:
    1) Unrelated GRID bot fill syncing during SMH SELL-ALL cycle rollover MUST NOT corrupt SMH's reversal cash delta!
    2) SMH B2 staged order cancelled during SELL-ALL cycle rollover MUST be reset to waiting (NOT dead-locked staged)!
    """
    db, md, live, eng = make_live_engine(tmp_path)
    st = db.get_settings()
    st.velocity_guard_enabled = False
    db.save_settings(st)
    md.set_override("SMH", 100.0)
    md.set_override("GRID", 100.0)
    cash_start = db.get_pools().broker_cash_usd

    # Create SMH bot (T1 fills immediately)
    smh_bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=9600.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=True,
        )
    )
    smh_t1 = db.list_open_orders()[0]
    live.order_updates[smh_t1.broker_order_id].status = "filled"
    live.order_updates[smh_t1.broker_order_id].filled_qty = smh_t1.quantity
    live.order_updates[smh_t1.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()
    smh_sh = db.get_bot(smh_bot.id).total_shares

    # Stage SMH B2 by moving SMH close to $90 (e.g. $90.5, within 0.8% proximity_stage_pct)
    md.set_override("SMH", 90.5)
    eng.evaluate_all_bots()
    smh_with_b2 = db.get_bot(smh_bot.id)
    assert smh_with_b2.tranches[1].status == "staged"
    b2_order_id = smh_with_b2.tranches[1].staged_order_id
    assert b2_order_id is not None

    # Create unrelated GRID bot (T1 submits, broker fills it right before SMH manual sell — NOT yet synced!)
    grid_bot = eng.create_bot(
        CreateBotRequest(
            symbol="GRID",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=9600.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=True,
        )
    )
    grid_t1 = [o for o in db.list_open_orders() if o.bot_id == grid_bot.id][0]
    live.order_updates[grid_t1.broker_order_id].status = "filled"
    live.order_updates[grid_t1.broker_order_id].filled_qty = grid_t1.quantity
    live.order_updates[grid_t1.broker_order_id].avg_fill_price = 100.0

    # SMH unknown SELL-ALL -> mark_filled rolls SMH to Cycle 2, cancels SMH B2, AND triggers broker sync settling GRID!
    md.set_override("SMH", 110.0)
    smh_sell = OrderRecord(
        id="ord-smh-sell-all-r4",
        broker_order_id="",
        broker_type="shioaji_live",
        bot_id=smh_bot.id,
        bot_name=smh_bot.name,
        leg_type="manual_bot",
        leg_index=0,
        cycle_count=1,
        symbol="SMH",
        action="SELL",
        order_type="LMT",
        tif="DAY",
        quantity=smh_sh,
        limit_price=110.0,
        notional_usd=round(smh_sh * 110.0, 2),
        fee_usd=2.0,
        status="unknown",
        submitted_et_date=eng.get_market_session().et_date_str,
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db.save_order(smh_sell)
    eng.resolve_review_order(smh_sell.id, action="mark_filled", fill_price=110.0, filled_quantity=smh_sh)

    # Confirm B2 was cancelled by cycle rollover AND GRID's buy was settled!
    b2_ord = db.get_order_by_id(b2_order_id) or db.get_order_by_broker_id(b2_order_id)
    assert b2_ord is not None and b2_ord.status == "cancelled"
    assert db.get_bot(grid_bot.id).total_shares == grid_t1.quantity

    # Now reverse SMH SELL-ALL!
    _reverse_current(eng, smh_sell.id)

    # P1-3 check: Net broker cash MUST reflect BOTH SMH T1 buy AND GRID T1 buy deducted (NOT 0!)
    expected_spent = (smh_sh * 100.0 + db.get_bot(smh_bot.id).fees_paid_usd) + (
        grid_t1.quantity * 100.0 + db.get_bot(grid_bot.id).fees_paid_usd
    )
    actual_spent = cash_start - db.get_pools().broker_cash_usd
    assert abs(actual_spent - expected_spent) < 0.05

    # P2-2 check: SMH B2 MUST be reset to waiting (staged_order_id=None), NOT dead-locked staged!
    smh_after = db.get_bot(smh_bot.id)
    assert smh_after.cycle_count == 1 and smh_after.total_shares == smh_sh
    assert smh_after.tranches[1].status == "waiting"
    assert smh_after.tranches[1].staged_order_id is None

    # Drop SMH to $82 (< $90 B2 trigger) -> B2 MUST fire a fresh buy order!
    md.set_override("SMH", 82.0)
    evs_b2 = eng.evaluate_all_bots()
    assert any(e.get("event") == "order_submitted" and (e.get("order") or {}).get("symbol") == "SMH" for e in evs_b2)


def test_r5_opus_r4_p2_3_offline_open_order_notifies_once_without_signals_and_no_double_push(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
):
    """R4 P2-3: Live broker offline with an open order and ZERO pending signals notifies ONCE via real
    `enqueue_telegram_events`, never drops the first alert, never double-pushes, and notifies ONCE on recovery!
    """
    import backend.main as main_mod

    db, md, live, eng = make_live_engine(tmp_path)
    monkeypatch.setattr(eng, "_in_broker_maintenance_window", lambda: False)
    st = db.get_settings()
    st.velocity_guard_enabled = False
    db.save_settings(st)
    md.set_override("SMH", 100.0)
    eng.place_spot_order(SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=5, limit_price=95.0))
    assert len(db.list_open_orders()) == 1

    # Wire the REAL main.enqueue_telegram_events as on_notify_events and capture enqueue_telegram_html calls!
    sent_html: list[str] = []
    orig_enq = main_mod.enqueue_telegram_html
    orig_db = main_mod.db
    try:
        main_mod.db = db
        main_mod.enqueue_telegram_html = lambda _s, html: sent_html.append(html)
        eng.on_notify_events = main_mod.enqueue_telegram_events

        healthy_flag = {"ok": False}
        live.is_healthy = lambda: healthy_flag["ok"]  # type: ignore[method-assign]
        live.ensure_connected = lambda: healthy_flag["ok"]  # type: ignore[method-assign]

        # Run 5 monitor-style cycles while offline (ZERO new signals, ZERO queued compensations):
        for _ in range(5):
            eng.ensure_broker_connected_safe()
            evs = eng.sync_broker_orders()
            main_mod.enqueue_telegram_events(evs)

        # MUST have received EXACTLY 1 disconnect alert (neither 0 nor 2 nor 5)!
        assert len(sent_html) == 1 and "異常" in sent_html[0]

        # Broker recovers -> MUST receive EXACTLY 1 recovery alert (even if enqueue_telegram_events called again)!
        healthy_flag["ok"] = True
        assert eng.ensure_broker_connected_safe() is True
        evs_rec = eng.sync_broker_orders()
        main_mod.enqueue_telegram_events(evs_rec)
        assert len(sent_html) == 2 and "恢復" in sent_html[1]
    finally:
        main_mod.enqueue_telegram_html = orig_enq
        main_mod.db = orig_db


# ---------------------------------------------------------------------------
# Round 5 Opus 5.5 Final Convergence Scenarios (P1-1, P1-2, P2-1)
# ---------------------------------------------------------------------------


def test_r5_opus_r5_p1_1_needs_review_b2_stays_locked_after_sibling_reversal(tmp_path: Path):
    """R5 P1-1: If B2 is locked on a `needs_review` order, reversing a sibling SELL order MUST NOT unlock B2!"""
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=9600.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=True,
        )
    )
    o_t1 = db.list_open_orders()[0]
    live.order_updates[o_t1.broker_order_id].status = "filled"
    live.order_updates[o_t1.broker_order_id].filled_qty = o_t1.quantity
    live.order_updates[o_t1.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()

    # Trigger B2 at $89 -> then simulate ET day rollover turning B2 into `needs_review` (tranche locked `unknown`)!
    md.set_override("SMH", 89.0)
    eng.evaluate_all_bots()
    o_b2 = db.list_open_orders()[0]
    o_b2.submitted_et_date = "2020-01-01"
    db.save_order(o_b2)
    live.order_updates.pop(o_b2.broker_order_id, None)
    live.list_all_trades = lambda: []  # type: ignore[method-assign]
    eng.sync_broker_orders()

    assert db.get_order_by_id(o_b2.id).status == "needs_review"
    b_mid = db.get_bot(bot.id)
    assert b_mid.tranches[1].status == "unknown"
    b2_sid = b_mid.tranches[1].staged_order_id
    assert b2_sid is not None

    # Now manually fill & reverse a sibling partial SELL on the same bot
    sell_ord = OrderRecord(
        id="ord-sib-sell-r5",
        broker_order_id="",
        broker_type="shioaji_live",
        bot_id=bot.id,
        bot_name=bot.name,
        leg_type="manual_bot",
        leg_index=0,
        cycle_count=1,
        symbol="SMH",
        action="SELL",
        order_type="LMT",
        tif="DAY",
        quantity=5,
        limit_price=110.0,
        notional_usd=550.0,
        fee_usd=0.45,
        status="unknown",
        submitted_et_date=eng.get_market_session().et_date_str,
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db.save_order(sell_ord)
    eng.resolve_review_order(sell_ord.id, action="mark_filled", fill_price=110.0, filled_quantity=5)
    _reverse_current(eng, sell_ord.id)

    # B2 MUST stay locked (`unknown` + same `staged_order_id`), and dipping to $82 MUST NOT double-buy B2!
    b_after = db.get_bot(bot.id)
    assert b_after.tranches[1].status == "unknown"
    assert b_after.tranches[1].staged_order_id == b2_sid
    md.set_override("SMH", 82.0)
    evs_eval = eng.evaluate_all_bots()
    assert not any(
        e.get("event") == "order_submitted" and (e.get("order") or {}).get("leg_index") == 2
        for e in evs_eval
    )


def test_r5_opus_r5_p1_2_full_field_bot_roundtrip_and_anchor_edit_refusal(tmp_path: Path):
    """R5 P1-2: Generic full-field BotConfig comparison across BUY, partial SELL, and full SELL-ALL
    cycle rollover (verifying `anchor_mode`, `reference_high`, `buy_drops_pct` all restore identically),
    plus refusing reversal if user edited `anchor_mode` or `reference_high` after `mark_filled`!
    """
    from backend.models import UpdateBotRequest

    def _strip_ts(d: dict) -> dict:
        out = dict(d)
        out.pop("updated_at", None)
        return out

    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=9600.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=False,
        )
    )

    # 1) Full-field roundtrip on T1 BUY
    b_pre_buy = db.get_bot(bot.id)
    b_pre_buy.tranches[0].status = "unknown"
    b_pre_buy.tranches[0].staged_order_id = "ord-r5-t1"
    db.save_bot(b_pre_buy)
    snap_pre_buy = _strip_ts(db.get_bot(bot.id).model_dump())

    o_t1 = OrderRecord(
        id="ord-r5-t1",
        broker_order_id="",
        broker_type="shioaji_live",
        bot_id=bot.id,
        bot_name=bot.name,
        leg_type="tranche",
        leg_index=1,
        cycle_count=1,
        symbol="SMH",
        action="BUY",
        order_type="LMT",
        tif="DAY",
        quantity=b_pre_buy.tranches[0].planned_shares,
        limit_price=100.0,
        notional_usd=2400.0,
        fee_usd=1.92,
        status="unknown",
        submitted_et_date=eng.get_market_session().et_date_str,
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db.save_order(o_t1)
    eng.resolve_review_order(o_t1.id, action="mark_filled", fill_price=100.0, filled_quantity=o_t1.quantity)
    _reverse_current(eng, o_t1.id)
    assert _strip_ts(db.get_bot(bot.id).model_dump()) == snap_pre_buy

    # Re-enter T1 cleanly so bot now holds Cycle 1 shares
    eng.resolve_review_order(o_t1.id, action="mark_filled", fill_price=100.0, filled_quantity=o_t1.quantity,
                             expected_revision=db.get_order_by_id(o_t1.id).review_revision(),
                             idempotency_key="remark-1240")
    b_holding = db.get_bot(bot.id)
    sh = b_holding.total_shares
    orig_ref_high = b_holding.reference_high
    assert b_holding.anchor_mode == "deep_dip" and b_holding.buy_drops_pct == [0.0, 10.0, 20.0]

    # 2) Full-field roundtrip on partial SELL
    snap_pre_psell = _strip_ts(db.get_bot(bot.id).model_dump())
    o_psell = OrderRecord(
        id="ord-r5-psell",
        broker_order_id="",
        broker_type="shioaji_live",
        bot_id=bot.id,
        bot_name=bot.name,
        leg_type="manual_bot",
        leg_index=0,
        cycle_count=1,
        symbol="SMH",
        action="SELL",
        order_type="LMT",
        tif="DAY",
        quantity=5,
        limit_price=110.0,
        notional_usd=550.0,
        fee_usd=0.45,
        status="unknown",
        submitted_et_date=eng.get_market_session().et_date_str,
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db.save_order(o_psell)
    eng.resolve_review_order(o_psell.id, action="mark_filled", fill_price=110.0, filled_quantity=5)
    _reverse_current(eng, o_psell.id)
    assert _strip_ts(db.get_bot(bot.id).model_dump()) == snap_pre_psell
    eng.resolve_review_order(o_psell.id, action="mark_cancelled")

    # 3) Full-field roundtrip on full SELL-ALL cycle rollover (mutates anchor_mode, buy_drops_pct, reference_high!)
    snap_pre_roll = _strip_ts(db.get_bot(bot.id).model_dump())
    md.set_override("SMH", 120.0)
    o_sell_all = OrderRecord(
        id="ord-r5-sell-all",
        broker_order_id="",
        broker_type="shioaji_live",
        bot_id=bot.id,
        bot_name=bot.name,
        leg_type="manual_bot",
        leg_index=0,
        cycle_count=1,
        symbol="SMH",
        action="SELL",
        order_type="LMT",
        tif="DAY",
        quantity=sh,
        limit_price=120.0,
        notional_usd=round(sh * 120.0, 2),
        fee_usd=2.30,
        status="unknown",
        submitted_et_date=eng.get_market_session().et_date_str,
        created_at=utc_now_iso(),
        updated_at=utc_now_iso(),
    )
    db.save_order(o_sell_all)
    eng.resolve_review_order(o_sell_all.id, action="mark_filled", fill_price=120.0, filled_quantity=sh)
    b_rolled = db.get_bot(bot.id)
    # Wave 2 (B5): the new cycle keeps the user's own anchor_mode / drops (no silent swing_high rewrite)
    assert b_rolled.cycle_count == 2 and b_rolled.anchor_mode == "deep_dip" and b_rolled.buy_drops_pct == [0.0, 10.0, 20.0]

    _reverse_current(eng, o_sell_all.id)
    b_restored = db.get_bot(bot.id)
    assert _strip_ts(b_restored.model_dump()) == snap_pre_roll
    assert b_restored.anchor_mode == "deep_dip"
    assert b_restored.buy_drops_pct == [0.0, 10.0, 20.0]
    assert b_restored.reference_high == orig_ref_high

    # Resolving cancelled + nudging budget 1% MUST keep B2/B3 at $90/$80 (price $101 MUST NOT buy!)
    eng.resolve_review_order(o_sell_all.id, action="mark_cancelled")
    eng.update_bot(bot.id, UpdateBotRequest(budget_usd=9696.0))
    b_nudged = db.get_bot(bot.id)
    assert abs(b_nudged.tranches[1].trigger_price - 90.0) < 0.05
    assert abs(b_nudged.tranches[2].trigger_price - 80.0) < 0.05
    md.set_override("SMH", 101.0)
    assert not any(e.get("event") == "order_submitted" for e in eng.evaluate_all_bots())

    # 4) R6 P2-1: After SELL-ALL rollover, price rising slightly ($120 -> $120.50) + evaluate_all_bots()
    #    drifts Cycle 2 swing_high reference_high upward — reversal MUST STILL SUCCEED & restore exact Cycle 1!
    snap_pre_roll2 = _strip_ts(db.get_bot(bot.id).model_dump())
    o_sell2 = o_sell_all.model_copy(
        update={
            "id": "ord-r5-sell-roll-drift",
            "broker_order_id": "",
            "status": "unknown",
            "manually_filled": False,
            "manual_fill_reversed": False,
            "manual_fill_snapshot_json": None,
        }
    )
    db.save_order(o_sell2)
    eng.resolve_review_order(o_sell2.id, action="mark_filled", fill_price=120.0, filled_quantity=sh)
    assert db.get_bot(bot.id).cycle_count == 2
    md.set_override("SMH", 120.50)
    eng.evaluate_all_bots()
    # Wave 2 (B5): cycle 2 keeps the user's deep_dip (no swing_high drift); reversal must still restore cycle 1
    assert db.get_bot(bot.id).anchor_mode == "deep_dip"
    _reverse_current(eng, o_sell2.id)
    assert _strip_ts(db.get_bot(bot.id).model_dump()) == snap_pre_roll2
    eng.resolve_review_order(o_sell2.id, action="mark_cancelled")

    # 5) Editing anchor_mode after rollover OR reference_high without rollover MUST still refuse reversal!
    o_sell3 = o_sell_all.model_copy(
        update={
            "id": "ord-r5-sell-anchor-edit",
            "broker_order_id": "",
            "status": "unknown",
            "manually_filled": False,
            "manual_fill_reversed": False,
            "manual_fill_snapshot_json": None,
        }
    )
    db.save_order(o_sell3)
    eng.resolve_review_order(o_sell3.id, action="mark_filled", fill_price=120.0, filled_quantity=sh)
    b_ed = db.get_bot(bot.id)
    b_ed.anchor_mode = "swing_high"  # user edits the anchor after the rollover
    db.save_bot(b_ed)
    with pytest.raises(ValueError, match="錨點|禁止自動沖銷"):
        _reverse_current(eng, o_sell3.id)

    # Non-rollover partial sell + editing reference_high -> MUST refuse reversal!
    o_psell2 = o_psell.model_copy(
        update={
            "id": "ord-r5-psell-ref-edit",
            "broker_order_id": "",
            "status": "unknown",
            "manually_filled": False,
            "manual_fill_reversed": False,
            "manual_fill_snapshot_json": None,
        }
    )
    # Use a fresh bot holding shares for clean non-rollover reference_high edit check
    b_ed2 = db.get_bot(bot.id)
    b_ed2.total_shares = 10
    b_ed2.cycle_count = 1
    db.save_bot(b_ed2)
    db.save_order(o_psell2)
    eng.resolve_review_order(o_psell2.id, action="mark_filled", fill_price=110.0, filled_quantity=5)
    b_ed3 = db.get_bot(bot.id)
    b_ed3.reference_high = 999.0
    db.save_bot(b_ed3)
    with pytest.raises(ValueError, match="錨點|禁止自動沖銷"):
        _reverse_current(eng, o_psell2.id)


def test_r5_opus_r5_p2_1_resaved_same_pin_emits_x_session_invalid_header(tmp_path: Path):
    """R5 P2-1: Re-saving the SAME PIN rotates salt, invalidating other devices' old sessions;
    middleware signals `X-Session-Invalid: 1` whenever a stale X-Session-Token falls back to valid X-Access-Pin!
    """
    import backend.main as main_mod

    orig_db, orig_md, orig_eng = main_mod.db, main_mod.market_data, main_mod.engine
    main_mod._pin_failures.clear()
    main_mod._global_pin_failures.clear()
    main_mod._global_pin_failures_1h.clear()
    main_mod._pin_verify_cache.clear()
    try:
        db, md, live, eng = make_live_engine(tmp_path / "r5_p2_1")
        main_mod.db, main_mod.market_data, main_mod.engine = db, md, eng
        client = TestClient(main_mod.app, client=("127.0.0.1", 50000))

        # 1) Set PIN on desktop -> mobile receives session token tok1
        r1 = client.put("/api/settings", json={"access_pin": "StrongPin88"})
        assert r1.status_code == 200
        tok1 = r1.json()["session_token"]

        # 2) Re-save the EXACT SAME PIN on desktop -> salt rotates, invalidating tok1!
        r2 = client.put(
            "/api/settings",
            json={"access_pin": "StrongPin88"},
            headers={"X-Session-Token": tok1},
        )
        assert r2.status_code == 200

        # 3) Mobile sends stale tok1 + valid PIN (cached path) -> 200 OK + X-Session-Invalid: 1!
        r_stale_cached = client.get(
            "/api/dashboard",
            headers={"X-Session-Token": tok1, "X-Access-Pin": "StrongPin88"},
        )
        assert r_stale_cached.status_code == 200
        assert r_stale_cached.headers.get("X-Session-Invalid") == "1"

        # 4) Clear cache (fresh PBKDF2 path) -> STILL returns 200 OK + X-Session-Invalid: 1!
        main_mod._pin_verify_cache.clear()
        r_stale_pbkdf = client.get(
            "/api/dashboard",
            headers={"X-Session-Token": tok1, "X-Access-Pin": "StrongPin88"},
        )
        assert r_stale_pbkdf.status_code == 200
        assert r_stale_pbkdf.headers.get("X-Session-Invalid") == "1"

        # 5) Mobile exchanges for fresh session tok2 -> subsequent requests have NO X-Session-Invalid header!
        r_sess = client.post("/api/auth/session", headers={"X-Access-Pin": "StrongPin88"})
        assert r_sess.status_code == 200
        tok2 = r_sess.json()["session_token"]
        r_fresh = client.get("/api/dashboard", headers={"X-Session-Token": tok2})
        assert r_fresh.status_code == 200
        assert r_fresh.headers.get("X-Session-Invalid") is None

        # 6) R6 P2-2: Non-ASCII characters in X-Session-Token or legacy PIN MUST return 401 (NEVER HTTP 500 TypeError!)
        exp_future = int(tok2.split(".", 1)[0])
        assert main_mod._verify_device_session(db.get_settings(), f"{exp_future}.nonce123.é") is False
        r_non_ascii_tok = client.get(
            "/api/dashboard",
            headers=[(b"x-session-token", f"{exp_future}.nonce123.é".encode("latin-1"))],
        )
        assert r_non_ascii_tok.status_code == 401
        # Also verify direct `_verify_pin_value` handles non-ASCII candidates against legacy plaintext PIN without TypeError
        s_legacy = db.get_settings().model_copy(update={"access_pin_hash": "", "access_pin": "LegacyPin88"})
        assert main_mod._verify_pin_value(s_legacy, "密碼測試é") is False
        assert main_mod._verify_pin_value(s_legacy, "LegacyPin88") is True

        # 7) R7 P2-1: JSON lone UTF-16 surrogates (`\ud800`) in PIN, settings, bot name, and spot note
        #    MUST all return clean 4xx (422) via StrictModel + _sanitize_json_value, NEVER HTTP 500!
        r_sur_verify = client.post(
            "/api/auth/verify",
            content=b'{"pin":"\\ud800"}',
            headers={"Content-Type": "application/json"},
        )
        assert r_sur_verify.status_code == 422

        r_sur_settings = client.put(
            "/api/settings",
            content=b'{"access_pin":"\\ud800abcdefgh"}',
            headers={"Content-Type": "application/json", "X-Session-Token": tok2},
        )
        assert r_sur_settings.status_code == 422

        r_sur_bot = client.post(
            "/api/bots",
            content=(
                b'{"symbol":"SMH","name":"bad\\ud800bot","strategy_type":"wide_grid",'
                b'"execution_mode":"full_auto","anchor_mode":"deep_dip","budget_usd":5000,'
                b'"tranche_weights":[25,31,44],"buy_drops_pct":[0,10,20]}'
            ),
            headers={"Content-Type": "application/json", "X-Session-Token": tok2},
        )
        assert r_sur_bot.status_code == 422

        r_sur_spot = client.post(
            "/api/spot/order",
            content=(
                b'{"symbol":"SMH","action":"BUY","order_type":"LMT","tif":"DAY",'
                b'"quantity":1,"limit_price":100.0,"note":"bad\\ud800note"}'
            ),
            headers={"Content-Type": "application/json", "X-Session-Token": tok2},
        )
        assert r_sur_spot.status_code == 422

        # 8) R8 P2-1: 800-level deeply nested JSON arrays & objects MUST return 422 (NEVER 500 RecursionError)
        #    AND must NOT echo raw sensitive `input` back in 422 response body!
        deep_arr = (b'{"pin":' + b"[" * 800 + b"]" * 800 + b"}")
        r_deep_unauth = client.post(
            "/api/auth/verify",
            content=deep_arr,
            headers={"Content-Type": "application/json"},
        )
        assert r_deep_unauth.status_code == 422
        assert all("input" not in item for item in r_deep_unauth.json().get("detail", []))

        deep_obj = (b'{"access_pin":' + b'{"a":' * 800 + b"1" + b"}" * 800 + b"}")
        r_deep_write = client.put(
            "/api/settings",
            content=deep_obj,
            headers={"Content-Type": "application/json", "X-Session-Token": tok2},
        )
        assert r_deep_write.status_code == 422

        # Confirm original PIN & session remain completely unaffected
        assert client.get("/api/dashboard", headers={"X-Session-Token": tok2}).status_code == 200
    finally:
        main_mod.db, main_mod.market_data, main_mod.engine = orig_db, orig_md, orig_eng
        main_mod._pin_failures.clear()
        main_mod._global_pin_failures.clear()
        main_mod._global_pin_failures_1h.clear()
        main_mod._pin_verify_cache.clear()


