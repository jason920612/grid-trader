"""Every price/amount shown to the user carries its market's prefix: `NT$` on TW accounts, plain `$` on US accounts."""

from __future__ import annotations

import ast
import re
from pathlib import Path
from typing import Any

import pytest

from backend.brokers.base import BrokerAccountBalance
from backend.database import account_currency
from backend.engine.account_manager import AccountManager
from backend.models import (
    CreateBotRequest,
    CreateCustomETFRequest,
    CustomETFConstituentInput,
    SpotOrderRequest,
    TradeCustomETFRequest,
)
from backend.notifier import format_event_telegram_html
from backend.tests.test_anti_default_guard import StrictLiveBroker
from backend.tests.test_custom_etf import _frozen_session

FRI, MON = "2026-12-04", "2026-12-07"
TW_ACCOUNTS = ("paper_tw", "shioaji_tw_sim", "shioaji_tw_live")
US_ACCOUNTS = ("paper", "shioaji_sim", "shioaji_live")
ALL_ACCOUNTS = TW_ACCOUNTS + US_ACCOUNTS
BARE_USD = re.compile(r"(?<!NT)\$\s?[-+]?\d")
NTD = re.compile(r"NT\$\s?[-+]?\d")


class _Rig:
    """One account's engine plus every event it emits, with a frozen market session."""

    def __init__(self, tmp_path: Path, acct: str) -> None:
        self.acct = acct
        self.is_tw = acct in TW_ACCOUNTS
        self.cur = "NT$" if self.is_tw else "$"
        self.sym, self.sym2 = ("2330", "2317") if self.is_tw else ("SMH", "NVDA")
        ctx = AccountManager(db_path=tmp_path / "ccy.db", enable_live_yahoo=False).get_account(acct)
        self.db, self.eng, self.md = ctx.db, ctx.engine, ctx.market_data
        s = self.db.get_settings()
        s.velocity_guard_enabled = False
        s.enforce_rth_in_paper = True
        self.db.save_settings(s)
        pools = self.db.get_pools()
        pools.broker_cash_usd = 1_000_000.0
        pools.balance_confirmed = True
        self.db.save_pools(pools)
        self.live: Any = None
        if not acct.startswith("paper"):
            self.live = StrictLiveBroker(
                {},
                balance=BrokerAccountBalance(
                    currency=account_currency(acct), available_cash_usd=1_000_000.0, total_cash_usd=1_000_000.0
                ),
            )
            self.live.broker_type = acct
            if self.is_tw:
                # Live TW never sends without today's verified contract band (Wave 2 A5)
                self.live.get_price_limits = lambda sym: (  # type: ignore[attr-defined]
                    round(self.live._quotes[sym] * 0.9, 2), round(self.live._quotes[sym] * 1.1, 2)
                )
            self.eng.broker = self.live
        self.events: list[dict] = []
        self.eng.on_notify_events = self.events.extend
        self.price(self.sym, 100.0)
        self.price(self.sym2, 50.0)
        self.at("after_hours", FRI)

    def price(self, sym: str, px: float) -> None:
        if self.live is not None:
            self.live._quotes[sym] = px
        else:
            self.md.set_override(sym, px)

    def at(self, session: str, day: str) -> None:
        self.eng.get_market_session = lambda *_a, **_k: _frozen_session(session, day)

    def open_market(self) -> None:
        comp = self.db.list_compensation_orders(status="queued")[0]
        self.at("rth", comp.target_et_date or MON)
        self.events += self.eng.process_compensation_queue()

    def fill_open(self) -> None:
        if self.live is None:
            return
        for o in self.db.list_open_orders():
            upd = self.live.order_updates[o.broker_order_id]
            upd.status, upd.filled_qty, upd.avg_fill_price = "filled", o.quantity, o.limit_price
        self.events += self.eng.sync_broker_orders()

    def texts(self) -> list[str]:
        """Every user-visible string: queue, orders, ledger, raw events and the Telegram rendering of each event."""
        out: list[str] = []

        def walk(v: Any) -> None:
            if isinstance(v, str):
                out.append(v)
            elif isinstance(v, dict):
                for x in v.values():
                    walk(x)
            elif isinstance(v, (list, tuple)):
                for x in v:
                    walk(x)

        for row in self.db.list_compensation_orders() + self.db.list_orders() + self.db.list_ledger():
            walk(row.model_dump())
        for ev in self.events:
            ev = {**ev, "account_id": self.acct}
            walk(ev)
            walk(format_event_telegram_html(ev) or "")
        return out

    def assert_currency(self) -> None:
        texts = self.texts()
        if self.is_tw:
            assert [t for t in texts if BARE_USD.search(t)] == []
            assert any(NTD.search(t) for t in texts)
        else:
            assert [t for t in texts if "NT$" in t] == []
            assert any(BARE_USD.search(t) for t in texts)


def _spot(sym: str, action: str, px: float, qty: int = 10) -> SpotOrderRequest:
    return SpotOrderRequest(symbol=sym, action=action, quantity=qty, order_type="LMT", limit_price=px)


@pytest.mark.parametrize("acct", ALL_ACCOUNTS)
def test_spot_compensation_and_orders(tmp_path: Path, acct: str) -> None:
    rig = _Rig(tmp_path, acct)
    rig.eng.place_spot_order(_spot(rig.sym, "BUY", 96.4), idempotency_key="ccy-spot-buy-1")
    buy = rig.db.list_compensation_orders(status="queued")[0]
    assert buy.reason.endswith(f"｜鎖定買進限價上限 {rig.cur}96.40")

    rig.price(rig.sym, 97.0)  # opens above the user's cap -> rests at the cap
    rig.open_market()
    assert f"嚴守上限 {rig.cur}96.40" in (rig.db.get_compensation_order(buy.id).resolution_note or "") + "".join(
        o.note for o in rig.db.list_orders()
    )
    rig.price(rig.sym, 96.0)
    rig.events += rig.eng.sync_broker_orders()
    rig.fill_open()
    assert rig.db.get_manual_position(rig.sym).shares == 10

    rig.at("after_hours", MON)
    rig.eng.place_spot_order(_spot(rig.sym, "SELL", 110.0), idempotency_key="ccy-spot-sell-1")
    sell = rig.db.list_compensation_orders(status="queued")[0]
    assert sell.reason.endswith(f"｜鎖定限價底線 {rig.cur}110.00")
    rig.open_market()  # below the floor -> rests with a resolution note quoting both prices
    note = rig.db.get_compensation_order(sell.id).resolution_note or ""
    assert f"{rig.cur}96.00" in note and f"{rig.cur}110.00" in note
    rig.assert_currency()


@pytest.mark.parametrize("acct", ALL_ACCOUNTS)
def test_bot_compensation_and_orders(tmp_path: Path, acct: str) -> None:
    rig = _Rig(tmp_path, acct)
    bot = rig.eng.create_bot(
        CreateBotRequest(
            symbol=rig.sym, anchor_mode="deep_dip", budget_usd=100_000.0, tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20], tp1_pct=20.0, tp2_pct=30.0, trailing_stop_pct=10.0,
            immediate_first_tranche=True,
        )
    )
    # Wave 2 (A1): the immediate tranche keeps its own intent and is sent when the market opens
    rig.at("rth", MON)
    rig.events += rig.eng.process_compensation_queue() + rig.eng.evaluate_all_bots()
    rig.fill_open()
    assert rig.db.get_bot(bot.id).total_shares > 0

    rig.price(rig.sym, 89.5)  # second tranche (TW: resting ROD at its price; US: touch trigger)
    rig.events += rig.eng.evaluate_all_bots()
    rig.fill_open()
    rig.events += rig.eng.evaluate_all_bots()
    held = rig.db.get_bot(bot.id)
    assert held.tranches[1].status == "filled"

    rig.at("rth", "2026-12-08")  # next trading day (TW T+1) -> take-profit reached
    tp1 = held.tp_tiers[0].target_price
    rig.price(rig.sym, round(tp1 + 1))
    rig.events += rig.eng.evaluate_all_bots()
    rig.fill_open()
    rig.events += rig.eng.evaluate_all_bots()
    assert any(o.action == "SELL" for o in rig.db.list_orders())
    rig.assert_currency()


@pytest.mark.parametrize("acct", ALL_ACCOUNTS)
def test_custom_etf_compensation_and_orders(tmp_path: Path, acct: str) -> None:
    rig = _Rig(tmp_path, acct)
    etf = rig.eng.create_custom_etf(
        CreateCustomETFRequest(
            name="幣別測試", ticker="CCYTEST", bipartisan_thesis="x",
            constituents=[
                CustomETFConstituentInput(symbol=rig.sym, target_weight_pct=50.0),
                CustomETFConstituentInput(symbol=rig.sym2, target_weight_pct=50.0),
            ],
        )
    )
    res = rig.eng.trade_custom_etf(
        etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=60_000.0), idempotency_key="ccy-etf-buy-1"
    )
    assert res["queued"] is True and len(rig.db.list_compensation_orders(status="queued")) == 2
    rig.events.append({**res, "event": "custom_etf_queued"})
    rig.open_market()
    rig.fill_open()
    notes = [o.note for o in rig.db.list_orders()]
    assert len(notes) >= 2 and all(f"{rig.cur}" in n for n in notes)
    rig.assert_currency()


@pytest.mark.parametrize("acct", ALL_ACCOUNTS)
def test_insufficient_cash_message(tmp_path: Path, acct: str) -> None:
    rig = _Rig(tmp_path, acct)
    rig.at("rth", MON)
    with pytest.raises(ValueError) as exc:
        rig.eng.place_spot_order(_spot(rig.sym, "BUY", 100.0, qty=50_000), idempotency_key="ccy-nocash-1")
    msg = str(exc.value)
    assert (NTD if rig.is_tw else BARE_USD).search(msg)
    assert not (BARE_USD.search(msg) if rig.is_tw else "NT$" in msg)
    assert ("美元" if rig.is_tw else "台幣") not in msg


@pytest.mark.parametrize("acct, cur", [("shioaji_tw_live", "NT$"), ("shioaji_live", "$")])
def test_telegram_price_correction_and_default_cash_wording(acct: str, cur: str) -> None:
    html = format_event_telegram_html(
        {"event": "order_price_corrected", "account_id": acct, "old_price": 96.4, "new_price": 96.3, "order": {}}
    )
    assert f"由 {cur}96.4000 校正為 {cur}96.3000" in html
    for kind in ("buy_blocked_insufficient_cash", "buy_cash_recovered"):
        assert ("可用台幣" if cur == "NT$" else "可用美元") in format_event_telegram_html({"event": kind, "account_id": acct})


# ---------- No new hardcoded `$` may slip into code that TW accounts run ----------

_BACKEND = Path(__file__).resolve().parents[1]
_SHARED_SOURCES = (
    "engine/strategy_engine.py", "engine/etf_bot.py", "engine/p1_intents.py", "engine/p0_guards.py", "engine/account_manager.py",
    "brokers/paper.py", "brokers/shioaji_tw.py", "notifier.py", "main.py",
)
# Tickers are written `$TICKER`; the other entries are only reachable on US accounts.
_ALLOWED = ("etf.ticker", "ev.get('ticker')", "交割戶有效可用美元已恢復至 $", "pbkdf2_sha256$", "dk.hex()")


@pytest.mark.parametrize("rel", _SHARED_SOURCES)
def test_no_hardcoded_dollar_before_a_formatted_amount(rel: str) -> None:
    src = (_BACKEND / rel).read_text(encoding="utf-8")
    bad: list[str] = []
    for node in ast.walk(ast.parse(src)):
        if not isinstance(node, ast.JoinedStr):
            continue
        for lit, val in zip(node.values, node.values[1:]):
            if not (isinstance(lit, ast.Constant) and isinstance(val, ast.FormattedValue)):
                continue
            text = str(lit.value)
            if text.endswith("$") and not text.endswith("NT$"):
                ctx = text + ast.unparse(val.value)
                if not any(a in ctx for a in _ALLOWED):
                    bad.append(f"{rel}:{val.lineno} {ctx}")
    assert bad == []
