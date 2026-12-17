"""Phase 19 / Wave 2 (P1): intents never die by themselves, price is the floor, protective exits are never blocked,
simple beats clever.

A1 gap-up BUY rests at its cap and is re-placed every trading day (manual 30 real trading days; immediate first
tranche re-based on the new close) · A2 single `exiting` Tier 3 state · A3 TW T+1 · A4 disposition stocks +
ex-dividend scaling / ex-right pause · A5 no velocity brake, whole+odd legs together, TW 08:30 real ROD vs US software
trigger, cycle reset keeps params · A8 Custom ETF baskets carry over · A9 manual-order compensations ·
A11 cash-short buy reservations roll forward · B7 TW 08:30 session.
"""

from __future__ import annotations

import importlib
import json
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Optional

import pytest

import backend.engine.strategy_engine as se_mod
from backend.tests.live_identity import SyntheticBrokerAdapter
from backend.brokers.base import (
    BrokerAccountBalance,
    BrokerConnectionStatus,
    BrokerOrderRequest,
    BrokerOrderResult,
    BrokerOrderUpdate,
    BrokerPosition,
    DispositionInfo,
)
from backend.engine.account_manager import AccountManager
from backend.engine.calculator import optimize_tw_order_legs, split_tw_common_odd
from backend.engine.market_hours import TW_TZ, get_tw_market_session, get_us_market_session
from backend.models import CreateBotRequest, QueuedCompensationOrder, SpotOrderRequest
from backend.notifier import format_event_telegram_html
from backend.tests.test_strategy_engine import make_engine

MON, TUE, WED = "2026-12-07", "2026-12-08", "2026-12-09"
FRI = "2026-12-04"


def _tw_at(day: str, hh: int, mm: int):
    y, m, d = (int(x) for x in day.split("-"))
    return get_tw_market_session(now_utc=datetime(y, m, d, hh, mm, tzinfo=TW_TZ).astimezone(timezone.utc))


class TWFake(SyntheticBrokerAdapter):
    """Live Taiwan broker stub: real contract band / reference / disposition fields, async orders."""

    def __init__(self, md: Any) -> None:
        self.broker_type = "shioaji_tw_live"
        self.md = md
        self.seq = 0
        self.placed: list[BrokerOrderRequest] = []
        self.updates: dict[str, BrokerOrderUpdate] = {}
        self.limits: dict[str, tuple[Optional[float], Optional[float]]] = {}
        self.refs: dict[str, float] = {}
        self.disp: dict[str, DispositionInfo] = {}
        self.reserved: list[tuple[str, int]] = []
        self.earmark_calls = 0
        self.positions: Optional[list[BrokerPosition]] = None

    def connect(self):
        return self.get_status()

    def disconnect(self) -> None:
        return None

    def get_status(self):
        return BrokerConnectionStatus(
            broker_type="shioaji_tw_live", connected=True, account_id="S-FAKE", mode_label="TW fake",
            market="TW", currency="TWD", message="ok",
        )

    def get_quote(self, symbol: str):
        q = self.md.get_quote(symbol)
        return q.model_copy(update={"source": "shioaji_tw", "is_override": False, "is_stale": False, "rth_session_ready": True})

    def get_kbars(self, symbol: str, days: int = 120):
        return []

    def place_order(self, req: BrokerOrderRequest) -> BrokerOrderResult:
        self.seq += 1
        oid = f"TWF-{self.seq:04d}"
        self.placed.append(req)
        self.updates[oid] = BrokerOrderUpdate(
            account_identity=self.order_account_identity(),
            broker_order_id=oid, symbol=req.symbol, action=req.action, status="submitted", order_qty=req.quantity,
            limit_price=req.limit_price,
        )
        return BrokerOrderResult(broker_order_id=oid, status="submitted", fill_price=None, notional_usd=0.0, fee_usd=0.0, message="ok")

    def cancel_order(self, broker_order_id: str):
        upd = self.updates.get(broker_order_id)
        if upd and upd.status in ("submitted", "partially_filled"):
            upd.status = "cancelled"
            upd.cancel_quantity = upd.order_qty - upd.filled_qty
        return True, "cancelled"

    def get_order_status(self, broker_order_id: str):
        return self.updates.get(broker_order_id)

    def get_price_limits(self, symbol: str):
        return self.limits.get(symbol, (None, None))

    def get_reference_price(self, symbol: str):
        return self.refs.get(symbol)

    def get_disposition_info(self, symbol: str):
        return self.disp.get(symbol)

    def reserve_stock(self, symbol: str, shares: int):
        self.reserved.append((symbol, int(shares)))
        return True, "預收券完成"

    def reserve_earmarking(self, *a, **k):  # must NEVER be used (cash is never earmarked for disposition buys)
        self.earmark_calls += 1
        return True, ""

    def list_positions(self):
        return self.positions

    def get_account_balance(self):
        return BrokerAccountBalance(currency="TWD", available_cash_usd=50_000_000.0, total_cash_usd=50_000_000.0)

    def supports_live_balance_check(self) -> bool:
        return True


def _tw_rig(tmp_path: Path, price: float = 100.0, sym: str = "2330"):
    ctx = AccountManager(db_path=tmp_path / "p1.db", enable_live_yahoo=False).get_account("shioaji_tw_live")
    eng, db, md = ctx.engine, ctx.db, ctx.market_data
    pools = db.get_pools()
    pools.broker_cash_usd = 50_000_000.0
    pools.balance_confirmed = True
    db.save_pools(pools)
    fake = TWFake(md)
    fake.attach(eng)
    md.allow_overrides = True
    md.set_override(sym, price)
    fake.limits[sym] = (round(price * 0.9, 2), round(price * 1.1, 2))
    fake.refs[sym] = price
    return eng, db, md, fake


def _set_session(eng, day: str, hh: int, mm: int) -> None:
    """Freeze BOTH the engine's session and its wall clock (close-out / T+0 / corporate actions read the clock)."""
    y, m, d = (int(x) for x in day.split("-"))
    now = datetime(y, m, d, hh, mm, tzinfo=TW_TZ).astimezone(timezone.utc)
    eng.get_market_session = lambda *_a, **_k: get_tw_market_session(now_utc=now)
    se_mod._utc_now = lambda: now  # restored by the autouse fixture below


@pytest.fixture(autouse=True)
def _restore_clock(monkeypatch):
    # Order creation must be on the same simulated day as the closing auction.
    monkeypatch.setattr(se_mod, "utc_now_iso", lambda: se_mod._utc_now().isoformat())
    orig = se_mod._utc_now
    yield
    se_mod._utc_now = orig


def _fill_all(eng, fake, db, price: Optional[float] = None, action: Optional[str] = None) -> None:
    for o in db.list_open_orders():
        if action and o.action != action:
            continue
        upd = fake.updates[o.broker_order_id]
        upd.status, upd.filled_qty, upd.avg_fill_price = "filled", o.quantity, price or o.limit_price
    eng.sync_broker_orders()


def _armed_tw_bot(eng, db, fake, md, *, shares_day: str = MON):
    """TW bot holding ~1,200 shares bought on `shares_day`, TP1/TP2 done, Tier 3 armed from a NT$150 high."""
    _set_session(eng, shares_day, 10, 0)
    bot = eng.create_bot(CreateBotRequest(symbol="2330", anchor_mode="deep_dip", budget_usd=130_000.0,
                                          tranche_weights=[100], buy_drops_pct=[0], tp1_pct=20.0, tp2_pct=30.0,
                                          trailing_stop_pct=10.0, immediate_first_tranche=False))
    eng.evaluate_all_bots()
    _fill_all(eng, fake, db, 100.0, action="BUY")
    eng.evaluate_all_bots()
    _fill_all(eng, fake, db, 100.0, action="BUY")
    b = db.get_bot(bot.id)
    for o in db.list_open_orders():  # drop resting TP orders: this rig starts from an armed trailing stop
        fake.cancel_order(o.broker_order_id)
    eng.sync_broker_orders()
    b = db.get_bot(bot.id)
    b.tp_tiers[0].status = "filled"
    b.tp_tiers[0].planned_shares = 0
    b.tp_tiers[1].status = "filled"
    b.tp_tiers[1].planned_shares = 0
    b.trailing_armed = True
    b.trailing_high_price = 150.0
    b.tp_tiers[2].status = "armed"
    b.tp_tiers[2].planned_shares = b.total_shares
    b.tp_tiers[2].user_hold_date = None
    b.status = "trailing"
    for t in b.tranches:
        t.user_hold_date = None
    db.save_bot(b)
    return db.get_bot(bot.id)


# ---------------------------------------------------------------- B7

def test_b7_tw_sends_real_rod_from_0830_without_open_buffer_us_unchanged():
    assert _tw_at(MON, 8, 25).can_execute_rth_now is False
    pre = _tw_at(MON, 8, 35)
    assert pre.can_execute_rth_now is True and pre.is_preopen_auction is True and pre.is_rth is False
    first = _tw_at(MON, 9, 0)
    assert first.session == "rth" and first.can_execute_rth_now is True and first.is_open_buffer is False
    assert "08:30" in _tw_at(MON, 14, 0).next_rth_exec_tw
    us_buf = get_us_market_session(datetime(2026, 12, 7, 14, 31, tzinfo=timezone.utc), open_buffer_minutes=2)
    assert us_buf.session == "rth_open_buffer" and us_buf.can_execute_rth_now is False


def test_b7_odd_lot_reform_queued_pure_odd_and_mixed_intents_go_out_together_at_0830(tmp_path: Path):
    """2026/12/07 TWSE intraday odd-lot reform: odd-lot ROD orders are accepted from 08:30 (first match 09:00)."""
    eng, db, md, fake = _tw_rig(tmp_path)
    _set_session(eng, FRI, 14, 0)
    q_odd = eng.place_spot_order(SpotOrderRequest(symbol="2330", action="BUY", quantity=300, order_type="LMT", limit_price=99.0))
    q_mix = eng.place_spot_order(SpotOrderRequest(symbol="2330", action="BUY", quantity=1300, order_type="LMT", limit_price=98.0))
    assert q_odd["queued"] is True and q_mix["queued"] is True and fake.placed == []
    _set_session(eng, MON, 8, 35)
    eng.process_compensation_queue()
    got = sorted((r.limit_price, r.quantity, r.tif) for r in fake.placed)
    assert got == [(98.0, 300, "ROD"), (98.0, 1000, "ROD"), (99.0, 300, "ROD")]
    for cid in (q_odd["compensation"]["id"], q_mix["compensation"]["id"]):
        assert db.get_compensation_order(cid).status == "executed"
        assert db.get_compensation_order(f"{cid}-odd") is None  # no more 09:00 odd-lot split row
    n = len(fake.placed)
    _set_session(eng, MON, 9, 1)
    eng.process_compensation_queue()
    assert len(fake.placed) == n  # nothing re-sent at 09:00


# ---------------------------------------------------------------- A5

def test_a5_velocity_guard_removed_fast_drop_buys_and_api_stays_empty(tmp_path: Path):
    with pytest.raises(ImportError):
        importlib.import_module("backend.engine.velocity_guard")
    db, md, eng = make_engine(tmp_path, velocity_guard_enabled=True)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(CreateBotRequest(symbol="SMH", budget_usd=10_000.0, tranche_weights=[25, 31, 44],
                                          buy_drops_pct=[0, 10, 20], tp1_pct=15.0, tp2_pct=28.0,
                                          immediate_first_tranche=True))
    md.set_override("SMH", 85.0)  # -15% crash straight through T2
    evs = eng.evaluate_bot(db.get_bot(bot.id), now_ts=10.0)
    assert db.get_bot(bot.id).tranches[1].status == "filled"
    assert not any(str(e.get("event", "")).startswith("velocity") for e in evs)
    md.set_override("SMH", 130.0)  # rocket straight through TP1
    eng.evaluate_bot(db.get_bot(bot.id), now_ts=20.0)
    assert db.get_bot(bot.id).tp_tiers[0].status == "filled"
    assert eng.get_dashboard_snapshot()["velocity_guards"] == {}


def test_a5_b4_one_split_rule_and_whole_plus_odd_sent_together(tmp_path: Path):
    assert split_tw_common_odd(1200) == [(1000, "Common"), (200, "IntradayOdd")]
    assert split_tw_common_odd(800) == [(800, "IntradayOdd")]
    plan = optimize_tw_order_legs("BUY", 1000, 22.8, "00878")  # min fee hit: still ONE whole-lot order
    assert [(l["quantity"], l["order_lot"]) for l in plan["legs"]] == [(1000, "Common")] and plan["saved_fee_twd"] == 0.0
    eng, db, md, fake = _tw_rig(tmp_path)
    _set_session(eng, MON, 10, 0)
    bot = eng.create_bot(CreateBotRequest(symbol="2330", budget_usd=200_000.0, tranche_weights=[100], buy_drops_pct=[0],
                                          immediate_first_tranche=False))
    tr = db.get_bot(bot.id).tranches[0]
    res = eng._execute_buy_all_legs(db.get_bot(bot.id), tr, 1200, 100.0, "一次送齊")
    assert [r.quantity for r in fake.placed] == [1000, 200]
    assert [e["event"] for e in res["split_results"]] == ["order_submitted", "order_submitted"]
    assert eng._remaining_tranche_shares(db.get_bot(bot.id), db.get_bot(bot.id).tranches[0]) == max(tr.planned_shares - 1200, 0)


def test_a5_tw_rests_real_rod_at_every_reachable_target_from_0830_us_waits_for_touch(tmp_path: Path):
    eng, db, md, fake = _tw_rig(tmp_path)
    _set_session(eng, MON, 8, 35)  # pre-open auction
    bot = eng.create_bot(CreateBotRequest(symbol="2330", anchor_mode="swing_high", reference_high=100.0,
                                          budget_usd=1_000_000.0, tranche_weights=[30, 30, 40], buy_drops_pct=[2, 5, 15],
                                          immediate_first_tranche=False))
    eng.evaluate_all_bots()
    prices = sorted({r.limit_price for r in fake.placed if r.action == "BUY"})
    assert prices == [95.0, 98.0]  # T3 (85) is below today's limit-down 90 -> not sent, waits for a later day
    assert all(r.tif == "ROD" for r in fake.placed)
    # 2026/12/07 TWSE odd-lot reform: odd lots are accepted from 08:30 too -> whole + odd sent together at 08:35
    for px in (95.0, 98.0):
        legs = [r for r in fake.placed if r.limit_price == px]
        assert any(r.quantity % 1000 == 0 for r in legs) and any(0 < r.quantity < 1000 for r in legs)
    b_pre = db.get_bot(bot.id)
    for tr in b_pre.tranches[:2]:
        assert eng._remaining_tranche_shares(b_pre, tr) == 0  # the FULL tranche is already resting at 08:35
    n = len(fake.placed)
    _set_session(eng, MON, 9, 1)
    eng.evaluate_all_bots()
    assert len(fake.placed) == n  # nothing left to "top up" at 09:00, never duplicated
    eng.evaluate_all_bots()
    assert len(fake.placed) == n
    assert db.list_compensation_orders(status="queued") == []

    # US: no pre-placed buy grid (no USD buying power locked), software touch trigger instead
    dbu, mdu, engu = make_engine(tmp_path / "us")
    mdu.set_override("SMH", 100.0)
    engu.create_bot(CreateBotRequest(symbol="SMH", anchor_mode="swing_high", reference_high=100.0, budget_usd=30_000.0,
                                     tranche_weights=[30, 30, 40], buy_drops_pct=[2, 5, 15], immediate_first_tranche=False))
    engu.evaluate_all_bots()
    assert dbu.list_orders() == []
    mdu.set_override("SMH", 97.9)
    engu.evaluate_all_bots()
    assert [o.action for o in dbu.list_orders()] == ["BUY"]


def test_a5_b5_cycle_reset_keeps_user_anchor_mode_and_drops(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(CreateBotRequest(symbol="SMH", anchor_mode="deep_dip", budget_usd=10_000.0,
                                          tranche_weights=[25, 31, 44], buy_drops_pct=[0, 9, 17], immediate_first_tranche=True))
    md.set_override("SMH", 110.0)
    eng.place_manual_bot_order(bot.id, "SELL")
    b = db.get_bot(bot.id)
    assert b.cycle_count == 2 and b.total_shares == 0
    assert b.anchor_mode == "deep_dip" and b.buy_drops_pct == [0.0, 9.0, 17.0]


# ---------------------------------------------------------------- A1

def test_a1_manual_limit_gap_up_rests_at_cap_rolls_daily_and_expires_after_30_days(tmp_path: Path):
    eng, db, md, fake = _tw_rig(tmp_path)
    _set_session(eng, FRI, 14, 0)
    q = eng.place_spot_order(SpotOrderRequest(symbol="2330", action="BUY", quantity=1000, order_type="LMT", limit_price=100.0))
    assert q["queued"] is True and q["intent_max_days"] == 30
    comp_id = q["compensation"]["id"]

    _set_session(eng, MON, 8, 35)  # gaps up: reference 103
    fake.refs["2330"], fake.limits["2330"] = 103.0, (92.7, 113.3)
    md.set_override("2330", 103.0)
    eng.process_compensation_queue()
    assert [(r.action, r.limit_price, r.tif) for r in fake.placed] == [("BUY", 100.0, "ROD")]  # rests AT the cap
    assert db.get_compensation_order(comp_id).status == "executed"
    assert "嚴守上限" in db.get_compensation_order(comp_id).resolution_note

    _set_session(eng, MON, 13, 40)  # unfilled at the close -> rolls to the next real trading day
    evs = eng.sync_broker_orders()
    exp = next(e for e in evs if e.get("event") == "order_expired")
    rolled = db.get_compensation_order(f"{comp_id}-d1")
    assert rolled is not None and rolled.status == "queued" and rolled.target_et_date == TUE
    assert rolled.intent_days_used == 1 and rolled.max_buy_limit_price == 100.0 and rolled.quantity == 1000
    assert exp.get("intent_rolled")

    _set_session(eng, TUE, 8, 35)
    eng.process_compensation_queue()
    assert len(fake.placed) == 2 and fake.placed[-1].limit_price == 100.0  # re-placed the next day

    # Day 30 without a fill -> expires with a notification (never a 31st day)
    tail = rolled.model_copy(update={"id": "comp-tail", "intent_days_used": 29, "target_et_date": TUE, "status": "queued"})
    db.save_compensation_order(tail)
    _set_session(eng, WED, 8, 35)
    evs2 = eng.process_compensation_queue()
    assert db.get_compensation_order("comp-tail").status == "expired_unfilled"
    ev_x = next(e for e in evs2 if e.get("event") == "manual_intent_expired")
    assert "30 個交易日" in format_event_telegram_html({**ev_x, "account_id": "shioaji_tw_live"})


def test_a1_immediate_first_tranche_caps_at_plus_2pct_and_rebases_on_new_close_daily(tmp_path: Path):
    eng, db, md, fake = _tw_rig(tmp_path)
    _set_session(eng, MON, 10, 0)
    bot = eng.create_bot(CreateBotRequest(symbol="2330", budget_usd=110_000.0, tranche_weights=[100], buy_drops_pct=[0],
                                          immediate_first_tranche=True))
    t1 = db.get_bot(bot.id).tranches[0]
    assert t1.immediate_cap_pct == 2.0 and fake.placed and all(r.limit_price <= 102.0 for r in fake.placed)

    _set_session(eng, MON, 13, 40)
    eng.sync_broker_orders()  # unfilled at the close -> the intent stays, nothing is cancelled for good
    t1 = db.get_bot(bot.id).tranches[0]
    assert t1.status == "waiting" and t1.immediate_cap_pct == 2.0

    _set_session(eng, TUE, 8, 35)  # new previous close 105 -> today's cap = 105 x 1.02 = 107.1 -> NT$107.0
    fake.refs["2330"], fake.limits["2330"] = 105.0, (94.5, 115.5)
    md.set_override("2330", 110.0)
    n = len(fake.placed)
    eng.evaluate_all_bots()
    new = [r for r in fake.placed[n:] if r.action == "BUY"]
    assert new and all(r.limit_price == 107.0 for r in new)  # rests at the new cap, waits for a pullback
    assert db.get_bot(bot.id).tranches[0].status == "submitted"


# ---------------------------------------------------------------- A2

def test_a2_single_exiting_state_chases_without_caps_reverts_on_rebound_and_queues_at_limit_down(tmp_path: Path):
    eng, db, md, fake = _tw_rig(tmp_path)
    bot = _armed_tw_bot(eng, db, fake, md, shares_day=MON)
    eng._exit_reprice_cooldown_sec = lambda _s: 0.0  # type: ignore[method-assign]
    _set_session(eng, TUE, 10, 0)  # bought Monday -> sellable Tuesday
    fake.limits["2330"] = (120.0, 150.0)
    md.set_override("2330", 134.0)  # stop line NT$135
    evs = eng.evaluate_all_bots()
    assert any(e.get("event") == "trailing_exit_started" for e in evs)
    t3 = db.get_bot(bot.id).tp_tiers[2]
    assert t3.status == "exiting" and t3.exit_active
    first = [r for r in fake.placed if r.action == "SELL"]
    assert first and all(r.limit_price == 133.0 for r in first)  # 134 x 0.995 = 133.33 -> tick 0.5 down

    fake.limits["2330"] = (100.0, 150.0)
    for px in (130.0, 126.0, 122.0, 118.0, 115.0):  # 5 re-prices, 15% below the stop line: no cap, no 8% stop
        md.set_override("2330", px)
        eng.evaluate_all_bots()
        working = [o for o in db.list_open_orders() if o.action == "SELL"]
        assert working and max(o.limit_price for o in working) <= px
    assert db.get_bot(bot.id).tp_tiers[2].status == "exiting"

    md.set_override("2330", 140.0)  # back above the line -> pull the exit, back to armed
    evs_r = eng.evaluate_all_bots()
    assert any(e.get("event") == "trailing_exit_reverted" for e in evs_r)
    assert db.list_open_orders() == [] and db.get_bot(bot.id).tp_tiers[2].status == "armed"

    _set_session(eng, TUE, 13, 20)  # breaks again late, locked limit-down: nothing fills today
    fake.limits["2330"] = (126.0, 154.0)
    md.set_override("2330", 126.0)
    eng.evaluate_all_bots()
    _set_session(eng, TUE, 13, 40)
    eng.sync_broker_orders()  # expired at the close; the exit intent survives
    assert db.get_bot(bot.id).tp_tiers[2].status == "exiting"
    _set_session(eng, WED, 8, 35)  # next day 08:30: whole lots AND the odd lot queue at TODAY's limit-down
    fake.limits["2330"] = (113.5, 138.5)
    held = db.get_bot(bot.id).total_shares
    assert held % 1000  # mixed holding (whole lots + odd remainder)
    n = len(fake.placed)
    eng.evaluate_all_bots()
    q = fake.placed[n:]
    assert q and all(r.action == "SELL" and r.limit_price == 113.5 and r.tif == "ROD" for r in q)
    assert [r.quantity for r in q] == [held - held % 1000, held % 1000]  # 2026/12/07: odd lots join the 09:00 match


# ---------------------------------------------------------------- A3

def test_a3_tw_t0_shares_never_sold_same_day_no_reject_and_exit_next_0830(tmp_path: Path):
    eng, db, md, fake = _tw_rig(tmp_path)
    _set_session(eng, MON, 10, 0)
    eng.place_spot_order(SpotOrderRequest(symbol="2330", action="BUY", quantity=2300, order_type="LMT", limit_price=100.0))
    _fill_all(eng, fake, db, 100.0)
    assert db.get_manual_position("2330").shares == 2300
    n = len(fake.placed)
    res = eng.place_spot_order(SpotOrderRequest(symbol="2330", action="SELL", quantity=2300, order_type="LMT", limit_price=101.0))
    assert res["queued"] is True and res["wait_code"] == "t1_locked"
    assert len(fake.placed) == n  # NOTHING blind-sent to the broker (whole lots AND odd lot alike)
    comp = db.get_compensation_order(res["compensation"]["id"])
    assert comp.target_et_date == TUE
    eng.process_compensation_queue()
    assert len(fake.placed) == n  # still today: waits

    _set_session(eng, TUE, 9, 5)
    fake.refs["2330"] = 100.0
    eng.process_compensation_queue()
    sells = [r for r in fake.placed[n:] if r.action == "SELL"]
    assert [r.quantity for r in sells] == [2000, 300] and all(r.limit_price >= 101.0 for r in sells)

    # Bot: bought today -> manual sell-all same day is deferred to the next 08:30, buys stop, no rejection counted
    eng2, db2, md2, fake2 = _tw_rig(tmp_path / "bot")
    _set_session(eng2, MON, 10, 0)
    bot = eng2.create_bot(CreateBotRequest(symbol="2330", budget_usd=210_000.0, tranche_weights=[100], buy_drops_pct=[0],
                                           immediate_first_tranche=False))
    eng2.evaluate_all_bots()
    _fill_all(eng2, fake2, db2, 100.0, action="BUY")
    eng2.evaluate_all_bots()
    assert not any(r.action == "SELL" for r in fake2.placed)  # TP orders are NOT placed for T+0 shares
    q2 = eng2.place_manual_bot_order(bot.id, "SELL")
    assert q2["queued"] is True and q2["compensation"]["wait_code"] == "t1_locked"
    b = db2.get_bot(bot.id)
    assert b.buy_paused is True and b.sell_consecutive_rejects == 0 and b.sell_reject_backoff_until is None
    assert not any(r.action == "SELL" for r in fake2.placed)
    _set_session(eng2, TUE, 8, 35)
    held2 = db2.get_bot(bot.id).total_shares
    eng2.process_compensation_queue()
    # Red-team P1-9: a one-tap sell-all has no user limit -> it waits for 09:00's first real trade (never rests at
    # yesterday's close in the 08:30 auction)
    assert not any(r.action == "SELL" for r in fake2.placed)
    assert db2.get_compensation_order(q2["compensation"]["id"]).wait_code == "preopen_wait"
    _set_session(eng2, TUE, 9, 1)
    eng2.process_compensation_queue()
    sells2 = [r for r in fake2.placed if r.action == "SELL"]
    assert sum(r.quantity for r in sells2) == held2  # whole lots + odd remainder together at 09:01
    assert not [c for c in db2.list_compensation_orders() if c.id.endswith("-odd")]

    # Broker cross-check: yd_quantity is the conservative cap
    fake2.positions = [BrokerPosition(symbol="2330", quantity=500, yd_quantity=0)]
    eng2._tw_yd_cache = {"date": "", "map": None, "mono": -1e9}
    assert eng2._get_free_bot_sell_shares(db2.get_bot(bot.id)) == 0


# ---------------------------------------------------------------- A4

def test_a4_disposition_sell_reserves_stock_buy_held_without_earmarking_and_resumes(tmp_path: Path):
    eng, db, md, fake = _tw_rig(tmp_path)
    bot = _armed_tw_bot(eng, db, fake, md, shares_day=MON)
    fake.disp["2330"] = DispositionInfo(level=1, match_interval_min=5, prepay_ratio=1.0)
    assert eng._exit_reprice_cooldown_sec("2330") == 300.0  # re-price cadence follows the disposition interval
    _set_session(eng, TUE, 10, 0)
    fake.limits["2330"] = (120.0, 150.0)
    md.set_override("2330", 134.0)
    eng.evaluate_all_bots()
    sells = [r for r in fake.placed if r.action == "SELL"]
    assert sells and sum(q for _s, q in fake.reserved) == sum(r.quantity for r in sells)  # 圈券 before every sell

    # Buy side: a new buy intent is held (never reserve_earmarking), resumes automatically when cleared
    eng2, db2, md2, fake2 = _tw_rig(tmp_path / "buy")
    fake2.disp["2330"] = DispositionInfo(level=2, match_interval_min=20, prepay_ratio=1.0)
    pushed: list[dict] = []
    eng2.on_notify_events = pushed.extend
    _set_session(eng2, MON, 10, 0)
    b2 = eng2.create_bot(CreateBotRequest(symbol="2330", budget_usd=110_000.0, tranche_weights=[100], buy_drops_pct=[0],
                                          immediate_first_tranche=False))
    eng2.evaluate_all_bots()
    assert fake2.placed == [] and fake2.earmark_calls == 0
    assert db2.get_bot(b2.id).disposition_buy_hold is True
    hold = next(e for e in pushed if e.get("event") == "disposition_buy_hold")
    assert "處置" in format_event_telegram_html({**hold, "account_id": "shioaji_tw_live"})
    q = eng2.place_spot_order(SpotOrderRequest(symbol="2330", action="BUY", quantity=1000, order_type="LMT", limit_price=100.0))
    assert q["queued"] is True and q["wait_code"] == "disposition_buy_hold" and fake2.placed == []

    fake2.disp.pop("2330")
    eng2.evaluate_all_bots()
    assert any(r.action == "BUY" for r in fake2.placed)
    assert db2.get_bot(b2.id).disposition_buy_hold is False
    assert any(e.get("event") == "disposition_buy_resumed" for e in pushed)
    assert fake2.earmark_calls == 0


def test_a4_ex_dividend_scales_prices_cost_untouched_and_ex_right_pauses(tmp_path: Path, monkeypatch):
    eng, db, md, fake = _tw_rig(tmp_path)
    md.set_override("2317", 100.0)
    fake.limits["2317"] = (90.0, 110.0)
    _set_session(eng, FRI, 10, 0)
    div_bot = eng.create_bot(CreateBotRequest(symbol="2330", anchor_mode="swing_high", reference_high=100.0,
                                              budget_usd=300_000.0, tranche_weights=[50, 50], buy_drops_pct=[10, 20],
                                              immediate_first_tranche=False))
    b = db.get_bot(div_bot.id)
    b.total_shares, b.avg_cost, b.total_cost_basis, b.trailing_high_price = 1000, 100.0, 100_100.0, 104.0
    db.save_bot(b)
    right_bot = eng.create_bot(CreateBotRequest(symbol="2317", budget_usd=110_000.0, tranche_weights=[100],
                                                buy_drops_pct=[10], immediate_first_tranche=False))
    for sym in ("2330", "2317"):
        db.set_kv(f"tw_close:{sym}", json.dumps({"date": FRI, "close": 100.0}))
    fake.refs["2330"], fake.refs["2317"] = 96.0, 50.0  # 2330 cash dividend NT$4; 2317 halves (1:1 stock dividend)
    eng._ex_rights_fetcher = lambda: {"2330": {"date": MON, "kind": "息"}, "2317": {"date": MON, "kind": "權"}}
    monkeypatch.setattr(se_mod, "_utc_now", lambda: datetime(2026, 12, 7, 8, 10, tzinfo=TW_TZ).astimezone(timezone.utc))
    _set_session(eng, MON, 8, 10)
    before = db.get_bot(div_bot.id)
    evs = eng.evaluate_all_bots()
    after = db.get_bot(div_bot.id)
    assert after.tranches[0].trigger_price == pytest.approx(before.tranches[0].trigger_price * 0.96, abs=0.5)
    assert after.reference_high == pytest.approx(96.0, abs=0.5)
    assert after.trailing_high_price == pytest.approx(104.0 * 0.96, abs=0.5)
    assert after.total_cost_basis == 100_100.0  # accounting cost never touched
    ev_div = next(e for e in evs if e.get("event") == "ex_dividend_adjusted")
    assert "除息" in format_event_telegram_html({**ev_div, "account_id": "shioaji_tw_live"})
    paused = db.get_bot(right_bot.id)
    assert paused.is_paused and paused.pause_reason == "corporate_action"
    assert any(e.get("event") == "corporate_action_paused" for e in evs)
    eng.evaluate_all_bots()  # once per day: never scaled twice
    assert db.get_bot(div_bot.id).tranches[0].trigger_price == after.tranches[0].trigger_price


# ---------------------------------------------------------------- A8

def test_a8_basket_missing_leg_carries_over_and_halted_leg_never_freezes_exits(tmp_path: Path):
    from backend.tests.test_custom_etf_bots import TUE as R_TUE
    from backend.tests.test_custom_etf_bots import Rig

    rig = Rig(tmp_path)
    rig.script["AVGO"] = "rejected"
    bot = rig.eng.create_bot(rig.req())
    rig.script.clear()
    rig.at("rth", R_TUE)  # a day later the hole is still being filled, never marked "filled" or dropped
    rig.due_now()
    evs = rig.tick()
    assert not any(e.get("event") == "etf_gap_expired" for e in evs)
    assert rig.shares(bot.id)["AVGO"] > 0 and rig.bot(bot.id).tranches[0].status == "filled"


# ---------------------------------------------------------------- A9

def test_a9_odd_lot_market_becomes_protected_limit_out_of_band_limit_queues_and_offhours_bot_order_queues(tmp_path: Path):
    eng, db, md, fake = _tw_rig(tmp_path)
    _set_session(eng, MON, 10, 0)
    r = eng.place_spot_order(SpotOrderRequest(symbol="2330", action="BUY", quantity=300, order_type="MKT"))
    assert r.get("queued") is not True
    assert (fake.placed[-1].order_type, fake.placed[-1].tif, fake.placed[-1].limit_price) == ("LMT", "ROD", 101.5)
    n = len(fake.placed)
    eng.place_spot_order(SpotOrderRequest(symbol="2330", action="BUY", quantity=1300, order_type="MKT"))
    mixed = fake.placed[n:]
    assert [(x.quantity, x.order_type, x.tif, x.limit_price) for x in mixed] == [
        (1000, "LMT", "ROD", 101.5), (300, "LMT", "ROD", 101.5),
    ]
    _set_session(eng, MON, 13, 27)  # Closing auction checks the requested order type before conversion.
    n = len(fake.placed)
    with pytest.raises(ValueError, match="收盤集合競價"):
        eng.place_spot_order(SpotOrderRequest(symbol="2330", action="BUY", quantity=1000, order_type="MKT"))
    assert len(fake.placed) == n
    eng.place_spot_order(SpotOrderRequest(symbol="2330", action="BUY", quantity=1000, order_type="LMT", limit_price=101.5, tif="ROD"))
    assert fake.placed[n].order_type == "LMT" and fake.placed[n].tif == "ROD" and fake.placed[n].limit_price == 101.5

    # Limit outside today's band -> queued (30 real trading days), placed at 08:30 once inside the band
    _set_session(eng, MON, 10, 0)
    n = len(fake.placed)
    q = eng.place_spot_order(SpotOrderRequest(symbol="2330", action="BUY", quantity=1000, order_type="LMT", limit_price=85.0))
    assert q["queued"] is True and q["wait_code"] == "band_wait" and len(fake.placed) == n
    eng.process_compensation_queue()
    assert len(fake.placed) == n  # 85 < today's limit-down 90: never sent
    _set_session(eng, TUE, 8, 35)
    fake.refs["2330"], fake.limits["2330"] = 86.0, (77.4, 94.6)
    eng.process_compensation_queue()
    assert fake.placed[-1].limit_price == 85.0 and fake.placed[-1].tif == "ROD"

    # Off-hours one-tap bot orders are queued for the open instead of rejected (sell-all also stops buys)
    _set_session(eng, TUE, 15, 0)
    bot = eng.create_bot(CreateBotRequest(symbol="2330", budget_usd=110_000.0, tranche_weights=[100], buy_drops_pct=[0],
                                          immediate_first_tranche=False))
    qb = eng.place_manual_bot_order(bot.id, "BUY", quantity=1000)
    assert qb["queued"] is True and qb["compensation"]["leg_type"] == "manual_bot"
    assert qb["compensation"]["intent_max_days"] == 30
    b = db.get_bot(bot.id)
    b.total_shares, b.avg_cost, b.total_cost_basis = 1000, 100.0, 100_000.0
    db.save_bot(b)
    qs = eng.place_manual_bot_order(bot.id, "SELL")
    assert qs["queued"] is True and qs["compensation"]["action"] == "SELL"
    assert db.get_bot(bot.id).buy_paused is True


# ---------------------------------------------------------------- A11

def test_a11_cash_short_buy_reservation_rolls_forward_instead_of_expiring_at_close(tmp_path: Path):
    eng, db, md, fake = _tw_rig(tmp_path)
    pools = db.get_pools()
    pools.broker_cash_usd = 1_000.0
    db.save_pools(pools)
    fake.get_account_balance = lambda: BrokerAccountBalance(currency="TWD", available_cash_usd=1_000.0, total_cash_usd=1_000.0)
    db.save_compensation_order(QueuedCompensationOrder(
        id="comp-cash-1", source="spot", leg_type="spot", symbol="2330", action="BUY", order_type="LMT", quantity=1000,
        original_trigger_price=100.0, max_buy_limit_price=100.0, reason="資金不足測試", target_et_date=MON,
        intent_id="comp-cash-1", intent_max_days=30, created_at="2026-12-04T08:00:00+00:00",
    ))
    _set_session(eng, MON, 10, 0)
    eng.process_compensation_queue()
    assert fake.placed == [] and db.get_compensation_order("comp-cash-1").status == "queued"
    _set_session(eng, MON, 13, 45)
    eng.process_compensation_queue()  # after the close: NOT expired
    assert db.get_compensation_order("comp-cash-1").status == "queued"
    _set_session(eng, TUE, 9, 5)
    pools = db.get_pools()
    pools.broker_cash_usd = 5_000_000.0
    db.save_pools(pools)
    fake.get_account_balance = lambda: BrokerAccountBalance(currency="TWD", available_cash_usd=5_000_000.0, total_cash_usd=5_000_000.0)
    eng._invalidate_live_balance_cache()
    eng.process_compensation_queue()
    item = db.get_compensation_order("comp-cash-1")
    assert item.status == "executed" and item.target_et_date == TUE and item.intent_days_used == 1
    assert fake.placed and fake.placed[-1].limit_price == 100.0
