"""Phase 16: a self-made ETF runs the same strategy bots as an ordinary stock."""

from __future__ import annotations

import json
import re
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any, Optional

import pytest
from fastapi.testclient import TestClient
from pydantic import ValidationError

from backend.brokers.base import BrokerAccountBalance, BrokerOrderResult, BrokerPosition
from backend.database import account_currency
from backend.engine.account_manager import AccountManager
from backend.engine.etf_bot import LegSpec, allocate_rebalancing_sell, plan_basket_buy
from backend.models import (
    BotConfig,
    CreateBotRequest,
    CreateCustomETFRequest,
    CustomETFConstituentInput,
    OrderRecord,
    PreviewBotRequest,
    QueuedCompensationOrder,
    SpotOrderRequest,
    TradeCustomETFRequest,
    UpdateBotRequest,
    UpdateCustomETFRequest,
)
from backend.notifier import format_event_telegram_html
from backend.tests.test_anti_default_guard import StrictLiveBroker
from backend.tests.test_custom_etf import _frozen_session
from backend.tests.test_multi_account import _bind_main_account_manager, _restore_main_account_manager

FRI, MON, TUE = "2026-12-04", "2026-12-07", "2026-12-08"
US3 = {"NVDA": (100.0, 50.0), "AVGO": (50.0, 30.0), "AMD": (20.0, 20.0)}
TW3 = {"2330": (1000.0, 50.0), "2317": (200.0, 30.0), "2303": (50.0, 20.0)}
BARE_USD = re.compile(r"(?<!NT)\$\s?[-+]?\d")


class Rig:
    """One account with one basket ETF, a frozen clock, and a broker whose answer per symbol can be scripted."""

    def __init__(self, tmp_path: Path, acct: str = "paper", basket: Optional[dict] = None, cash: float = 1_000_000.0):
        self.acct, self.is_tw = acct, "tw" in acct
        self.basket = basket or (TW3 if self.is_tw else US3)
        self.am = AccountManager(db_path=tmp_path / "etfbot.db", enable_live_yahoo=False)
        ctx = self.am.get_account(acct)
        self.db, self.eng, self.md = ctx.db, ctx.engine, ctx.market_data
        s = self.db.get_settings()
        s.velocity_guard_enabled = False
        s.enforce_rth_in_paper = True
        self.db.save_settings(s)
        pools = self.db.get_pools()
        pools.broker_cash_usd, pools.skimmed_cash_pool_usd, pools.balance_confirmed = cash, 0.0, True
        self.db.save_pools(pools)
        self.cash0 = cash
        self.live: Any = None
        if not acct.startswith("paper"):
            bal = BrokerAccountBalance(currency=account_currency(acct), available_cash_usd=cash, total_cash_usd=cash)
            self.live = StrictLiveBroker({}, balance=bal)
            self.live.broker_type = acct
            self.live.attach(self.eng)
        self.events: list[dict] = []
        self.eng.on_notify_events = self.events.extend
        self.script: dict[str, str] = {}
        self.sent: list[Any] = []
        real = self.eng.broker.place_order

        def place(req):
            self.sent.append(req)
            mode = self.script.get(req.symbol)
            if mode:
                return BrokerOrderResult(
                    broker_order_id="", status=mode, fill_price=None, notional_usd=0.0, fee_usd=0.0,
                    message="漲停無法成交" if mode == "rejected" else "連線逾時",
                )
            return real(req)

        self.eng.broker.place_order = place
        self.at("rth", MON)
        for sym, (px, _w) in self.basket.items():
            self.price(sym, px)
        self.etf = self.make_etf("TWBASKET" if self.is_tw else "USBASKET")

    def make_etf(self, ticker: str) -> dict:
        return self.eng.create_custom_etf(
            CreateCustomETFRequest(
                name="測試籃子", ticker=ticker,
                constituents=[CustomETFConstituentInput(symbol=s, target_weight_pct=w) for s, (_p, w) in self.basket.items()],
            )
        )

    def price(self, sym: str, px: float) -> None:
        if self.live is not None:
            self.live._quotes[sym] = px
        else:
            self.md.set_override(sym, px)

    def scale(self, k: float) -> None:
        """Move every constituent together, so NAV = 100 x k."""
        for s, (px, _w) in self.basket.items():
            self.price(s, round(px * k, 2))

    def at(self, session: str, day: str) -> None:
        self.eng.get_market_session = lambda *_a, **_k: _frozen_session(session, day)

    def req(self, **kw) -> CreateBotRequest:
        base: dict[str, Any] = dict(
            custom_etf_id=self.etf["id"], anchor_mode="deep_dip", budget_usd=600_000.0 if self.is_tw else 60_000.0,
            tranche_weights=[25, 31, 44], buy_drops_pct=[0, 10, 20], tp1_pct=20.0, tp2_pct=30.0, trailing_stop_pct=10.0,
            skim_ratio_pct=70.0, immediate_first_tranche=True, reference_high=100.0,
        )
        return CreateBotRequest(**{**base, **kw})

    def bot(self, bot_id: str) -> BotConfig:
        b = self.db.get_bot(bot_id)
        assert b is not None
        return b

    def tick(self) -> list[dict]:
        """One monitor tick, in the same order as `main.py`."""
        evs = self.eng.process_compensation_queue() + self.eng.evaluate_all_bots()
        assert self.eng.get_last_eval_stage_errors() == []
        self.events += evs
        return evs

    def fill_open(self, price: Optional[float] = None) -> None:
        for o in self.db.list_open_orders():
            upd = self.live.order_updates[o.broker_order_id]
            upd.status, upd.filled_qty = "filled", o.quantity
            upd.avg_fill_price = price or self.live._quotes[o.symbol]
        self.events += self.eng.sync_broker_orders()

    def due_now(self) -> None:
        """Let every queued refill's retry time arrive."""
        past = (datetime.now(timezone.utc) - timedelta(seconds=1)).isoformat()
        for c in self.gaps():
            c.next_retry_at = past
            self.db.save_compensation_order(c)

    def gaps(self) -> list[QueuedCompensationOrder]:
        return [c for c in self.db.list_compensation_orders(status="queued") if c.is_gap_fill]

    def shares(self, bot_id: str) -> dict[str, int]:
        return {c.symbol: c.shares for c in self.bot(bot_id).etf_constituents}

    def assert_cash_conserved(self) -> None:
        """Every cent that left or entered the two cash pools is explained by a filled order."""
        pools = self.db.get_pools()
        flow = sum(
            (-(o.notional_usd + o.booked_fee_usd) if o.action == "BUY" else o.notional_usd - o.booked_fee_usd)
            for o in self.db.list_orders(limit=500)
            if o.filled_quantity
        )
        assert pools.broker_cash_usd + pools.skimmed_cash_pool_usd == pytest.approx(self.cash0 + flow, abs=0.05)


@pytest.fixture
def rig(tmp_path: Path) -> Rig:
    return Rig(tmp_path)


# ---------- Pure allocation math ----------


def test_plan_never_overspends_and_keeps_every_leg_at_trigger_time():
    specs = [LegSpec("A", "", 0.5, 100, 100), LegSpec("B", "", 0.3, 10, 10), LegSpec("C", "", 0.2, 260, 260)]
    strict = {l.symbol: l.planned_shares for l in plan_basket_buy(1000, specs, 0.001, 0.01)}
    assert strict == {"A": 4, "B": 29, "C": 0}  # C's 200 cannot buy a 260 share
    kept = plan_basket_buy(1000, specs, 0.001, 0.01, keep_every_leg=True)
    assert all(l.planned_shares >= 1 for l in kept) and sum(l.est_cost_usd for l in kept) <= 1000
    tiny = plan_basket_buy(300, specs, 0.001, 0.01, keep_every_leg=True)  # 100+10+260 can never fit
    assert sum(l.est_cost_usd for l in tiny) <= 300


@pytest.mark.parametrize("ratio", [5.0, 33.3, 50.0, 80.0])
def test_rebalancing_sell_moves_every_weight_toward_target(ratio: float):
    rows = [("A", 200, 200, 150.0, 50.0), ("B", 300, 300, 30.0, 30.0), ("C", 400, 400, 20.0, 20.0)]
    total = sum(h * p for _, h, _, p, _ in rows)
    sell = allocate_rebalancing_sell(rows, ratio)
    sold = sum(sell.get(s, 0) * p for s, _, _, p, _ in rows)
    assert sold == pytest.approx(total * ratio / 100, abs=150)  # within one share of the most expensive leg
    assert all(0 <= sell.get(s, 0) <= h for s, h, *_ in rows)
    left = {s: (h - sell.get(s, 0)) * p for s, h, _, p, _ in rows}

    def drift(v: dict[str, float]) -> float:
        return sum(abs(v[s] / sum(v.values()) * 100 - w) for s, _, _, _, w in rows)

    assert drift(left) < drift({s: h * p for s, h, _, p, _ in rows})


def test_rebalancing_sell_edges():
    # A dropped constituent (0%) goes first, before any overweight one
    rows = [("OLD", 10, 10, 100.0, 0.0), ("A", 90, 90, 100.0, 60.0), ("B", 10, 10, 100.0, 40.0)]
    assert allocate_rebalancing_sell(rows, 9.0) == {"OLD": 10}
    # Shares locked in other orders are never sold; the rest makes up for them
    locked = allocate_rebalancing_sell([("A", 100, 0, 10.0, 10.0), ("B", 100, 100, 10.0, 90.0)], 30.0)
    assert locked == {"B": 60}
    # A partial take-profit never closes a tiny position, a full exit always does
    assert sum(allocate_rebalancing_sell([("A", 1, 1, 10.0, 50.0), ("B", 1, 1, 10.0, 50.0)], 95.0).values()) < 2
    assert allocate_rebalancing_sell([("A", 1, 1, 10.0, 50.0), ("B", 2, 2, 10.0, 50.0)], 100.0) == {"A": 1, "B": 2}
    assert sum(allocate_rebalancing_sell([("A", 1, 1, 10.0, 50.0), ("B", 2, 2, 10.0, 50.0)], 5.0).values()) == 1
    assert allocate_rebalancing_sell([], 50.0) == {}


# ---------- A1: every batch must afford at least 1 share of every constituent ----------


@pytest.mark.parametrize("acct", ["paper", "paper_tw"])
def test_min_budget_is_exact_enough_and_strictly_enforced(tmp_path: Path, acct: str):
    rig = Rig(tmp_path, acct)
    cur = "NT$" if rig.is_tw else "$"

    def preview(budget: float) -> dict:
        return rig.eng.preview_bot(
            PreviewBotRequest(
                custom_etf_id=rig.etf["id"], budget_usd=budget, tranche_weights=[25, 31, 44], buy_drops_pct=[0, 10, 20],
                reference_high=100.0,
            )
        )

    low = preview(1_000.0 if rig.is_tw else 300.0)
    assert low["budget_sufficient"] is False and low["is_custom_etf"] and low["budget_shortfalls"]
    need = low["min_budget_usd"]
    # Tightest leg by hand: batch 1 (25%) x 50% weight of the 1000 / 100 share
    assert need == pytest.approx((1000 if rig.is_tw else 100) / 0.125, rel=0.05)
    assert need % (100 if rig.is_tw else 10) == 0
    assert f"{cur}{need:,.0f}" in low["untradable_reason"]

    ok = preview(need)
    assert ok["budget_sufficient"] is True and ok["untradable_reason"] == "" and ok["min_budget_usd"] == need
    assert all(l["planned_shares"] >= 1 for t in ok["tranches"] for l in t["etf_legs"])
    assert all(sum(l["est_cost_usd"] for l in t["etf_legs"]) <= t["allocated_usd"] for t in ok["tranches"])
    assert preview(need * 0.95)["budget_sufficient"] is False  # the suggestion is not padded by more than ~5%

    with pytest.raises(ValueError, match=re.escape(f"建議最低總預算 {cur}{need:,.0f}")) as exc:
        rig.eng.create_bot(rig.req(budget_usd=need * 0.9))
    assert not rig.is_tw or not BARE_USD.search(str(exc.value))
    assert rig.db.list_bots() == [] and rig.sent == []

    bot = rig.eng.create_bot(rig.req(budget_usd=need))
    assert bot.symbol == rig.etf["ticker"] and all(v >= 1 for v in rig.shares(bot.id).values())


def test_later_batch_alone_can_fail_the_check(rig: Rig):
    with pytest.raises(ValueError, match="第 3 批"):
        rig.eng.create_bot(rig.req(budget_usd=2_000.0, tranche_weights=[60, 38, 2]))


def test_update_budget_is_checked_before_anything_changes(rig: Rig):
    bot = rig.eng.create_bot(rig.req())
    with pytest.raises(ValueError, match="建議最低總預算"):
        rig.eng.update_bot(bot.id, UpdateBotRequest(budget_usd=400.0, buy_paused=True, name="改名"))
    same = rig.bot(bot.id)
    assert (same.budget_usd, same.buy_paused, same.name) == (60_000.0, False, bot.name)
    up = rig.eng.update_bot(bot.id, UpdateBotRequest(budget_usd=120_000.0))
    assert up.tranches[0].allocated_usd == 15_000.0  # already bought: untouched
    assert up.tranches[1].allocated_usd == pytest.approx(37_200.0)
    assert up.tranches[1].planned_shares > bot.tranches[1].planned_shares * 1.9


def test_request_models_and_foreign_etf(tmp_path: Path):
    with pytest.raises(ValidationError):
        CreateBotRequest(budget_usd=5000)  # neither a symbol nor an ETF
    with pytest.raises(ValidationError):
        PreviewBotRequest(budget_usd=5000)
    assert CreateBotRequest(custom_etf_id="x", budget_usd=5000).symbol == ""
    rig = Rig(tmp_path)
    other = rig.am.get_account("paper_tw").engine
    with pytest.raises(ValueError, match="不可跨帳號"):
        other.create_bot(rig.req())
    with pytest.raises(ValueError, match="不可跨帳號"):
        other.preview_bot(PreviewBotRequest(custom_etf_id=rig.etf["id"], budget_usd=5000))


# ---------- Looks and trades like an ordinary stock ----------


def test_full_cycle_buys_rebalances_trails_skims_and_restarts(rig: Rig):
    bot = rig.eng.create_bot(rig.req())
    b = rig.bot(bot.id)
    assert b.tranches[0].status == "filled" and b.t1_anchor_price == 100.0
    assert [t.trigger_price for t in b.tranches] == [100.0, 90.0, 80.0]
    assert b.total_shares == sum(rig.shares(bot.id).values()) > 0
    first = rig.shares(bot.id)
    assert first == {"NVDA": 74, "AVGO": 89, "AMD": 149}  # 15,000 x 50/30/20% with 0.3% slippage and fees
    assert rig.tick() == []  # no double buy

    rig.scale(0.9)
    rig.tick()
    assert rig.bot(bot.id).tranches[1].status == "filled" and rig.bot(bot.id).tranches[2].status == "waiting"
    before = rig.shares(bot.id)
    assert len(rig.sent) == 6 and all(before[s] > first[s] for s in first)

    # Diverge: NVDA runs, AMD lags. Basket return passes +20% -> TP1 sells NVDA first and never buys
    rig.price("NVDA", 170.0)
    rig.price("AVGO", 50.0)
    rig.price("AMD", 19.0)
    rig.sent.clear()
    rig.tick()
    assert rig.sent and {r.action for r in rig.sent} == {"SELL"}
    sold = {r.symbol: r.quantity for r in rig.sent}
    # Excess over the target in the remaining basket: NVDA carries almost all of it, far above its 65% share of value
    assert sold["NVDA"] * 170 > 0.85 * sum(q * {"NVDA": 170, "AVGO": 50, "AMD": 19}[s] for s, q in sold.items())
    after = rig.shares(bot.id)
    px = {"NVDA": 170.0, "AVGO": 50.0, "AMD": 19.0}

    def drift(h: dict[str, int]) -> float:
        tot = sum(h[s] * px[s] for s in h)
        return sum(abs(h[s] * px[s] / tot * 100 - w) for s, (_p, w) in US3.items())

    assert drift(after) < drift(before)
    sold_value = sum((before[s] - after[s]) * px[s] for s in px)
    assert sold_value == pytest.approx(0.333 * sum(before[s] * px[s] for s in px), rel=0.02)
    b = rig.bot(bot.id)
    assert b.tp_tiers[0].status == "filled" and "再平衡" in b.tp_tiers[0].label and not b.trailing_armed
    pools = rig.db.get_pools()
    assert pools.skimmed_cash_pool_usd == pytest.approx(0.7 * b.realized_profit_usd, abs=0.02) and b.realized_profit_usd > 0
    rig.assert_cash_conserved()

    # TP2 sells half of what TP1 left (one third of the original), then the trailing stop arms
    rig.price("AVGO", 95.0)
    rig.price("AMD", 40.0)
    value = sum(rig.shares(bot.id)[s] * p for s, p in {"NVDA": 170.0, "AVGO": 95.0, "AMD": 40.0}.items())
    rig.sent.clear()
    rig.tick()
    assert {r.action for r in rig.sent} == {"SELL"}
    b = rig.bot(bot.id)
    assert b.tp_tiers[1].status == "filled" and b.trailing_armed and b.status == "trailing"
    left = sum(rig.shares(bot.id)[s] * p for s, p in {"NVDA": 170.0, "AVGO": 95.0, "AMD": 40.0}.items())
    assert left == pytest.approx(value / 2, rel=0.03)

    high = b.trailing_high_price
    for s, p in {"NVDA": 170.0, "AVGO": 95.0, "AMD": 40.0}.items():
        rig.price(s, round(p * 0.92, 2))
    rig.sent.clear()
    assert rig.tick() == [] and rig.sent == []  # -8% is inside the 10% trail
    for s, p in {"NVDA": 170.0, "AVGO": 95.0, "AMD": 40.0}.items():
        rig.price(s, round(p * 0.895, 2))
    rig.tick()
    b = rig.bot(bot.id)
    assert b.total_shares == 0 and b.cycle_count == 2 and b.status == "monitoring" and not b.trailing_armed
    assert set(rig.shares(bot.id).values()) == {0} and b.total_cost_basis == 0.0 and b.avg_cost == 0.0
    assert b.reference_high < high and b.anchor_mode == "swing_high"
    assert all(t.status == "waiting" and t.filled_shares == 0 and t.etf_fired_date is None for t in b.tranches)
    assert all(l.planned_shares >= 1 for t in b.tranches for l in t.etf_legs)
    pools = rig.db.get_pools()
    assert pools.skimmed_cash_pool_usd == pytest.approx(b.skimmed_profit_usd, abs=0.01)
    assert pools.skimmed_cash_pool_usd == pytest.approx(0.7 * b.realized_profit_usd, abs=0.05)
    rig.assert_cash_conserved()

    # The new cycle waits for a fresh dip from the exit price, then really trades again
    rig.sent.clear()
    assert rig.tick() == [] and rig.sent == []
    k = b.tranches[0].trigger_price / b.reference_high * 0.895 * 0.999
    for s, p in {"NVDA": 170.0, "AVGO": 95.0, "AMD": 40.0}.items():
        rig.price(s, round(p * k, 2))
    rig.tick()
    assert rig.bot(bot.id).tranches[0].status == "filled" and {r.action for r in rig.sent} == {"BUY"}
    rig.assert_cash_conserved()


def test_chart_lines_match_the_real_trigger(rig: Rig):
    """avg cost x (1 + TP1%) on the NAV chart is exactly where the engine sells, even after the basket diverged."""
    bot = rig.eng.create_bot(rig.req())
    rig.price("NVDA", 125.0)
    rig.price("AMD", 17.0)

    def row() -> dict:
        return next(x for x in rig.eng.get_dashboard_snapshot()["bots"] if x["id"] == bot.id)

    r = row()
    nav_return = (r["current_price"] / r["avg_cost"] - 1) * 100
    assert nav_return == pytest.approx(r["unrealized_pnl_pct"], abs=0.02)
    assert r["tp_tiers"][0]["target_price"] == pytest.approx(r["avg_cost"] * 1.2, abs=0.011)
    rig.sent.clear()
    k = r["tp_tiers"][0]["target_price"] / r["current_price"]
    for s, p in {"NVDA": 125.0, "AVGO": 50.0, "AMD": 17.0}.items():
        rig.price(s, p * k * 0.997)
    rig.tick()
    assert rig.sent == []
    for s, p in {"NVDA": 125.0, "AVGO": 50.0, "AMD": 17.0}.items():
        rig.price(s, p * k * 1.003)
    rig.tick()
    assert rig.sent and {x.action for x in rig.sent} == {"SELL"}


def test_skim_uses_net_basket_profit_not_winners_only(tmp_path: Path):
    rig = Rig(tmp_path, basket={"NVDA": (100.0, 50.0), "AVGO": (100.0, 50.0)})
    bot = rig.eng.create_bot(rig.req(tp1_pct=2.0, tp2_pct=4.0, skim_ratio_pct=100.0))
    rig.price("NVDA", 180.0)
    rig.price("AVGO", 40.0)  # net about +10%: selling everything realizes a big winner and a big loser
    rig.eng.place_manual_bot_order(bot.id, "SELL", None, "etf-net-skim-1")
    b = rig.bot(bot.id)
    assert b.total_shares == 0
    winner = next(o for o in rig.db.list_orders() if o.symbol == "NVDA" and o.action == "SELL")
    assert winner.booked_realized_profit_usd > b.realized_profit_usd * 4
    assert rig.db.get_pools().skimmed_cash_pool_usd == pytest.approx(b.realized_profit_usd, abs=0.02)
    rig.assert_cash_conserved()


def test_core_dca_bot_only_accumulates(rig: Rig):
    bot = rig.eng.create_bot(rig.req(strategy_type="core_dca"))
    rig.scale(1.6)
    rig.sent.clear()
    rig.tick()
    assert rig.sent == [] and bot.tp_tiers == []
    snap = rig.eng.get_dashboard_snapshot()
    assert snap["bots"][0]["unrealized_pnl_pct"] == pytest.approx(60, abs=1)


def test_nothing_rests_at_the_broker_near_a_trigger(rig: Rig):
    bot = rig.eng.create_bot(rig.req())
    rig.sent.clear()
    rig.scale(0.904)  # 0.4% above B2: an ordinary stock would stage a limit order here
    assert rig.tick() == [] and rig.sent == []
    assert rig.bot(bot.id).tranches[1].status == "waiting"


# ---------- A3: completely separate books ----------


def test_books_are_separate_and_reconcile_to_zero(tmp_path: Path):
    rig = Rig(tmp_path, "shioaji_live")
    etf_bot = rig.eng.create_bot(rig.req())
    rig.fill_open()
    stock_bot = rig.eng.create_bot(
        CreateBotRequest(symbol="NVDA", budget_usd=4_000.0, reference_high=100.0, immediate_first_tranche=True)
    )
    rig.eng.trade_custom_etf(rig.etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=5_000.0), idempotency_key="sep-etf-1")
    rig.eng.place_spot_order(
        SpotOrderRequest(symbol="NVDA", action="BUY", quantity=7, limit_price=101.0), idempotency_key="sep-spot-1"
    )
    rig.fill_open()

    def book() -> dict[str, int]:
        out: dict[str, int] = {}
        for o in rig.db.list_orders(limit=500):
            out[o.symbol] = out.get(o.symbol, 0) + (o.filled_quantity if o.action == "BUY" else -o.filled_quantity)
        return out

    def reconcile() -> list[dict]:
        rig.live.positions = [
            BrokerPosition(symbol=s, quantity=q) for s, q in book().items() if q
        ]
        return rig.eng.reconcile_positions()["mismatches"]

    assert reconcile() == []
    etf_held = {c.symbol: c.shares for c in rig.db.get_custom_etf(rig.etf["id"]).constituents}
    stock_held, spot_held = rig.bot(stock_bot.id).total_shares, rig.db.get_manual_position("NVDA").shares
    assert min(etf_held.values()) > 0 and stock_held > 0 and spot_held == 7
    nvda = rig.shares(etf_bot.id)["NVDA"] + etf_held["NVDA"] + stock_held + spot_held
    assert book()["NVDA"] == nvda

    # Net worth counts every share once, in both the dashboard and the account list
    snap = rig.eng.get_dashboard_snapshot()
    market = sum(q * rig.live._quotes[s] for s, q in book().items())
    s = snap["summary"]
    pools = rig.db.get_pools()
    assert s["total_net_worth_usd"] == pytest.approx(
        market + pools.broker_cash_usd + pools.skimmed_cash_pool_usd + pools.emergency_cash_usd + pools.sgov_parked_usd, abs=0.1
    )
    acct = rig.am._estimate_account_valuation(
        rig.am.get_account("shioaji_live"), rig.db.list_bots(), rig.db.list_manual_positions(), rig.db.list_custom_etfs(), pools
    )
    rig.live.get_cached_quote_with_age = lambda sym: (rig.live.get_quote(sym), 1.0)
    acct = rig.am._estimate_account_valuation(
        rig.am.get_account("shioaji_live"), rig.db.list_bots(), rig.db.list_manual_positions(), rig.db.list_custom_etfs(), pools
    )
    assert acct[0] == pytest.approx(market, abs=0.1) and acct[2] is False

    # Closing the ETF bot leaves the other three books alone; then selling the manual ETF leaves the bots alone
    rig.eng.place_manual_bot_order(etf_bot.id, "SELL", None, "sep-close-1")
    rig.fill_open()
    assert rig.bot(etf_bot.id).total_shares == 0
    assert {c.symbol: c.shares for c in rig.db.get_custom_etf(rig.etf["id"]).constituents} == etf_held
    assert rig.bot(stock_bot.id).total_shares == stock_held and rig.db.get_manual_position("NVDA").shares == spot_held
    assert reconcile() == []
    rig.eng.trade_custom_etf(rig.etf["id"], TradeCustomETFRequest(action="SELL", sell_ratio_pct=100.0), idempotency_key="sep-etf-2")
    rig.fill_open()
    assert rig.bot(stock_bot.id).total_shares == stock_held and reconcile() == []
    rig.assert_cash_conserved()


def test_dashboard_categories_never_double_count(rig: Rig):
    rig.eng.create_bot(rig.req())
    rig.eng.trade_custom_etf(rig.etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=5_000.0), idempotency_key="dash-etf-1")
    snap = rig.eng.get_dashboard_snapshot()
    s, b = snap["summary"], snap["bots"][0]
    per_row = sum(c["market_value_usd"] for c in b["etf_constituents"])
    assert b["market_value_usd"] == pytest.approx(per_row, abs=0.01) and b["custom_etf_id"] == rig.etf["id"]
    assert sum(c["actual_weight_pct"] for c in b["etf_constituents"]) == pytest.approx(100, abs=0.1)
    assert s["bot_holdings_value_usd"] == b["market_value_usd"] == s["wide_grid_market_value_usd"]
    assert s["custom_etfs_market_value_usd"] == snap["custom_etfs"][0]["market_value_usd"] < b["market_value_usd"]


def test_low_request_subscriptions_use_constituents_never_the_fake_ticker(tmp_path: Path):
    rig = Rig(tmp_path, "shioaji_live")
    rig.eng.create_bot(rig.req(immediate_first_tranche=False))
    asked: dict[str, set] = {"sub": set(), "prio": set(), "pre": set(), "quote": set()}
    rig.live.sync_subscriptions = lambda syms, priority_symbols=None: asked["sub"].update(syms) or asked["prio"].update(priority_symbols or ())
    rig.live.prefetch_quotes = lambda syms: asked["pre"].update(syms)
    real = rig.live.get_quote
    rig.live.get_quote = lambda s: asked["quote"].add(s) or real(s)
    rig.tick()
    rig.eng.get_dashboard_snapshot()
    rig.eng.refresh_held_valuation_quotes_unlocked(force=True)
    assert set(US3) <= asked["sub"] and set(US3) <= asked["prio"] and set(US3) <= asked["pre"]
    assert all("USBASKET" not in v for v in asked.values())


# ---------- A4: same-day refill of failed constituents ----------


def test_rejected_constituent_is_refilled_the_same_day(rig: Rig):
    rig.script["AVGO"] = "rejected"
    bot = rig.eng.create_bot(rig.req())
    b = rig.bot(bot.id)
    held = rig.shares(bot.id)
    assert held["NVDA"] > 0 and held["AMD"] > 0 and held["AVGO"] == 0  # the rest of the basket is booked
    assert b.tranches[0].status == "submitted" and not b.is_paused and b.consecutive_rejects == 0
    gap = rig.gaps()[0]
    assert len(rig.gaps()) == 1 and gap.symbol == "AVGO" and gap.target_et_date == MON and gap.next_retry_at

    n = len(rig.sent)
    rig.tick()
    assert len(rig.sent) == n  # cooling down
    rig.due_now()
    rig.tick()
    assert len(rig.sent) == n + 1 and rig.gaps()[0].id == gap.id and rig.gaps()[0].retry_count == 2  # same row, longer wait
    rig.script.clear()
    rig.due_now()
    rig.tick()
    b = rig.bot(bot.id)
    assert b.tranches[0].status == "filled" and rig.gaps() == []
    assert rig.shares(bot.id)["AVGO"] == next(l.planned_shares for l in b.tranches[0].etf_legs if l.symbol == "AVGO") == 89
    n = len(rig.sent)
    rig.due_now()
    rig.tick()
    assert len(rig.sent) == n
    rig.assert_cash_conserved()


def test_gap_rests_at_cap_and_missing_leg_carries_over_to_next_day(rig: Rig):
    """Wave 2 (A8): a missing constituent is never dropped at the end of the day and never cancelled by a gap —
    it is sent with its cap (fire-time price +2%) and simply rests there, carrying over until it fills."""
    rig.script["AVGO"] = "rejected"
    bot = rig.eng.create_bot(rig.req())
    rig.script.clear()
    rig.price("AVGO", 53.0)  # +6%, beyond the 2% cap
    rig.due_now()
    n = len(rig.sent)
    rig.tick()
    avgo = [r for r in rig.sent[n:] if r.symbol == "AVGO"]
    assert len(avgo) == 1 and avgo[0].action == "BUY" and avgo[0].limit_price == 51.0  # rests AT the cap
    assert rig.shares(bot.id)["AVGO"] == 0

    rig.at("rth", TUE)  # next day: nothing expires, nothing is marked "filled" with a hole in it
    evs = rig.tick()
    assert not any(e.get("event") == "etf_gap_expired" for e in evs)
    assert rig.bot(bot.id).tranches[0].status != "filled"
    rig.price("AVGO", 50.0)  # back under the cap -> the resting leg fills
    rig.tick()
    b = rig.bot(bot.id)
    assert rig.shares(bot.id)["AVGO"] > 0 and b.tranches[0].status == "filled"
    rig.assert_cash_conserved()


def test_unknown_is_locked_for_review_and_never_resent(rig: Rig):
    rig.script["AVGO"] = "unknown"
    bot = rig.eng.create_bot(rig.req())
    order = rig.db.list_needs_review_orders(bot.id)[0]
    assert order.symbol == "AVGO" and rig.bot(bot.id).tranches[0].status == "unknown"
    assert any(e.get("event") == "order_unknown" for e in rig.events)
    rig.script.clear()
    for _ in range(4):
        rig.due_now()
        rig.tick()
    assert [r.symbol for r in rig.sent].count("AVGO") == 1
    assert rig.shares(bot.id)["AMD"] == 0  # the entire basket waits for reconciliation
    rig.at("rth", TUE)
    rig.tick()
    assert [r.symbol for r in rig.sent].count("AVGO") == 1 and rig.bot(bot.id).tranches[0].status == "unknown"

    marked = rig.eng.resolve_review_order(order.id, "mark_filled", fill_price=50.0)  # human confirms it did fill
    b = rig.bot(bot.id)
    assert rig.shares(bot.id)["AVGO"] == 89 and rig.shares(bot.id)["AMD"] == 0
    rig.assert_cash_conserved()
    rig.eng.reverse_manual_fill(order.id, expected_revision=marked["order"]["review_revision"])
    b = rig.bot(bot.id)
    assert rig.shares(bot.id)["AVGO"] == 0 and b.tranches[0].status == "unknown"
    assert b.total_shares == sum(rig.shares(bot.id).values())
    rig.assert_cash_conserved()


def test_unknown_confirmed_by_broker_list_binds_automatically(tmp_path: Path):
    rig = Rig(tmp_path, "shioaji_live")
    rig.script["AVGO"] = "unknown"
    bot = rig.eng.create_bot(rig.req())
    rig.fill_open()
    lost = rig.db.list_needs_review_orders(bot.id)[0]
    req = next(r for r in rig.sent if r.symbol == "AVGO")
    rig.script.clear()
    real = rig.live.__class__.place_order(rig.live, req)  # it had in fact reached the exchange
    upd = rig.live.order_updates[real.broker_order_id]
    upd.status, upd.filled_qty, upd.avg_fill_price, upd.limit_price = "filled", req.quantity, 50.0, req.limit_price
    upd.trade_date_ymd = MON
    rig.live.list_all_trades = lambda: list(rig.live.order_updates.values())
    rig.tick()
    assert rig.db.get_order_by_id(lost.id).status == "filled" and rig.shares(bot.id)["AVGO"] == 89
    rig.due_now()
    rig.tick()  # AMD was only postponed while the broker was unclear
    rig.fill_open()
    assert [r.symbol for r in rig.sent].count("AVGO") == 1
    assert rig.bot(bot.id).tranches[0].status == "filled"


def test_buy_paused_stops_buys_but_keeps_take_profit_and_sell_refills(tmp_path: Path):
    rig = Rig(tmp_path, "shioaji_live")
    bot = rig.eng.create_bot(rig.req())
    rig.fill_open()
    rig.script["AMD"] = "rejected"
    rig.scale(0.9)
    rig.tick()  # B2: NVDA and AVGO resting, AMD waiting for a refill
    assert len(rig.db.list_open_orders()) == 2 and len(rig.gaps()) == 1
    rig.script.clear()
    rig.eng.update_bot(bot.id, UpdateBotRequest(buy_paused=True))
    assert rig.db.list_open_orders() == [] and rig.gaps() == []
    n = len(rig.sent)
    rig.tick()
    rig.scale(0.7)
    rig.tick()
    assert len(rig.sent) == n and rig.bot(bot.id).buy_paused

    rig.script["NVDA"] = "rejected"
    rig.scale(1.25)
    rig.tick()
    assert [r.action for r in rig.sent[n:]] and {r.action for r in rig.sent[n:]} == {"SELL"}
    assert [g.symbol for g in rig.gaps()] == ["NVDA"] and rig.gaps()[0].action == "SELL"
    rig.script.clear()
    rig.due_now()
    rig.tick()
    rig.fill_open()
    assert rig.bot(bot.id).tp_tiers[0].status == "filled" and rig.gaps() == []

    # Resuming buys only continues the interrupted batch if its NAV line is hit again
    rig.eng.update_bot(bot.id, UpdateBotRequest(buy_paused=False))
    n = len(rig.sent)
    rig.scale(1.1)
    rig.tick()
    assert len(rig.sent) == n
    rig.scale(0.89)
    rig.tick()
    assert {r.action for r in rig.sent[n:]} == {"BUY"}


def test_user_cancel_locks_for_the_day_but_external_cancel_is_replaced(tmp_path: Path):
    rig = Rig(tmp_path, "shioaji_live")
    # This test needs a second trigger while the first basket is still on user hold.
    bot = rig.eng.create_bot(rig.req(anchor_mode="swing_high"))
    by_sym = {o.symbol: o for o in rig.db.list_open_orders()}
    res = rig.eng.cancel_order_by_id(by_sym["AVGO"].id)
    assert "不會自動重掛" in res["message"]
    update = rig.live.order_updates[by_sym["AMD"].broker_order_id]  # from the SinoPac app
    update.status, update.cancel_quantity = "cancelled", update.order_qty - update.filled_qty
    n = len(rig.sent)
    for _ in range(3):
        rig.tick()
    assert [r.symbol for r in rig.sent[n:]] == ["AMD"]
    rig.fill_open()
    for _ in range(2):
        rig.tick()
    assert [r.symbol for r in rig.sent[n:]] == ["AMD"] and rig.shares(bot.id)["AVGO"] == 0

    # Cancelling a queued refill sticks as well
    rig.script["NVDA"] = "rejected"
    rig.scale(0.9)
    rig.tick()
    rig.fill_open()
    gap = rig.gaps()[0]
    assert "不會自動重排" in rig.eng.cancel_compensation_order(gap.id).resolution_note
    rig.script.clear()
    n = len(rig.sent)
    for _ in range(3):
        rig.tick()
    assert len(rig.sent) == n and rig.gaps() == []
    rig.eng.toggle_bot_pause(bot.id, True)
    rig.eng.toggle_bot_pause(bot.id, False)  # releases the working-order hold, never the cancelled refill
    rig.tick()
    rig.tick()
    assert [r.symbol for r in rig.sent[n:]] == ["AVGO"]
    assert not rig.gaps()


def test_kill_switch_stops_everything_and_refills_need_a_fresh_trigger(tmp_path: Path):
    rig = Rig(tmp_path, "shioaji_live")
    bot = rig.eng.create_bot(rig.req())
    assert len(rig.db.list_open_orders()) == 3
    rig.eng.set_emergency_kill_latch(True)
    rig.db.set_kill_switch_only(True)
    rig.eng.emergency_cancel_all_open_orders("急停")
    assert rig.db.list_open_orders() == []
    n = len(rig.sent)
    rig.scale(0.8)
    rig.tick()
    assert len(rig.sent) == n and rig.gaps() == []
    rig.scale(1.05)
    rig.eng.release_kill_switch_atomic()
    rig.tick()
    assert len(rig.sent) == n  # NAV is above the line: no surprise buy
    rig.scale(1.0)
    rig.tick()
    assert len(rig.sent) == n + 3 and rig.bot(bot.id).tranches[0].status == "submitted"


def test_cash_shortage_blocks_the_whole_basket_up_front(tmp_path: Path):
    rig = Rig(tmp_path, cash=16_000.0)
    bot = rig.eng.create_bot(rig.req())  # batch 1 needs about 15,000
    rig.scale(0.9)
    n = len(rig.sent)
    rig.tick()
    b = rig.bot(bot.id)
    assert len(rig.sent) == n and b.tranches[1].status == "waiting" and rig.gaps() == [] and not b.is_paused
    pools = rig.db.get_pools()
    pools.broker_cash_usd += 50_000
    rig.db.save_pools(pools)
    rig.tick()
    assert rig.bot(bot.id).tranches[1].status == "filled"


def test_exit_cancels_pending_buys_instead_of_buying_into_a_sale(tmp_path: Path):
    rig = Rig(tmp_path, "shioaji_live")
    bot = rig.eng.create_bot(rig.req())
    rig.fill_open()
    rig.scale(0.9)
    rig.tick()
    assert len(rig.db.list_open_orders()) == 3  # B2 rests unfilled
    n = len(rig.sent)
    rig.scale(1.25)
    rig.tick()
    assert {o.action for o in rig.db.list_open_orders()} == {"SELL"} and {r.action for r in rig.sent[n:]} == {"SELL"}


def test_partial_fills_and_late_price_correction_stay_exact(tmp_path: Path):
    rig = Rig(tmp_path, "shioaji_live")
    bot = rig.eng.create_bot(rig.req())
    o = next(x for x in rig.db.list_open_orders() if x.symbol == "AVGO")
    upd = rig.live.order_updates[o.broker_order_id]
    upd.status, upd.filled_qty, upd.avg_fill_price, upd.price_is_tentative = "partially_filled", 40, 49.9, True
    rig.eng.sync_broker_orders()
    b = rig.bot(bot.id)
    assert b.total_shares == 40 and b.tranches[0].status == "submitted" and b.total_cost_basis > 0
    rig.eng.sync_broker_orders()
    assert rig.bot(bot.id).total_shares == 40
    upd.avg_fill_price, upd.price_is_tentative = 49.5, False
    rig.eng.sync_broker_orders()
    row = next(c for c in rig.bot(bot.id).etf_constituents if c.symbol == "AVGO")
    assert row.total_cost_basis == pytest.approx(40 * 49.5 * 1.0008, abs=0.02)
    rig.assert_cash_conserved()
    upd.status = "cancelled"
    upd.cancel_quantity = upd.order_qty - upd.filled_qty
    rig.eng.sync_broker_orders()
    rig.tick()  # notices the missing 49 shares
    rig.tick()  # sends them
    assert rig.sent[-1].symbol == "AVGO" and rig.sent[-1].quantity == 49
    rig.fill_open()
    assert rig.shares(bot.id) == {"NVDA": 74, "AVGO": 89, "AMD": 149} and rig.bot(bot.id).tranches[0].status == "filled"
    rig.assert_cash_conserved()


def test_trailing_stop_order_left_behind_by_the_market_is_repriced(tmp_path: Path):
    rig = Rig(tmp_path, "shioaji_live")
    bot = rig.eng.create_bot(rig.req())
    rig.fill_open()
    for k in (1.25, 1.35):
        rig.scale(k)
        rig.tick()
        rig.fill_open()
    assert rig.bot(bot.id).trailing_armed
    rig.scale(1.2)
    rig.tick()
    stops = {o.symbol: o for o in rig.db.list_open_orders()}
    assert len(stops) == 3 and rig.bot(bot.id).tp_tiers[2].status == "submitted"
    rig.scale(1.17)
    rig.tick()
    assert {o.id for o in rig.db.list_open_orders()} == {o.id for o in stops.values()}  # too young to touch
    old = (datetime.now(timezone.utc) - timedelta(seconds=60)).isoformat()
    for o in stops.values():
        rec = rig.db.get_order_by_id(o.id)
        rec.created_at = old
        rig.db.save_order(rec)
    rig.tick()
    rig.tick()
    rig.tick()
    live = {o.symbol: o for o in rig.db.list_open_orders()}
    assert set(live) == set(stops) and all(live[s].limit_price < stops[s].limit_price for s in live)
    rig.fill_open()
    b = rig.bot(bot.id)
    assert b.total_shares == 0 and b.cycle_count == 2
    rig.assert_cash_conserved()


def test_halted_constituent_blocks_buys_but_never_freezes_healthy_exits(tmp_path: Path):
    """Wave 2 (A8): a halted constituent still blocks NEW buys, but the healthy constituents' take-profit / exit legs
    go out; the halted one is refilled once it trades again."""
    rig = Rig(tmp_path, "shioaji_live")
    bot = rig.eng.create_bot(rig.req())
    rig.fill_open()
    real = rig.live.get_quote
    rig.live.get_quote = lambda s: real(s).model_copy(update={"is_halted": s == "AMD"})
    n = len(rig.sent)
    rig.scale(0.8)
    rig.tick()
    assert len(rig.sent) == n  # no new buys while a constituent is halted
    rig.scale(1.4)  # TP1 reached
    rig.tick()
    sells = [r for r in rig.sent[n:] if r.action == "SELL"]
    assert {r.symbol for r in sells} == {"NVDA", "AVGO"}  # healthy legs exit, AMD is skipped (not frozen)
    with pytest.raises(ValueError, match="AMD 暫停交易"):
        rig.eng.create_bot(rig.req())


# ---------- Off-hours ----------


@pytest.mark.parametrize("acct", ["paper", "paper_tw", "shioaji_live", "shioaji_tw_live"])
def test_offhours_basket_queues_then_sends_itself_at_the_open(tmp_path: Path, acct: str):
    rig = Rig(tmp_path, acct)
    rig.at("after_hours", FRI)
    bot = rig.eng.create_bot(rig.req())
    comps = rig.db.list_compensation_orders(status="queued")
    assert {c.symbol for c in comps} == set(rig.basket) and rig.sent == []
    assert len({c.etf_basket_id for c in comps}) == 1 and all(c.target_et_date and not c.is_gap_fill for c in comps)
    assert any(e.get("event") == "etf_bot_basket_queued" for e in rig.events)
    reserved = rig.eng.get_dashboard_snapshot()["summary"]["staged_buy_reserved_usd"]
    assert reserved == pytest.approx(bot.tranches[0].allocated_usd, rel=0.03)  # reserved once, not per batch + per row
    rig.tick()
    assert rig.sent == [] and len(rig.db.list_compensation_orders(status="queued")) == len(comps)

    rig.at("rth", comps[0].target_et_date)
    rig.tick()
    rig.fill_open() if rig.live else None
    b = rig.bot(bot.id)
    assert b.tranches[0].status == "filled" and rig.db.list_compensation_orders(status="queued") == []
    assert all(v > 0 for v in rig.shares(bot.id).values())
    n = len(rig.sent)
    rig.tick()
    assert len(rig.sent) == n
    rig.assert_cash_conserved()


def test_open_gap_up_never_cancels_the_basket_legs_rest_at_their_caps(rig: Rig):
    """Wave 2 (A8): no "NAV gapped -> cancel the whole basket" — every leg rests at fire price +2% and fills later."""
    rig.at("after_hours", FRI)
    bot = rig.eng.create_bot(rig.req())
    rig.at("rth", rig.db.list_compensation_orders(status="queued")[0].target_et_date)
    rig.scale(1.05)
    evs = rig.tick()
    assert not any(e.get("event") == "compensation_cancelled_gap" for e in evs)
    buys = [r for r in rig.sent if r.action == "BUY"]
    assert {r.symbol for r in buys} == set(rig.basket)
    for r in buys:
        assert r.limit_price <= round(rig.basket[r.symbol][0] * 1.02, 2) + 1e-9  # never above the cap
    rig.scale(1.0)
    rig.tick()
    assert rig.bot(bot.id).tranches[0].status == "filled"


def test_queued_basket_missed_for_a_whole_day_carries_over_and_fires(rig: Rig):
    """Wave 2 (A8): a basket that could not be sent on its day carries over instead of expiring."""
    rig.at("after_hours", FRI)
    bot = rig.eng.create_bot(rig.req(buy_drops_pct=[5, 10, 20]))
    target = rig.db.list_compensation_orders(status="queued")[0].target_et_date
    rig.at("rth", "2026-12-09")
    assert target < "2026-12-09"
    evs = rig.tick()
    assert not any(e.get("event") == "etf_gap_expired" for e in evs)
    assert {r.symbol for r in rig.sent} == set(rig.basket)
    assert rig.bot(bot.id).tranches[0].status == "filled"


def test_offhours_trailing_stop_is_rechecked_at_the_open(rig: Rig):
    bot = rig.eng.create_bot(rig.req())
    for k in (1.25, 1.35):
        rig.scale(k)
        rig.tick()
    assert rig.bot(bot.id).trailing_armed
    rig.at("after_hours", MON)
    rig.scale(1.1)  # one thin print below the line
    rig.tick()
    sells = rig.db.list_compensation_orders(status="queued")
    assert sells and {c.action for c in sells} == {"SELL"} and all(c.is_trailing_stop for c in sells)
    rig.at("rth", TUE)
    rig.scale(1.34)
    n = len(rig.sent)
    evs = rig.tick()
    assert any(e["event"] == "trailing_stop_comp_released" for e in evs)
    b = rig.bot(bot.id)
    assert len(rig.sent) == n and b.trailing_armed and b.tp_tiers[2].status == "armed"
    rig.at("after_hours", TUE)
    rig.scale(1.1)
    rig.tick()
    rig.at("rth", "2026-12-09")
    rig.scale(1.05)  # even lower at the open: a stop never waits for a better price
    rig.tick()
    assert rig.bot(bot.id).total_shares == 0
    rig.assert_cash_conserved()


def test_offhours_take_profit_rests_at_its_floor_and_never_sells_far_below(rig: Rig):
    """Wave 2 (A2-comp/A8): a take-profit basket is never cancelled by a gap-down — each leg rests at its floor
    (fire-time price -2%) and fills when the price comes back."""
    bot = rig.eng.create_bot(rig.req())
    rig.at("after_hours", MON)
    rig.scale(1.25)
    rig.tick()
    queued = rig.db.list_compensation_orders(status="queued")
    assert {c.action for c in queued} == {"SELL"}
    fire = {c.symbol: c.original_trigger_price for c in queued}
    rig.at("rth", TUE)
    rig.scale(0.97)
    n = len(rig.sent)
    evs = rig.tick()
    assert not any(e.get("event") == "compensation_cancelled_sell_drop" for e in evs)
    sells = [r for r in rig.sent[n:] if r.action == "SELL"]
    assert sells and all(r.limit_price >= round(fire[r.symbol] * 0.98, 2) - 0.01 for r in sells)
    assert rig.bot(bot.id).total_shares > 0  # nothing sold far below
    rig.scale(1.25)
    rig.tick()
    assert rig.bot(bot.id).tp_tiers[0].status == "filled"


def test_taiwan_basket_uses_minimum_cost_lots(tmp_path: Path):
    rig = Rig(tmp_path, "paper_tw", basket={"2330": (1000.0, 60.0), "2303": (20.0, 40.0)})
    bot = rig.eng.create_bot(rig.req(budget_usd=1_000_000.0))
    orders = [o for o in rig.db.list_orders() if o.symbol == "2303"]
    qty = sum(o.quantity for o in orders)
    assert qty == rig.shares(bot.id)["2303"] > 4000 and len(orders) > 1
    assert all(o.quantity < 1000 or o.quantity % 1000 == 0 for o in orders) and all(o.tif == "ROD" for o in orders)
    best = rig.eng._optimize_tw_legs("BUY", qty, orders[0].limit_price, "2303")
    assert sorted(o.quantity for o in orders) == sorted(l["quantity"] for l in best["legs"])
    rig.assert_cash_conserved()


# ---------- Manual control, deletion and ETF edits ----------


def test_manual_partial_and_full_sell(rig: Rig):
    bot = rig.eng.create_bot(rig.req())
    rig.price("NVDA", 110.0)
    value = sum(rig.shares(bot.id)[s] * rig.md.get_quote(s).price for s in US3)
    res = rig.eng.place_manual_bot_order(bot.id, "SELL", None, "man-sell-25-1", sell_ratio_pct=25.0)
    assert res["etf_basket"] and not rig.bot(bot.id).buy_paused
    left = sum(rig.shares(bot.id)[s] * rig.md.get_quote(s).price for s in US3)
    assert left == pytest.approx(value * 0.75, rel=0.02)
    n = len(rig.sent)
    again = rig.eng.place_manual_bot_order(bot.id, "SELL", None, "man-sell-25-1", sell_ratio_pct=25.0)
    assert again["idempotent_replay"] and len(rig.sent) == n  # a retried request never sells twice
    rig.eng.place_manual_bot_order(bot.id, "SELL", None, "man-sell-all-1")
    b = rig.bot(bot.id)
    assert b.total_shares == 0 and b.buy_paused and b.cycle_count == 2
    rig.scale(0.5)
    n = len(rig.sent)
    rig.tick()
    assert len(rig.sent) == n  # sell-only after leaving
    rig.assert_cash_conserved()


def test_manual_buy_next_batch_or_amount(rig: Rig):
    bot = rig.eng.create_bot(rig.req())
    rig.eng.place_manual_bot_order(bot.id, "BUY", None, "man-buy-next-1")
    assert rig.bot(bot.id).tranches[1].status == "filled"
    with pytest.raises(ValueError, match="建議最低"):
        rig.eng.place_manual_bot_order(bot.id, "BUY", None, "man-buy-low-1", budget_usd=50.0)
    before = rig.shares(bot.id)
    rig.eng.place_manual_bot_order(bot.id, "BUY", None, "man-buy-amt-1", budget_usd=5_000.0)
    assert all(rig.shares(bot.id)[s] > before[s] for s in before) and rig.bot(bot.id).tranches[2].status == "waiting"
    rig.assert_cash_conserved()


def test_delete_bot_protects_or_transfers_each_constituent(rig: Rig):
    bot = rig.eng.create_bot(rig.req())
    with pytest.raises(ValueError, match="NVDA 74 股"):
        rig.eng.delete_bot(bot.id)
    held, cost = rig.shares(bot.id), rig.bot(bot.id).total_cost_basis
    assert rig.eng.delete_bot(bot.id, transfer_shares_to_manual=True)
    pos = {p.symbol: p for p in rig.db.list_manual_positions()}
    assert {s: p.shares for s, p in pos.items()} == held
    assert sum(p.total_cost_basis for p in pos.values()) == pytest.approx(cost, abs=0.01)


def test_etf_cannot_be_deleted_while_a_bot_needs_it(rig: Rig):
    bot = rig.eng.create_bot(rig.req())
    with pytest.raises(ValueError, match="禁止刪除.*持有"):
        rig.eng.delete_custom_etf(rig.etf["id"])
    rig.eng.toggle_bot_pause(bot.id, True)
    with pytest.raises(ValueError, match="持有"):
        rig.eng.delete_custom_etf(rig.etf["id"])
    rig.eng.toggle_bot_pause(bot.id, False)
    rig.eng.place_manual_bot_order(bot.id, "SELL", None, "del-sell-all-1")
    with pytest.raises(ValueError, match="運行中"):
        rig.eng.delete_custom_etf(rig.etf["id"])
    rig.eng.toggle_bot_pause(bot.id, True)
    assert rig.eng.delete_custom_etf(rig.etf["id"])
    with pytest.raises(ValueError, match="找不到指定的自組 ETF"):
        rig.eng.toggle_bot_pause(bot.id, False)  # an orphan can never be started again
    assert rig.eng.get_dashboard_snapshot()["bots"][0]["quote_unavailable"] is True


def _edit(rig: Rig, weights: dict[str, float]) -> dict:
    return rig.eng.update_custom_etf(
        rig.etf["id"],
        UpdateCustomETFRequest(constituents=[CustomETFConstituentInput(symbol=s, target_weight_pct=w) for s, w in weights.items()]),
    )


def test_editing_the_etf_keeps_dropped_holdings_and_sells_them_first(rig: Rig):
    bot = rig.eng.create_bot(rig.req())
    rig.price("MSFT", 200.0)
    res = _edit(rig, {"NVDA": 50, "AVGO": 30, "MSFT": 20})
    assert res["synced_bots"] == 1
    b = rig.bot(bot.id)
    rows = {c.symbol: c for c in b.etf_constituents}
    assert rows["AMD"].shares == 149 and rows["AMD"].target_weight_pct == 0.0 and rows["MSFT"].shares == 0
    assert {l.symbol for l in b.tranches[1].etf_legs} == {"NVDA", "AVGO", "MSFT"} and b.total_shares == 74 + 89 + 149
    assert rig.eng.get_dashboard_snapshot()["bots"][0]["market_value_usd"] == pytest.approx(74 * 100 + 89 * 50 + 149 * 20)

    for s, p in {"NVDA": 100, "AVGO": 50, "AMD": 20, "MSFT": 200}.items():
        rig.price(s, p * 1.25)
    rig.sent.clear()
    rig.tick()
    sold = {r.symbol: r.quantity for r in rig.sent}
    assert sold["AMD"] == 149 and "MSFT" not in sold and {r.action for r in rig.sent} == {"SELL"}
    rig.assert_cash_conserved()


def test_weight_edit_that_breaks_a_batch_is_refused(rig: Rig):
    bot = rig.eng.create_bot(rig.req(budget_usd=2_000.0))
    with pytest.raises(ValueError, match="尚未買進的批次無效.*建議最低總預算"):
        _edit(rig, {"NVDA": 1, "AVGO": 49, "AMD": 50})
    assert {c.symbol: c.target_weight_pct for c in rig.bot(bot.id).etf_constituents} == {"NVDA": 50, "AVGO": 30, "AMD": 20}
    rig.eng.update_bot(bot.id, UpdateBotRequest(budget_usd=60_000.0))
    _edit(rig, {"NVDA": 1, "AVGO": 49, "AMD": 50})
    assert {c.symbol: c.target_weight_pct for c in rig.bot(bot.id).etf_constituents} == {"NVDA": 1, "AVGO": 49, "AMD": 50}


def test_dropping_a_constituent_cancels_its_pending_buy(rig: Rig):
    rig.script["AMD"] = "rejected"
    bot = rig.eng.create_bot(rig.req())
    assert [g.symbol for g in rig.gaps()] == ["AMD"]
    _edit(rig, {"NVDA": 60, "AVGO": 40})
    rig.script.clear()
    rig.due_now()
    rig.tick()
    assert rig.gaps() == [] and "AMD" not in rig.shares(bot.id) and rig.bot(bot.id).tranches[0].status == "filled"


# ---------- Compatibility, crash safety, API ----------


def test_pre_phase16_rows_load_unchanged(rig: Rig):
    stock = rig.eng.create_bot(CreateBotRequest(symbol="NVDA", budget_usd=10_000.0, immediate_first_tranche=True))
    order = rig.db.list_orders()[0]
    new_bot = ("custom_etf_id", "etf_constituents")
    new_leg = ("etf_legs", "etf_basket_id", "etf_fired_date", "etf_fired_nav")
    raw = json.loads(rig.bot(stock.id).model_dump_json())
    for k in new_bot:
        raw.pop(k)
    for leg in raw["tranches"] + raw["tp_tiers"]:
        for k in new_leg:
            leg.pop(k)
    raw_o = {k: v for k, v in json.loads(order.model_dump_json()).items() if k not in ("etf_basket_id", "custom_etf_id")}
    with rig.db._tx() as conn:
        conn.execute("UPDATE bots SET data = ? WHERE id = ?", (json.dumps(raw), stock.id))
        conn.execute("UPDATE orders SET data = ? WHERE id = ?", (json.dumps(raw_o), order.id))
    healthy, corrupt = rig.db.list_bots_safe()
    assert corrupt == [] and healthy[0].custom_etf_id is None and healthy[0].etf_constituents == []
    kept = json.loads(healthy[0].model_dump_json())
    assert all(kept[k] == v for k, v in raw.items() if k not in ("tranches", "tp_tiers"))
    assert OrderRecord.model_validate(raw_o).etf_basket_id is None
    rig.price("NVDA", 125.0)
    rig.tick()
    assert rig.bot(stock.id).tp_tiers[0].status == "filled"  # still trades as before


def test_crash_between_orders_never_double_buys(tmp_path: Path):
    """The process dies right after the broker accepted the second constituent but before we stored the answer."""
    rig = Rig(tmp_path)
    place = rig.eng.broker.place_order

    def dies(req):
        res = place(req)
        if req.symbol == "AVGO":
            raise KeyboardInterrupt
        return res

    rig.eng.broker.place_order = dies
    with pytest.raises(KeyboardInterrupt):
        rig.eng.create_bot(rig.req())
    rig.eng.broker.place_order = place
    bot = rig.db.list_bots()[0]
    rig.eng.recover_on_startup()
    for _ in range(4):
        rig.due_now()
        rig.tick()
    assert [r.symbol for r in rig.sent].count("AVGO") == 1  # unclear: waits for a human
    assert [r.symbol for r in rig.sent].count("AMD") == 0 and [r.symbol for r in rig.sent].count("NVDA") == 1
    pending, = rig.db.list_reserved_orders()
    assert pending.symbol == "AVGO" and pending.status in ("pending_submit", "unknown", "needs_review")
    rig.eng.resolve_review_order(pending.id, "mark_filled", fill_price=50)
    rig.tick()
    rig.due_now()
    rig.tick()
    assert all([r.symbol for r in rig.sent].count(symbol) == 1 for symbol in rig.basket)
    assert rig.shares(bot.id)["AMD"] == 149


def test_one_request_creates_one_bot(rig: Rig):
    a = rig.eng.create_bot(rig.req(), "same-key-etf-1")
    b = rig.eng.create_bot(rig.req(), "same-key-etf-1")
    assert a.id == b.id and len(rig.sent) == 3


def test_no_velocity_brake_on_the_nav(rig: Rig):
    """Wave 2 (A5): a fast NAV drop through the next buy line buys immediately (no brake, legacy toggle ignored)."""
    bot = rig.eng.create_bot(rig.req())
    s = rig.db.get_settings()
    s.velocity_guard_enabled = True
    rig.db.save_settings(s)
    rig.eng.evaluate_bot(rig.bot(bot.id), now_ts=1000.0)
    rig.scale(0.9)
    n = len(rig.sent)
    evs = rig.eng.evaluate_bot(rig.bot(bot.id), now_ts=1060.0)
    assert not any(str(e.get("event", "")).startswith("velocity_brake") for e in evs)
    assert len(rig.sent) == n + 3


@pytest.mark.parametrize("acct", ["paper_tw", "shioaji_tw_live", "paper", "shioaji_live"])
def test_every_message_uses_the_account_currency(tmp_path: Path, acct: str):
    rig = Rig(tmp_path, acct)
    third = list(rig.basket)[2]
    rig.at("after_hours", FRI)
    bot = rig.eng.create_bot(rig.req())
    rig.at("rth", rig.db.list_compensation_orders(status="queued")[0].target_et_date)
    rig.script[third] = "rejected"
    rig.tick()
    rig.script.clear()
    rig.price(third, rig.basket[third][0] * 1.05)
    rig.due_now()
    rig.tick()
    rig.price(third, rig.basket[third][0])
    rig.due_now()
    rig.tick()
    rig.at("rth", TUE)  # Wave 2 (A3): TW shares bought today are T+0 locked; the exits run on the next trading day
    for k in (0.9, 1.2, 1.35, 1.1):
        rig.fill_open() if rig.live else None
        rig.scale(k)
        rig.tick()
    assert rig.bot(bot.id).realized_profit_usd > 0 or rig.live
    texts: list[str] = []

    def walk(v: Any) -> None:
        if isinstance(v, str):
            texts.append(v)
        elif isinstance(v, dict):
            for x in v.values():
                walk(x)
        elif isinstance(v, (list, tuple)):
            for x in v:
                walk(x)

    for r in rig.db.list_compensation_orders() + rig.db.list_orders() + rig.db.list_ledger():
        walk(r.model_dump())
    for ev in rig.events:
        walk(ev)
        walk(format_event_telegram_html({**ev, "account_id": acct}) or "")
    if rig.is_tw:
        assert [t for t in texts if BARE_USD.search(t)] == [] and any("NT$" in t for t in texts)
    else:
        assert [t for t in texts if "NT$" in t] == [] and any(BARE_USD.search(t) for t in texts)


def test_http_api_create_stress_manual_and_protection(tmp_path: Path):
    import backend.main as main_mod

    rig = Rig(tmp_path)
    orig = _bind_main_account_manager(main_mod, rig.am)
    main_mod._reset_monitor_executors()
    seq = iter(range(100))

    def hdr() -> dict[str, str]:
        return {"X-Account-Id": "paper", "X-Idempotency-Key": f"etf-http-{next(seq):04d}"}

    try:
        c = TestClient(main_mod.app)
        etf_id = rig.etf["id"]
        body = {"custom_etf_id": etf_id, "budget_usd": 300, "reference_high": 100}
        p = c.post("/api/bots/preview", json=body, headers=hdr()).json()
        assert p["budget_sufficient"] is False
        r = c.post("/api/bots", json=body, headers=hdr())
        assert r.status_code == 400 and "建議最低總預算" in r.json()["detail"]
        ok = {**body, "budget_usd": 60_000, "tp1_pct": 18, "tp2_pct": 30, "immediate_first_tranche": True}
        bot = c.post("/api/bots", json=ok, headers=hdr()).json()
        assert bot["symbol"] == "USBASKET" and bot["total_shares"] > 0

        def sim(price: Optional[float]) -> dict:
            res = c.post("/api/market/simulate", json={"symbol": "USBASKET", "price": price}, headers=hdr())
            assert res.status_code == 200, res.text
            return res.json()["dashboard"]["bots"][0]

        down = sim(90.0)
        assert down["current_price"] == pytest.approx(90.0, abs=0.05) and down["tranches"][1]["status"] == "filled"
        up = sim(118.0)
        assert up["tp_tiers"][0]["status"] == "filled"
        assert sim(None)["is_simulated_override"] is False

        r = c.post(f"/api/bots/{bot['id']}/manual-order", json={"action": "SELL", "sell_ratio_pct": 25}, headers=hdr())
        assert r.status_code == 200 and r.json()["legs"]
        r = c.delete(f"/api/custom-etfs/{etf_id}", headers=hdr())
        assert r.status_code == 400 and "禁止刪除" in r.json()["detail"]
        r = c.post(f"/api/bots/{bot['id']}/manual-order", json={"action": "SELL"}, headers=hdr())
        assert r.status_code == 200
        dash = c.get("/api/dashboard", headers=hdr()).json()["bots"][0]
        assert dash["total_shares"] == 0 and dash["buy_paused"] is True
        stock = c.post("/api/bots", json={"symbol": "NVDA", "budget_usd": 5000}, headers=hdr()).json()
        r = c.post(f"/api/bots/{stock['id']}/manual-order", json={"action": "SELL", "sell_ratio_pct": 25}, headers=hdr())
        assert r.status_code == 400
    finally:
        main_mod._reset_monitor_executors()
        _restore_main_account_manager(main_mod, orig)
