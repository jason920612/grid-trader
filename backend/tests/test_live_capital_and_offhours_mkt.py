"""Regression tests for:
1. Combined Live Total Capital (`pools.total_capital_usd` on `/api/dashboard` derived directly
   from TW Live Net Worth + US Live Net Worth via `global_live_summary`, fail-closed on degraded,
   never altering sim/paper or mixing currencies in buying power).
2. Off-hours Market Orders (`MKT`) with Best-Price Open Execution (`cap_mode='best_open'`):
   - Off-hours US Shioaji BUY MKT & SELL MKT allowed & queued (`cap_mode='best_open'`), executed at
     open strictly as marketable protective `LMT` (never raw `MKT` BUY to SinoPac US!), while direct
     in-session US Shioaji BUY MKT remains rejected.
   - Off-hours TW MKT (including 08:30–09:00 pre-open `preopen_wait`), fresh L1 `ask1`/`bid1` pricing
     (common & odd-lot), gap-up execution without old `+2%` stranding, anti-spike ±5% collar, and
     anti-default BUY cash trim when opening gap exceeds free cash (never bypassing `balance_unavailable`
     or `cash_mismatch`).
   - Cancel-confirmed-first automatic best-price reprice during RTH: sync & async cancel, partial fill
     remainder, full-fill race preventing double order, deterministic idempotency key `mkt-rp:{id}`,
     `user_cancel_requested` stopping reprice, Kill Switch stopping reprice, and EOD rollover
     preserving `order_type='MKT'` & `cap_mode='best_open'`.
"""

from __future__ import annotations

from datetime import datetime, timedelta, timezone
from types import SimpleNamespace
from pathlib import Path
from typing import Any

import pytest

from backend.engine.account_manager import AccountManager
from backend.brokers.base import BrokerAccountBalance, BrokerOrderResult, BrokerOrderUpdate
from backend.engine.market_hours import MarketSessionInfo
from backend.engine.p1_intents import MKT_OPEN_MAX_REPRICES
from backend.main import _apply_live_combined_total_capital
from backend.models import ManualPosition, Quote, SpotOrderRequest


def _session(
    market: str,
    *,
    session: str,
    is_rth: bool,
    can_execute_rth_now: bool,
    is_preopen_auction: bool = False,
    is_closing_auction: bool = False,
    et_date: str = "2026-12-08",
    next_exec: str = "明日開盤",
) -> MarketSessionInfo:
    return MarketSessionInfo(
        session=session,  # type: ignore[arg-type]
        label_zh=session,
        is_rth=is_rth,
        is_open_buffer=False,
        can_execute_rth_now=can_execute_rth_now,
        is_preopen_digest_window=False,
        is_preopen_auction=is_preopen_auction,
        is_closing_auction=is_closing_auction,
        is_dst=False,
        rth_hours_tw="09:00–13:30" if market == "TW" else "22:30–05:00",
        et_time_str=f"{et_date} 10:00",
        tw_time_str=f"{et_date} 10:00",
        next_rth_exec_tw=next_exec,
        next_rth_exec_iso="",
        seconds_until_rth_exec=0 if can_execute_rth_now else 3600,
        open_buffer_minutes=2,
        et_date_str=et_date,
        effective_et_date_str=et_date,
        market=market,  # type: ignore[arg-type]
    )


def _live_quote(
    symbol: str,
    price: float,
    *,
    market: str,
    prev_close: float | None = None,
    is_stale: bool = False,
    extended_price: float | None = None,
) -> Quote:
    return Quote(
        symbol=symbol,
        price=price,
        prev_close=prev_close if prev_close is not None else price,
        change_pct=0.0,
        high_52w=price * 1.2,
        low_52w=price * 0.8,
        drawdown_pct=-16.67,
        timestamp=datetime.now(timezone.utc).isoformat(),
        source="shioaji_tw" if market == "TW" else "shioaji_us",
        is_override=False,
        is_stale=is_stale,
        high_52w_is_live=True,
        rth_session_ready=not is_stale,
        is_halted=False,
        extended_price=extended_price,
    )


class _ScriptedBrokerState:
    def __init__(self, broker_type: str, currency: str, cash: float) -> None:
        self.broker_type = broker_type
        self.currency = currency
        self.cash = cash
        self.best_ba: dict[str, tuple[float | None, float | None, float | None]] = {}
        self.limits: tuple[float | None, float | None] = (None, None)
        self.sent_reqs: list[Any] = []
        self.cancel_mode: str = "sync"  # "sync" | "async" | "filled_race"
        self.trade_statuses: dict[str, BrokerOrderUpdate] = {}
        self.balance_none: bool = False
        self.seq: int = 0


def _make_rig(tmp_path: Path, account_id: str, cash: float):
    tmp_path.mkdir(parents=True, exist_ok=True)
    mgr = AccountManager(db_path=tmp_path / f"{account_id}.db", enable_live_yahoo=False)
    ctx = mgr.get_account(account_id)
    eng = ctx.engine
    p = ctx.db.get_pools()
    p.broker_cash_usd = cash
    p.emergency_cash_usd = 0.0
    p.sgov_parked_usd = 0.0
    ctx.db.save_pools(p, confirm_balance=True)

    ccy = "TWD" if account_id.endswith("_tw_live") or account_id.endswith("_tw_sim") else "USD"
    st = _ScriptedBrokerState(account_id, ccy, cash)
    synthetic = SimpleNamespace(account_type="S" if ccy == "TWD" else "H",
                                broker_id="fixture", account_id="synthetic", signed=True)
    setattr(eng.broker, "_tw_account" if ccy == "TWD" else "_us_account", synthetic)
    eng.broker._api = SimpleNamespace()
    eng.broker._connected = True
    identity = eng.broker.order_account_identity()
    assert identity

    eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]
    eng.broker.supports_live_balance_check = lambda: True  # type: ignore[method-assign]
    eng.broker.list_positions = lambda: []  # type: ignore[method-assign]
    eng.broker.get_price_limits = lambda _sym: st.limits  # type: ignore[method-assign]
    eng.broker.get_best_bid_ask = lambda sym: st.best_ba.get(sym)  # type: ignore[method-assign]

    def _get_balance():
        if st.balance_none:
            return None
        return BrokerAccountBalance(
            currency=st.currency,
            available_cash_usd=st.cash,
            total_cash_usd=st.cash,
            pending_settlement_usd=0.0,
            pending_payable_usd=0.0,
            pending_receivable_usd=0.0,
            settlement_verified=True,
            message="OK",
        )

    def _place(req: Any) -> BrokerOrderResult:
        if st.broker_type in ("shioaji_live", "shioaji_sim") and req.action == "BUY" and req.order_type == "MKT":
            raise AssertionError("SinoPac US API must NEVER receive raw BUY MKT!")
        st.seq += 1
        bid = f"BRK-{st.seq}"
        st.sent_reqs.append(req)
        st.trade_statuses[bid] = BrokerOrderUpdate(
            broker_order_id=bid,
            account_identity=identity,
            trade_date_ymd=eng.get_market_session().et_date_str,
            symbol=req.symbol,
            action=req.action,
            status="submitted",
            order_qty=int(req.quantity),
            filled_qty=0,
            avg_fill_price=None,
            message="submitted",
        )
        return BrokerOrderResult(
            broker_order_id=bid,
            status="submitted",
            fill_price=None,
            notional_usd=0.0,
            fee_usd=0.0,
            message="ok",
        )

    def _cancel(broker_order_id: str, *, verify=None) -> tuple[bool, str]:
        upd = st.trade_statuses.get(broker_order_id)
        if upd is not None:
            if verify and not verify(upd):
                return False, "unverified"
            if st.cancel_mode == "sync":
                upd.status = "cancelled"
                upd.cancel_quantity = upd.order_qty - upd.filled_qty
            elif st.cancel_mode == "filled_race":
                upd.status = "filled"
                upd.filled_qty = upd.order_qty
                upd.avg_fill_price = 100.0
        return True, "cancel requested"

    def _sync(broker_order_ids: list[str], *, force_refresh: bool = False, force: bool = False):
        return {bid: st.trade_statuses[bid] for bid in broker_order_ids if bid in st.trade_statuses}

    eng.broker.get_account_balance = _get_balance  # type: ignore[method-assign]
    eng.broker.place_order = _place  # type: ignore[method-assign]
    eng.broker.cancel_order = _cancel  # type: ignore[method-assign]
    eng.broker.sync_open_orders = _sync  # type: ignore[method-assign]
    return ctx, eng, st


# ------------------------------------------------------------------ 1. Combined Live Total Capital


def test_live_combined_total_capital_helper_derives_tw_plus_us_and_fails_closed():
    gls = {
        "total_net_worth_usd": 4_000.0,
        "total_net_worth_twd": 130_000.0,
        "us_live_net_worth_usd": 907.74,
        "tw_live_net_worth_twd": 100_498.45,
        "degraded": False,
    }

    tw_snap = {"pools": {"total_capital_usd": 100_000.0, "broker_cash_usd": 61_665.0}, "global_live_summary": gls}
    orig_pools = tw_snap["pools"]
    out_tw = _apply_live_combined_total_capital("shioaji_tw_live", tw_snap)
    assert out_tw["pools"]["total_capital_usd"] == 130_000.0
    assert out_tw["pools"]["broker_cash_usd"] == 61_665.0  # local TWD cash untouched!
    assert orig_pools["total_capital_usd"] == 100_000.0  # cached snapshot untouched!

    us_snap = {"pools": {"total_capital_usd": 23_127.0, "broker_cash_usd": 907.74}, "global_live_summary": gls}
    out_us = _apply_live_combined_total_capital("shioaji_live", us_snap)
    assert out_us["pools"]["total_capital_usd"] == 4_000.0
    assert out_us["pools"]["broker_cash_usd"] == 907.74  # local USD cash untouched!

    deg_snap = {
        "pools": {"total_capital_usd": 907.74},
        "global_live_summary": {"total_net_worth_usd": None, "total_net_worth_twd": None, "degraded": True},
    }
    assert _apply_live_combined_total_capital("shioaji_live", deg_snap)["pools"]["total_capital_usd"] == 907.74

    for non_live in ("paper", "paper_tw", "shioaji_sim", "shioaji_tw_sim", "ibkr"):
        sim_snap = {"pools": {"total_capital_usd": 50_000.0}, "global_live_summary": gls}
        assert _apply_live_combined_total_capital(non_live, sim_snap)["pools"]["total_capital_usd"] == 50_000.0


# ------------------------------------------------------------------ 2. US Shioaji Off-Hours BUY & SELL MKT


def test_us_shioaji_offhours_buy_mkt_allowed_and_executes_as_marketable_lmt(tmp_path: Path):
    ctx, eng, st = _make_rig(tmp_path, "shioaji_live", cash=5_000.0)
    us_closed = _session("US", session="after_hours", is_rth=False, can_execute_rth_now=False, next_exec="今晚 22:32")
    us_open = _session("US", session="rth", is_rth=True, can_execute_rth_now=True, next_exec="")
    q_box = {"q": _live_quote("NVDA", 120.0, market="US", is_stale=True)}
    s_box = {"s": us_closed}
    eng.broker.get_quote = lambda _sym: q_box["q"]  # type: ignore[method-assign]
    eng.get_market_session = lambda *_a, **_k: s_box["s"]  # type: ignore[method-assign]

    res = eng.place_spot_order(
        SpotOrderRequest(symbol="NVDA", action="BUY", quantity=10, order_type="MKT", tif="DAY"),
        idempotency_key="us-offhours-mkt-buy-1",
    )
    assert res["queued"] is True
    comp = res["compensation"]
    assert comp["cap_mode"] == "best_open"
    assert comp["order_type"] == "MKT"
    assert comp["slippage_limit_pct"] == 0.25
    assert "最佳價" in comp["reason"]

    s_box["s"] = us_open
    q_box["q"] = _live_quote("NVDA", 127.20, market="US", prev_close=120.0, is_stale=False)
    eng.process_compensation_queue()
    assert len(st.sent_reqs) == 1
    sent = st.sent_reqs[0]
    assert sent.action == "BUY"
    assert sent.order_type == "LMT"
    assert sent.tif == "DAY"
    assert sent.quantity == 10
    assert sent.limit_price == pytest.approx(127.52, abs=0.01)

    ords = ctx.db.list_orders(10)
    assert len(ords) == 1 and ords[0].mkt_reprice_anchor_price == pytest.approx(127.20, abs=0.01)

    with pytest.raises(ValueError, match="永豐美股複委託不支援買進市價單"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="NVDA", action="BUY", quantity=5, order_type="MKT", tif="DAY"),
            idempotency_key="us-rth-mkt-buy-reject",
        )


# ------------------------------------------------------------------ 3. TW Pre-Open Wait, L1 Pricing & Cash Trim


@pytest.mark.parametrize("tif", ["ROD", "IOC"])
def test_tw_preopen_mkt_queues_uses_l1_book_and_trims_qty_on_gap_up(tmp_path: Path, tif):
    ctx, eng, st = _make_rig(tmp_path, "shioaji_tw_live", cash=105_000.0)
    st.limits = (90.0, 110.0)
    tw_preopen = _session(
        "TW", session="pre_market", is_rth=False, can_execute_rth_now=True, is_preopen_auction=True, next_exec="今日 09:00"
    )
    tw_rth = _session("TW", session="rth", is_rth=True, can_execute_rth_now=True, next_exec="")
    q_box = {"q": _live_quote("2317", 100.0, market="TW", is_stale=True)}
    s_box = {"s": tw_preopen}
    eng.broker.get_quote = lambda _sym: q_box["q"]  # type: ignore[method-assign]
    eng.get_market_session = lambda *_a, **_k: s_box["s"]  # type: ignore[method-assign]

    res = eng.place_spot_order(
        SpotOrderRequest(symbol="2317", action="BUY", quantity=1000, order_type="MKT", tif=tif),
        idempotency_key="tw-preopen-mkt-1",
    )
    assert res["queued"] is True
    assert res["wait_code"] == "preopen_wait"
    assert res["compensation"]["cap_mode"] == "best_open"

    eng.process_compensation_queue()
    assert len(st.sent_reqs) == 0

    s_box["s"] = tw_rth
    q_box["q"] = _live_quote("2317", 107.0, market="TW", prev_close=100.0, is_stale=False)
    st.best_ba["2317"] = (106.5, 108.0, 2.0)
    eng.process_compensation_queue()
    if tif == "IOC":
        # A protected IOC still requires a whole lot. Cash only covers odd lots.
        assert not st.sent_reqs
        assert ctx.db.get_compensation_order(res["compensation"]["id"]).tif == "IOC"
        return
    assert len(st.sent_reqs) == 1
    sent = st.sent_reqs[0]
    assert sent.order_type == "LMT"
    assert sent.tif == "ROD"
    assert sent.limit_price == 108.0
    assert 0 < sent.quantity < 1000
    assert sent.quantity * sent.limit_price <= 105_000.0


def test_best_open_buy_never_bypasses_balance_unavailable(tmp_path: Path):
    ctx, eng, st = _make_rig(tmp_path, "shioaji_live", cash=5_000.0)
    us_closed = _session("US", session="after_hours", is_rth=False, can_execute_rth_now=False)
    us_open = _session("US", session="rth", is_rth=True, can_execute_rth_now=True)
    q_box = {"q": _live_quote("AAPL", 200.0, market="US", is_stale=True)}
    s_box = {"s": us_closed}
    eng.broker.get_quote = lambda _sym: q_box["q"]  # type: ignore[method-assign]
    eng.get_market_session = lambda *_a, **_k: s_box["s"]  # type: ignore[method-assign]

    res = eng.place_spot_order(
        SpotOrderRequest(symbol="AAPL", action="BUY", quantity=10, order_type="MKT", tif="DAY"),
        idempotency_key="us-unavail-1",
    )
    assert res["queued"] is True

    s_box["s"] = us_open
    q_box["q"] = _live_quote("AAPL", 205.0, market="US", is_stale=False)
    st.balance_none = True
    eng._invalidate_live_balance_cache()
    eng.process_compensation_queue()
    assert len(st.sent_reqs) == 0
    comp = ctx.db.get_compensation_order(res["compensation"]["id"])
    assert comp is not None and comp.status == "queued"


# ------------------------------------------------------------------ 4. Reprice Loop, Races, Cancel, Kill, EOD Rollover


def _setup_open_best_open_order(
    tmp_path: Path, *, action: str = "BUY", qty: int = 10, open_px: float = 100.0, cash: float = 10_000.0
):
    ctx, eng, st = _make_rig(tmp_path, "shioaji_live", cash=cash)
    if action == "SELL":
        ctx.db.save_manual_position(
            ManualPosition(symbol="MSFT", shares=qty, avg_cost=90.0, total_cost_basis=90.0 * qty)
        )
    us_closed = _session("US", session="after_hours", is_rth=False, can_execute_rth_now=False)
    us_open = _session("US", session="rth", is_rth=True, can_execute_rth_now=True)
    q_box = {"q": _live_quote("MSFT", open_px, market="US", is_stale=True)}
    s_box = {"s": us_closed}
    eng.broker.get_quote = lambda _sym: q_box["q"]  # type: ignore[method-assign]
    eng.get_market_session = lambda *_a, **_k: s_box["s"]  # type: ignore[method-assign]

    q_res = eng.place_spot_order(
        SpotOrderRequest(symbol="MSFT", action=action, quantity=qty, order_type="MKT", tif="DAY"),
        idempotency_key=f"msft-setup-{action}",
    )
    s_box["s"] = us_open
    q_box["q"] = _live_quote("MSFT", open_px, market="US", is_stale=False)
    eng.process_compensation_queue()
    ord0 = ctx.db.list_orders(10)[0]
    ord0.created_at = (datetime.now(timezone.utc) - timedelta(seconds=60)).isoformat()
    ctx.db.save_order(ord0)
    return ctx, st, eng, q_box, s_box, q_res["compensation"]["id"], ord0


def test_best_open_reprice_sync_and_async_cancel_and_partial_fill(tmp_path: Path):
    ctx, st, eng, q_box, _s_box, _cid, ord0 = _setup_open_best_open_order(tmp_path, action="BUY", qty=10, open_px=100.0)
    assert len(st.sent_reqs) == 1
    assert ord0.limit_price == pytest.approx(100.25, abs=0.01)

    st.cancel_mode = "async"
    q_box["q"] = _live_quote("MSFT", 101.0, market="US", is_stale=False)
    evs1 = eng._drive_open_mkt_reprices()
    assert len(st.sent_reqs) == 1
    o_pending = ctx.db.get_order_by_id(ord0.id)
    assert o_pending is not None and o_pending.status == "cancel_pending" and o_pending.mkt_reprice_requested is True

    upd = st.trade_statuses[ord0.broker_order_id]
    upd.status = "cancelled"
    upd.filled_qty = 4
    upd.cancel_quantity = upd.order_qty - upd.filled_qty
    upd.avg_fill_price = 100.20
    eng.sync_broker_orders(periodic=True)
    evs2 = eng._drive_open_mkt_reprices()
    assert any(e.get("event") == "open_mkt_repriced" for e in evs2)
    assert len(st.sent_reqs) == 2
    rp = st.sent_reqs[1]
    assert rp.quantity == 6
    assert rp.order_type == "LMT"
    assert rp.limit_price == pytest.approx(101.50, abs=0.01)

    eng._drive_open_mkt_reprices()
    assert len(st.sent_reqs) == 2
    assert evs1 is not None


def test_best_open_reprice_full_fill_race_sends_zero_duplicate(tmp_path: Path):
    ctx, st, eng, q_box, _s_box, _cid, ord0 = _setup_open_best_open_order(tmp_path, action="BUY", qty=10, open_px=100.0)
    st.cancel_mode = "filled_race"
    q_box["q"] = _live_quote("MSFT", 101.5, market="US", is_stale=False)
    eng._drive_open_mkt_reprices()
    assert len(st.sent_reqs) == 1
    fresh = ctx.db.get_order_by_id(ord0.id)
    assert fresh is not None and fresh.status == "filled"


def test_best_open_reprice_stops_on_user_cancel_and_kill_switch(tmp_path: Path):
    ctx, st, eng, q_box, _s_box, _cid, ord0 = _setup_open_best_open_order(tmp_path, action="SELL", qty=10, open_px=100.0)
    st.cancel_mode = "sync"
    eng.cancel_order_by_id(ord0.id, "user cancelled")
    q_box["q"] = _live_quote("MSFT", 98.0, market="US", is_stale=False)
    eng._drive_open_mkt_reprices()
    assert len(st.sent_reqs) == 1

    ctx2, st2, eng2, q_box2, _s_box2, _cid2, ord2 = _setup_open_best_open_order(
        tmp_path / "ks", action="BUY", qty=10, open_px=100.0
    )
    st2.cancel_mode = "async"
    q_box2["q"] = _live_quote("MSFT", 101.0, market="US", is_stale=False)
    eng2._drive_open_mkt_reprices()
    assert ctx2.db.get_order_by_id(ord2.id).mkt_reprice_requested is True  # type: ignore[union-attr]
    st2.cancel_mode = "sync"
    eng2.emergency_cancel_all_open_orders("kill switch test")
    fresh2 = ctx2.db.get_order_by_id(ord2.id)
    assert fresh2 is not None and fresh2.mkt_reprice_requested is False
    eng2._drive_open_mkt_reprices()
    assert len(st2.sent_reqs) == 1


def test_best_open_eod_rollover_preserves_mkt_best_open_mode(tmp_path: Path):
    ctx, _st, eng, _q_box, _s_box, cid, ord0 = _setup_open_best_open_order(tmp_path, action="BUY", qty=10, open_px=100.0)
    ord0.status = "expired"
    ord0.filled_quantity = 3
    ord0.submitted_et_date = "2026-12-08"
    ord0.effective_et_date = "2026-12-08"
    ctx.db.save_order(ord0)

    ev = eng._on_order_session_expired(ord0)
    assert ev is not None and ev["event"] == "manual_intent_rolled"
    rolled = ctx.db.get_compensation_order(f"{cid}-d1")
    assert rolled is not None
    assert rolled.status == "queued"
    assert rolled.quantity == 7
    assert rolled.order_type == "MKT"
    assert rolled.cap_mode == "best_open"
    assert rolled.max_buy_limit_price is None
    assert rolled.min_sell_floor_price is None
    assert MKT_OPEN_MAX_REPRICES == 4


def test_p1_1_reprice_phase_b_two_orders_never_overwrites_fill_booked_during_first_cancel(tmp_path: Path):
    """Audit P1-1: when cancelling order A in Phase B syncs a fill on order B, Phase B MUST re-read B
    from DB and NEVER overwrite B's filled_quantity or filled status with a stale snapshot."""
    ctx, st, eng, q_box, s_box, _cid1, ord_a = _setup_open_best_open_order(tmp_path, action="BUY", qty=10, open_px=100.0)
    # Queue and open a second best_open order (AAPL) in the same session
    us_closed = _session("US", session="after_hours", is_rth=False, can_execute_rth_now=False, et_date="2026-12-08")
    us_open = _session("US", session="rth", is_rth=True, can_execute_rth_now=True, et_date="2026-12-08")
    quotes_by_sym = {
        "MSFT": _live_quote("MSFT", 100.0, market="US", is_stale=False),
        "AAPL": _live_quote("AAPL", 200.0, market="US", is_stale=False),
    }
    eng.broker.get_quote = lambda sym: quotes_by_sym[sym]  # type: ignore[method-assign]
    s_box["s"] = us_closed
    eng.place_spot_order(
        SpotOrderRequest(symbol="AAPL", action="BUY", quantity=10, order_type="MKT", tif="DAY"),
        idempotency_key="aapl-setup-buy",
    )
    s_box["s"] = us_open
    eng.process_compensation_queue()
    ord_b = next(o for o in ctx.db.list_orders(10) if o.symbol == "AAPL")
    old_ts = (datetime.now(timezone.utc) - timedelta(seconds=60)).isoformat()
    ord_a.created_at = old_ts
    ord_b.created_at = old_ts
    ctx.db.save_order(ord_a)
    ctx.db.save_order(ord_b)

    # Move both prices up so both qualify for Phase B reprice, and make broker report a 4-share partial fill
    # on ord_b during ord_a's cancel sync!
    quotes_by_sym["MSFT"] = _live_quote("MSFT", 101.0, market="US", is_stale=False)
    quotes_by_sym["AAPL"] = _live_quote("AAPL", 202.0, market="US", is_stale=False)
    st.cancel_mode = "async"
    st.trade_statuses[ord_b.broker_order_id].status = "partially_filled"
    st.trade_statuses[ord_b.broker_order_id].filled_qty = 4
    st.trade_statuses[ord_b.broker_order_id].avg_fill_price = 200.40

    eng._drive_open_mkt_reprices()

    fresh_b = ctx.db.get_order_by_id(ord_b.id)
    assert fresh_b is not None
    assert fresh_b.filled_quantity == 4
    pos_b = ctx.db.get_manual_position("AAPL")
    assert pos_b is not None and pos_b.shares == 4
    assert q_box is not None


def test_p1_2_cancelled_awaiting_replacement_stopped_by_user_cancel_kill_and_next_day_bound(tmp_path: Path):
    """Audit P1-2: a `cancelled` order with `mkt_reprice_requested=True, mkt_reprice_done=False` MUST be
    stoppable via `cancel_order_by_id` and `emergency_cancel_all_open_orders`, and MUST roll via
    `_on_order_session_expired` (never silently re-send directly) on a later trading day."""
    # Case A: user cancel on cancelled-awaiting-replacement order
    ctx_a, st_a, eng_a, q_a, _s_a, _cid_a, ord_a = _setup_open_best_open_order(tmp_path / "a", action="BUY", qty=10, open_px=100.0)
    ord_a.status = "cancelled"
    ord_a.mkt_reprice_requested = True
    ord_a.mkt_reprice_done = False
    ctx_a.db.save_order(ord_a)
    res_a = eng_a.cancel_order_by_id(ord_a.id, "stop pending reprice")
    assert res_a["ok"] is True
    assert res_a["cancelled_confirmed"] is True
    fresh_a = ctx_a.db.get_order_by_id(ord_a.id)
    assert fresh_a is not None and fresh_a.user_cancel_requested is True
    assert fresh_a.mkt_reprice_requested is False and fresh_a.mkt_reprice_done is True
    q_a["q"] = _live_quote("MSFT", 101.0, market="US", is_stale=False)
    eng_a._drive_open_mkt_reprices()
    assert len(st_a.sent_reqs) == 1

    # Case B: kill switch sweep disarms already-cancelled order awaiting replacement
    ctx_b, st_b, eng_b, q_b, _s_b, _cid_b, ord_b = _setup_open_best_open_order(tmp_path / "b", action="BUY", qty=10, open_px=100.0)
    ord_b.status = "cancelled"
    ord_b.mkt_reprice_requested = True
    ord_b.mkt_reprice_done = False
    ctx_b.db.save_order(ord_b)
    eng_b.emergency_cancel_all_open_orders("kill switch sweep")
    fresh_b = ctx_b.db.get_order_by_id(ord_b.id)
    assert fresh_b is not None and fresh_b.mkt_reprice_requested is False and fresh_b.mkt_reprice_done is True
    q_b["q"] = _live_quote("MSFT", 101.0, market="US", is_stale=False)
    eng_b._drive_open_mkt_reprices()
    assert len(st_b.sent_reqs) == 1

    # Case C: trading-day bound — Phase A on next day rolls to visible queued `best_open` row instead of direct send!
    ctx_c, st_c, eng_c, q_c, s_c, cid_c, ord_c = _setup_open_best_open_order(tmp_path / "c", action="BUY", qty=10, open_px=100.0)
    ord_c.status = "cancelled"
    ord_c.mkt_reprice_requested = True
    ord_c.mkt_reprice_done = False
    ord_c.submitted_et_date = "2026-12-08"
    ord_c.effective_et_date = "2026-12-08"
    ctx_c.db.save_order(ord_c)
    s_c["s"] = _session("US", session="rth", is_rth=True, can_execute_rth_now=True, et_date="2026-12-09")
    q_c["q"] = _live_quote("MSFT", 101.0, market="US", is_stale=False)
    evs_c = eng_c._drive_open_mkt_reprices()
    assert len(st_c.sent_reqs) == 1  # NO silent direct send!
    assert any(e.get("event") == "manual_intent_rolled" for e in evs_c)
    rolled_c = ctx_c.db.get_compensation_order(f"{cid_c}-d1")
    assert rolled_c is not None and rolled_c.status == "queued" and rolled_c.cap_mode == "best_open"


def test_p2_in_session_us_shioaji_buy_mkt_rejected_with_queue_for_open_and_degraded_fails_closed(tmp_path: Path):
    """Audit P2: in-session US Shioaji BUY MKT is rejected even with `queue_for_open=True`, degraded
    `global_live_summary` fails closed on combined `total_capital_usd`, and sidecar rejects US Buy MKT."""
    ctx, _st, eng, _q_box, _s_box, _cid, _ord0 = _setup_open_best_open_order(tmp_path, action="BUY", qty=5, open_px=100.0)
    with pytest.raises(ValueError, match="不支援買進市價單"):
        eng.place_spot_order(
            SpotOrderRequest(
                symbol="MSFT", action="BUY", quantity=5, order_type="MKT", tif="DAY", queue_for_open=True
            ),
            idempotency_key="us-rth-qfo-reject",
        )

    # Degraded global_live_summary must NOT overwrite stored pools.total_capital_usd
    snap = {
        "pools": {"total_capital_usd": 1234.0},
        "global_live_summary": {
            "degraded": True,
            "total_net_worth_usd": 9999.0,
            "total_net_worth_twd": 324968.0,
        },
    }
    out = _apply_live_combined_total_capital("shioaji_live", dict(snap))
    assert out["pools"]["total_capital_usd"] == 1234.0

    # Defense-in-depth sidecar check: validate_us_order_params rejects Buy MKT, allows Sell MKT & Buy LMT
    import sys
    repo_root = str(Path(__file__).resolve().parents[2])
    if repo_root not in sys.path:
        sys.path.insert(0, repo_root)
    from broker_sidecar import sidecar as sc_mod

    with pytest.raises(sc_mod.RpcError):
        sc_mod.validate_us_order_params(
            {
                "code": "NVDA",
                "action": "Buy",
                "price_type": "MKT",
                "time_in_force": "DAY",
                "price": "0",
                "quantity": 5,
            }
        )
    ok_sell = sc_mod.validate_us_order_params(
        {
            "code": "NVDA",
            "action": "Sell",
            "price_type": "MKT",
            "time_in_force": "DAY",
            "price": "0",
            "quantity": 5,
        }
    )
    assert ok_sell["action"] == "Sell" and ok_sell["price_type"] == "MKT"
    assert ctx is not None
