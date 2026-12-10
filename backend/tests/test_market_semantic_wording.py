"""Market-semantic guard: every user-visible text matches the account it is shown on.

TW accounts never read US wording (美股／美東／ET／RTH／複委託／USD／bare `$`／US hours or tickers), US accounts never
read TW wording (台股／零股／漲跌停／08:30／13:30／NT$／處置股／ROD …), paper / broker-simulation / live / IBKR accounts
never borrow each other's wording, and retired rules never drift back into current copy.
"""

from __future__ import annotations

import ast
import re
from datetime import date, datetime, timedelta, timezone
from pathlib import Path
from typing import Any, Iterable

import pytest

from backend.engine.market_hours import ET_TZ, TW_TZ, get_market_session
from backend.models import (
    CreateBotRequest,
    CreateCustomETFRequest,
    CustomETFConstituentInput,
    PreviewBotRequest,
    SpotOrderRequest,
    TradeCustomETFRequest,
)
from backend.notifier import format_event_telegram_html
from backend.tests.test_currency_wording import FRI, MON, _Rig

TW_ACCOUNTS = ("paper_tw", "shioaji_tw_sim", "shioaji_tw_live")
US_ACCOUNTS = ("paper", "shioaji_sim", "shioaji_live", "ibkr")
ALL_ACCOUNTS = TW_ACCOUNTS + US_ACCOUNTS
TUE = "2026-12-08"

_WORD = r"(?<![A-Za-z]){}(?![A-Za-z])"
# Wording that only exists on the US market (must never reach a TW account)
US_ONLY = (
    "美股", "美東", "NYSE", "NASDAQ", "納斯達克", "複委託", "美元", "美金", "夜盤", "09:30", "16:00", "21:30", "22:30",
)
US_ONLY_RE = (
    re.compile(r"(?<!NT)\$\s?[-+]?\d"),  # bare-dollar amount (TW amounts are NT$)
    *(re.compile(_WORD.format(w)) for w in ("ET", "RTH", "SEC", "TAF", "USD", "NVDA", "SMH", "VOO", "QQQ", "AAPL", "TSLA", "SPY", "SOXX")),
)
# Wording that only exists on the TW market (must never reach a US account)
TW_ONLY = (
    "台股", "證交所", "TWSE", "TPEx", "上市櫃", "上櫃", "零股", "整股", "漲停", "跌停", "08:30", "13:30", "T+2", "當沖",
    "證交稅", "台幣", "新台幣", "NT$", "處置股", "除權息", "颱風", "集合競價",
)
TW_ONLY_RE = (
    *(re.compile(_WORD.format(w)) for w in ("ROD", "TWD")),
    re.compile(r"(?<!\d)(?:2330|0050|006208|00878)(?!\d)"),
)
# Account-kind wording (category 3)
KIND_FORBIDDEN = {
    "paper": ("已送至永豐", "送至券商", "券商委託已送出", "CA 憑證", "真實扣款", "銀行交割戶", "大戶投"),
    "sim": ("真實資金", "真實交割違約"),
    "live": ("紙上模擬", "虛擬資金"),
    "ibkr": ("永豐", "複委託", "Shioaji", "大戶投"),
}
_CJK = re.compile(r"[一-鿿]")


def _kind(acct: str) -> str:
    if acct.startswith("paper"):
        return "paper"
    if acct == "ibkr":
        return "ibkr"
    return "sim" if acct.endswith("_sim") else "live"


def wrong_market_hits(text: str, market: str) -> list[str]:
    if market == "TW":
        return [w for w in US_ONLY if w in text] + [r.pattern for r in US_ONLY_RE if r.search(text)]
    return [w for w in TW_ONLY if w in text] + [r.pattern for r in TW_ONLY_RE if r.search(text)]


def semantic_violations(texts: Iterable[str], acct: str) -> list[str]:
    market = "TW" if acct in TW_ACCOUNTS else "US"
    bad: list[str] = []
    for t in texts:
        hits = wrong_market_hits(t, market) + [w for w in KIND_FORBIDDEN[_kind(acct)] if w in t]
        if hits:
            bad.append(f"{acct}: {hits} :: {t[:240]}")
    return bad


def human_strings(value: Any) -> list[str]:
    """Every sentence a person can read (CJK or a `$` amount); ids, enums and ISO timestamps are skipped."""
    out: list[str] = []

    def walk(v: Any) -> None:
        if isinstance(v, str):
            if _CJK.search(v) or "$" in v:
                out.append(v)
        elif isinstance(v, dict):
            for x in v.values():
                walk(x)
        elif isinstance(v, (list, tuple, set)):
            for x in v:
                walk(x)
        elif hasattr(v, "model_dump"):
            walk(v.model_dump())
        elif hasattr(v, "__dict__") and not isinstance(v, type):
            walk(vars(v))

    walk(value)
    return out


def real_session(market: str, kind: str, day: str):
    """The real session clock of `market` at a representative instant (labels included)."""
    d = date.fromisoformat(day)
    if market == "TW":
        hm = {"after_hours": (15, 0), "pre_market": (8, 35), "rth": (10, 0)}[kind]
        local = datetime(d.year, d.month, d.day, *hm, tzinfo=TW_TZ)
    else:
        hm = {"after_hours": (17, 0), "pre_market": (8, 0), "rth": (10, 30)}[kind]
        local = datetime(d.year, d.month, d.day, *hm, tzinfo=ET_TZ)
    return get_market_session(market, now_utc=local.astimezone(timezone.utc), open_buffer_minutes=2)


class _SemRig(_Rig):
    """`_Rig` (currency test) driven by each market's REAL session clock instead of a US-flavoured frozen one."""

    def __init__(self, tmp_path: Path, acct: str) -> None:
        self.market = "TW" if acct in TW_ACCOUNTS else "US"
        self.extra: list[Any] = []
        super().__init__(tmp_path, acct)
        if self.live is not None:
            # The shared StrictLiveBroker double labels itself 永豐實盤; give it this account's own label
            from dataclasses import replace

            from backend.database import DEFAULT_ACCOUNT_LABELS

            base_status = self.live.get_status
            self.live.get_status = lambda: replace(  # type: ignore[method-assign]
                base_status(), broker_type=acct, mode_label=DEFAULT_ACCOUNT_LABELS[acct], message="OK"
            )

    def broker_status_texts(self) -> list[str]:
        if self.live is None:  # the real PaperBroker (US or TW)
            return human_strings(self.eng.get_broker_status())
        return []  # StrictLiveBroker is a test double; real broker labels are covered by a dedicated test

    def at(self, session: str, day: str) -> None:
        sess = real_session(self.market, session, day)
        self.eng.get_market_session = lambda *_a, **_k: sess

    def capture(self, fn, *args, **kwargs) -> Any:
        """Run a call; keep its result or the error message it raised (both are shown to the user)."""
        try:
            res = fn(*args, **kwargs)
        except ValueError as exc:
            self.extra.append(str(exc))
            return None
        self.extra.append(res)
        if isinstance(res, list):
            self.events += [e for e in res if isinstance(e, dict)]
        return res

    def all_texts(self) -> list[str]:
        texts = human_strings(self.texts()) + human_strings(self.extra)
        texts += human_strings(self.eng.get_market_session())
        texts += self.broker_status_texts()
        return texts

    def assert_semantics(self) -> None:
        texts = self.all_texts()
        assert texts, "flow produced no user-visible text"
        assert semantic_violations(texts, self.acct) == []


def _spot(sym: str, action: str, px: float, qty: int = 10, **kw: Any) -> SpotOrderRequest:
    return SpotOrderRequest(symbol=sym, action=action, quantity=qty, order_type="LMT", limit_price=px, **kw)


# ---------------------------------------------------------------- dynamic flows (every account)


@pytest.mark.parametrize("acct", ALL_ACCOUNTS)
def test_bot_lifecycle_texts_match_market(tmp_path: Path, acct: str) -> None:
    rig = _SemRig(tmp_path, acct)
    req = dict(
        symbol=rig.sym, anchor_mode="deep_dip", budget_usd=100_000.0, tranche_weights=[25, 31, 44],
        buy_drops_pct=[0, 10, 20], tp1_pct=20.0, tp2_pct=30.0, trailing_stop_pct=10.0,
    )
    rig.capture(rig.eng.preview_bot, PreviewBotRequest(**req, reference_high=100.0))
    bot = rig.eng.create_bot(CreateBotRequest(**req, immediate_first_tranche=True))
    rig.extra.append(bot)
    rig.events += rig.eng.evaluate_all_bots()  # after hours: first tranche queued for the next session
    rig.at("rth", MON)
    rig.events += rig.eng.process_compensation_queue() + rig.eng.evaluate_all_bots()
    rig.fill_open()
    assert rig.db.get_bot(bot.id).total_shares > 0
    rig.price(rig.sym, 89.5)
    rig.events += rig.eng.evaluate_all_bots()
    rig.fill_open()
    rig.events += rig.eng.evaluate_all_bots()
    rig.at("rth", TUE)
    held = rig.db.get_bot(bot.id)
    rig.price(rig.sym, round(held.tp_tiers[0].target_price + 1))
    rig.events += rig.eng.evaluate_all_bots()
    rig.fill_open()
    rig.events += rig.eng.evaluate_all_bots()
    rig.price(rig.sym, round(held.tp_tiers[0].target_price * 0.8, 1))  # trailing stop line broken
    rig.events += rig.eng.evaluate_all_bots()
    rig.capture(rig.eng.toggle_bot_pause, bot.id, True)
    rig.capture(rig.eng.toggle_bot_pause, bot.id, False)
    rig.at("after_hours", TUE)
    rig.capture(rig.eng.place_manual_bot_order, bot.id, "SELL", 1, idempotency_key=f"sem-manual-{acct}")
    rig.events += rig.eng.evaluate_all_bots()
    rig.capture(rig.eng.get_dashboard_snapshot)
    rig.assert_semantics()


@pytest.mark.parametrize("acct", ALL_ACCOUNTS)
def test_spot_orders_and_queue_texts_match_market(tmp_path: Path, acct: str) -> None:
    rig = _SemRig(tmp_path, acct)
    rig.capture(rig.eng.preview_spot_order, _spot(rig.sym, "BUY", 96.4))
    rig.capture(rig.eng.place_spot_order, _spot(rig.sym, "BUY", 96.4), idempotency_key="sem-spot-buy-1")
    rig.open_market()
    rig.price(rig.sym, 96.0)
    rig.events += rig.eng.sync_broker_orders()
    rig.fill_open()
    rig.capture(rig.eng.place_spot_order, _spot(rig.sym, "SELL", 99.0, qty=5), idempotency_key="sem-spot-sell-now")
    rig.fill_open()
    rig.at("after_hours", MON)
    rig.capture(rig.eng.place_spot_order, _spot(rig.sym, "SELL", 110.0, qty=5), idempotency_key="sem-spot-sell-1")
    for comp in rig.db.list_compensation_orders(status="queued"):
        rig.capture(rig.eng.cancel_compensation_order, comp.id)
    rig.capture(rig.eng.place_spot_order, _spot(rig.sym, "BUY", 100.0, qty=50_000), idempotency_key="sem-spot-nocash")
    rig.capture(rig.eng.get_dashboard_snapshot)
    rig.assert_semantics()


@pytest.mark.parametrize("acct", ALL_ACCOUNTS)
def test_custom_etf_texts_match_market(tmp_path: Path, acct: str) -> None:
    rig = _SemRig(tmp_path, acct)
    etf = rig.eng.create_custom_etf(
        CreateCustomETFRequest(
            name="語意測試", ticker="SEMTEST", bipartisan_thesis="x",
            constituents=[
                CustomETFConstituentInput(symbol=rig.sym, target_weight_pct=50.0),
                CustomETFConstituentInput(symbol=rig.sym2, target_weight_pct=50.0),
            ],
        )
    )
    rig.extra.append(etf)
    trade = TradeCustomETFRequest(action="BUY", budget_usd=60_000.0)
    rig.capture(rig.eng.preview_custom_etf_trade, etf["id"], trade)
    res = rig.eng.trade_custom_etf(etf["id"], trade, idempotency_key="sem-etf-buy-1")
    assert res["queued"] is True
    rig.events.append({**res, "event": "custom_etf_queued"})
    rig.open_market()
    rig.fill_open()
    rig.capture(
        rig.eng.trade_custom_etf, etf["id"], TradeCustomETFRequest(action="SELL", sell_ratio_pct=50.0),
        idempotency_key="sem-etf-sell-1",
    )
    rig.fill_open()
    rig.capture(rig.eng.list_custom_etfs)
    rig.assert_semantics()


@pytest.mark.parametrize("acct", ALL_ACCOUNTS)
def test_validation_errors_and_status_match_market(tmp_path: Path, acct: str) -> None:
    rig = _SemRig(tmp_path, acct)
    other = "NVDA" if rig.market == "TW" else "2330"
    for call in (
        lambda: rig.eng.place_spot_order(_spot(other, "BUY", 10.0), idempotency_key="sem-wrong-mkt"),
        lambda: rig.eng.create_bot(CreateBotRequest(symbol=other, budget_usd=1000.0)),
    ):
        with pytest.raises(ValueError) as exc:
            call()
        msg = str(exc.value)
        # The message names the rejected ticker (and, on US, points to the TW account); the rest speaks its own market
        rest = msg.replace(other, "").replace("台股數字代號", "").replace("台股帳號", "")
        assert semantic_violations([rest], acct) == []
        assert ("台股帳號" if rig.market == "TW" else "美股帳號") in msg
    rig.capture(rig.eng.get_watchlist)
    rig.capture(rig.eng.get_account_display_label)
    for kind in ("pre_market", "rth", "after_hours"):
        rig.at(kind, MON)
        rig.extra.append(rig.eng.get_market_session())
    rig.assert_semantics()


# ---------------------------------------------------------------- session clock labels


@pytest.mark.parametrize("market", ["TW", "US"])
def test_every_session_label_speaks_its_own_market(market: str) -> None:
    """A full week (incl. a holiday-free weekend) sampled every 10 minutes: no label crosses markets or names a broker."""
    start = datetime(2026, 12, 3, tzinfo=timezone.utc)
    seen: set[str] = set()
    for step in range(0, 7 * 24 * 6):
        sess = get_market_session(market, now_utc=start + timedelta(minutes=10 * step), open_buffer_minutes=2)
        seen.add(sess.label_zh)
        seen.add(sess.next_rth_exec_tw)
    assert len(seen) > 5
    acct = "paper_tw" if market == "TW" else "paper"
    assert semantic_violations(seen, acct) == []
    assert semantic_violations(seen, "ibkr" if market == "US" else "shioaji_tw_live") == []
    assert not any("緩衝" in s for s in seen) if market == "TW" else any("緩衝" in s for s in seen)


# ---------------------------------------------------------------- Telegram templates


_NOTIFIER = Path(__file__).resolve().parents[1] / "notifier.py"
# Events only a TW engine can emit (their emitters are TW-gated): their titles legitimately use TW-only words.
TW_ONLY_EVENTS = frozenset({
    "disposition_buy_hold", "disposition_buy_resumed", "disposition_reserve_failed", "ex_dividend_adjusted",
    "corporate_action_paused", "corporate_action_buy_paused",
})
# Events only SinoPac brokers can emit (CA certificate expiry comes from the Shioaji status only)
SHIOAJI_ONLY_EVENTS = frozenset({"ca_expiry_warning", "ca_expired_alert"})


def _notifier_kinds() -> set[str]:
    tree = ast.parse(_NOTIFIER.read_text(encoding="utf-8"))
    kinds: set[str] = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Compare) and isinstance(node.left, ast.Name) and node.left.id == "kind":
            for comp in node.comparators:
                for c in ast.walk(comp):
                    if isinstance(c, ast.Constant) and isinstance(c.value, str):
                        kinds.add(c.value)
    return kinds


def _neutral_event(kind: str, acct: str, action: str) -> dict[str, Any]:
    order = {
        "symbol": "SYM", "action": action, "quantity": 10, "filled_quantity": 4, "limit_price": 12.5,
        "fill_price": 12.5, "notional_usd": 125.0, "fee_usd": 1.0, "leg_type": "tranche", "broker_order_id": "B-1",
        "note": "N",
    }
    legs = [{"symbol": "SYM", "action": action, "quantity": 10, "limit_price": 12.5, "status": "filled"}]
    return {
        "event": kind, "account_id": acct, "symbol": "SYM", "bot_name": "BOT", "ticker": "TKR", "action": action,
        "order": order, "legs": legs, "item": {"symbol": "SYM", "action": action, "resolution_note": "N"},
        "compensation": {"symbol": "SYM", "action": action, "quantity": 10, "scheduled_open_tw": "SCHED", "reason": "R"},
        "old_price": 12.0, "new_price": 12.5, "planned_qty": 10, "sent_qty": 4, "delta_qty": 1, "held_shares": 10,
        "untradable_minutes": 6,
    }


@pytest.mark.parametrize("acct", ALL_ACCOUNTS)
def test_every_telegram_template_speaks_the_accounts_market(acct: str) -> None:
    kinds = _notifier_kinds()
    assert len(kinds) > 40
    rendered: list[str] = []
    for kind in sorted(kinds):
        if acct not in TW_ACCOUNTS and kind in TW_ONLY_EVENTS:
            continue
        if not acct.startswith("shioaji") and kind in SHIOAJI_ONLY_EVENTS:
            continue
        for action in ("BUY", "SELL"):
            for ev in (_neutral_event(kind, acct, action), {"event": kind, "account_id": acct, "action": action}):
                html = format_event_telegram_html(ev)
                if html:
                    rendered.append(html)
    assert semantic_violations(rendered, acct) == []


@pytest.mark.parametrize("acct, expect", [
    ("shioaji_tw_live", "08:30 起掛出 ROD"), ("paper_tw", "08:30 起掛出 ROD"),
    ("shioaji_live", "美股正規盤開盤後"), ("paper", "美股正規盤開盤後"), ("ibkr", "美股正規盤開盤後"),
])
def test_queued_order_push_describes_its_own_markets_execution(acct: str, expect: str) -> None:
    for kind in ("compensation_queued", "custom_etf_queued"):
        html = format_event_telegram_html(_neutral_event(kind, acct, "BUY")) or ""
        assert expect in html
        assert "／" not in html.split("\n")[1 if kind == "compensation_queued" else 2]  # no "台股…／美股…" mix


def test_order_pushes_never_claim_a_broker_on_paper_or_sinopac_on_ibkr() -> None:
    for acct in ("paper", "paper_tw"):
        html = format_event_telegram_html(_neutral_event("order_submitted", acct, "BUY")) or ""
        assert "模擬委託已掛出" in html and "券商" not in html
    # The SinoPac app only shows real SinoPac orders: never point simulation / paper / IBKR users at it
    for acct, place in (
        ("shioaji_live", "永豐大戶投"), ("shioaji_tw_live", "永豐大戶投"), ("shioaji_sim", "App 歷史委託"),
        ("shioaji_tw_sim", "App 歷史委託"), ("paper", "App 歷史委託"), ("ibkr", "IBKR"),
    ):
        html = format_event_telegram_html(_neutral_event("cancel_failed_alert", acct, "SELL")) or ""
        assert place in html
        assert ("大戶投" in html) == (acct in ("shioaji_live", "shioaji_tw_live"))


def test_ca_expiry_events_can_only_come_from_sinopac_brokers(tmp_path: Path) -> None:
    """The 永豐 CA templates are skipped for paper / IBKR above because no such broker reports CA expiry."""
    from backend.brokers.ibkr_stub import IBKRStubBroker
    from backend.brokers.paper import MarketDataProvider, PaperBroker

    md = MarketDataProvider(enable_live_yahoo=False)
    for broker in (IBKRStubBroker(market_data=md), PaperBroker(market_data=md), PaperBroker(market_data=md, market="TW")):
        st = broker.get_status()
        assert not getattr(st, "ca_expiry_warning", False)
    ibkr_texts = human_strings(IBKRStubBroker(market_data=md).get_status())
    assert semantic_violations(ibkr_texts, "ibkr") == []
    for mkt, acct in (("US", "paper"), ("TW", "paper_tw")):
        texts = human_strings(PaperBroker(market_data=md, market=mkt).get_status())
        assert texts and semantic_violations(texts, acct) == []


# ---------------------------------------------------------------- static guards on current copy

_BACKEND = Path(__file__).resolve().parents[1]
_FRONTEND_SRC = _BACKEND.parent / "frontend" / "src"
# Retired mechanisms: they may survive in comments or as labels of legacy history rows, never as current copy.
RETIRED_PHRASES = (
    "開盤 2 分鐘緩衝", "開盤2分鐘緩衝", "09:02", "零股 09:00 才", "零股09:00才", "最低手續費拆合單", "拆合單", "省 NT$19",
    "波動煞車", "接刀煞車", "急漲煞車", "3 次重掛", "三次重掛", "重掛上限", "急跌逾 8%", "停止追殺", "15 分鐘無成交",
    "T+0 可當沖", "可當沖", "今日買進無法賣", "開盤跳漲逾 2%",
    "台股 08:30 掛 ROD／美股",  # one sentence describing both markets at once
)
# "跳空撤單" is deliberately absent: it survives only as the label of legacy history rows (rendered as 舊版).


def _py_user_strings(path: Path) -> list[tuple[int, str]]:
    tree = ast.parse(path.read_text(encoding="utf-8"))
    docstrings = {
        id(n.body[0].value)
        for n in ast.walk(tree)
        if isinstance(n, (ast.Module, ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef))
        and n.body and isinstance(n.body[0], ast.Expr) and isinstance(n.body[0].value, ast.Constant)
    }
    return [
        (n.lineno, n.value) for n in ast.walk(tree)
        if isinstance(n, ast.Constant) and isinstance(n.value, str) and id(n) not in docstrings
    ]


_TS_BLOCK_COMMENT = re.compile(r"/\*.*?\*/", re.S)
_TS_LINE_COMMENT = re.compile(r"(^|\s)//.*$")


def _ts_code_without_comments(path: Path) -> str:
    """Source without block / line comments (line counts preserved; `//` inside URLs or strings is kept)."""
    src = _TS_BLOCK_COMMENT.sub(lambda m: "\n" * m.group(0).count("\n"), path.read_text(encoding="utf-8"))
    return "\n".join(_TS_LINE_COMMENT.sub("", line) for line in src.splitlines())


def test_retired_rules_never_reappear_in_backend_copy() -> None:
    bad: list[str] = []
    for path in sorted(_BACKEND.rglob("*.py")):
        if ".venv" in path.parts or "tests" in path.parts or "__pycache__" in path.parts:
            continue
        for ln, s in _py_user_strings(path):
            for p in RETIRED_PHRASES:
                if p in s:
                    bad.append(f"{path.relative_to(_BACKEND)}:{ln} [{p}] {s[:120]}")
    assert bad == []


def test_retired_rules_never_reappear_in_frontend_copy() -> None:
    bad: list[str] = []
    for path in sorted(list(_FRONTEND_SRC.rglob("*.ts")) + list(_FRONTEND_SRC.rglob("*.tsx"))):
        code = _ts_code_without_comments(path)
        for i, line in enumerate(code.splitlines(), 1):
            for p in RETIRED_PHRASES:
                if p in line:
                    bad.append(f"{path.relative_to(_FRONTEND_SRC)}:{i} [{p}] {line.strip()[:120]}")
    assert bad == []
