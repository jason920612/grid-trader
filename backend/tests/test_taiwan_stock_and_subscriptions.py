"""Comprehensive tests for Taiwan stock (TWSE/TPEx) support, minimum-cost lot/odd-lot
optimization, Shioaji TW adapter, streaming subscription traffic optimization (US & TW),
and 7-account US+TW isolation & combined live net worth.
"""

from __future__ import annotations

import time
import types
from datetime import date, datetime, timezone
from decimal import Decimal
from pathlib import Path
from unittest.mock import MagicMock

import pytest
from fastapi.testclient import TestClient

from backend.brokers.base import BrokerOrderRequest
from backend.brokers.paper import MarketDataProvider, PaperBroker
from backend.brokers.shioaji_tw import ShioajiTWBroker
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.database import Database, account_currency, account_market
from backend.engine.account_manager import AccountManager
from backend.engine.calculator import (
    compute_tw_order_fees,
    is_tw_bond_etf,
    is_tw_etf,
    optimize_tw_order_legs,
    round_tw_price,
    tw_tick_size,
)
from backend.engine.market_hours import (
    TW_TZ,
    get_market_session,
    get_tw_market_session,
    is_tw_equity_fill_unsettled,
    is_twse_holiday,
    tw_equity_fill_settlement_date,
)
from backend.engine.strategy_engine import StrategyEngine
from backend.models import (
    AppSettings,
    CreateBotRequest,
    CreateCustomETFRequest,
    CustomETFConstituentInput,
    PoolAllocation,
    SpotOrderRequest,
    TradeCustomETFRequest,
)


# ============================================================================
# 1. Taiwan Market Hours, TWSE Holidays (2025-2027) & T+2 Settlement
# ============================================================================


def test_tw_market_hours_holidays_and_t2_settlement():
    # Known TWSE holidays in 2025, 2026, 2027
    assert is_twse_holiday(date(2025, 1, 28))  # 2025 除夕
    assert is_twse_holiday(date(2026, 2, 16))  # 2026 除夕
    assert is_twse_holiday(date(2026, 10, 9))  # 2026 國慶補假
    assert is_twse_holiday(date(2027, 2, 5))   # 2027 除夕
    assert not is_twse_holiday(date(2026, 10, 8))  # Normal Thursday

    # Wave 2 (B7): before 08:30 nothing is sent; 08:30–09:00 pre-open auction already sends real ROD limits
    s_early = get_tw_market_session(now_utc=datetime(2026, 10, 8, 8, 20, tzinfo=TW_TZ).astimezone(timezone.utc))
    assert s_early.session == "pre_market" and s_early.can_execute_rth_now is False
    dt_pre = datetime(2026, 10, 8, 8, 50, tzinfo=TW_TZ).astimezone(timezone.utc)
    s_pre = get_tw_market_session(now_utc=dt_pre, open_buffer_minutes=2)
    assert s_pre.session == "pre_market"
    assert s_pre.is_preopen_digest_window is True
    assert s_pre.can_execute_rth_now is True and s_pre.is_preopen_auction is True
    assert s_pre.market == "TW"

    # Wave 2 (B7): no 2-minute open buffer on TW — 09:01 is regular trading (the setting only applies to US)
    dt_buf = datetime(2026, 10, 8, 9, 1, tzinfo=TW_TZ).astimezone(timezone.utc)
    s_buf = get_tw_market_session(now_utc=dt_buf, open_buffer_minutes=2)
    assert s_buf.session == "rth"
    assert s_buf.is_rth is True
    assert s_buf.is_open_buffer is False
    assert s_buf.can_execute_rth_now is True

    # RTH 10:15 TW -> rth & executable
    dt_rth = datetime(2026, 10, 8, 10, 15, tzinfo=TW_TZ).astimezone(timezone.utc)
    s_rth = get_market_session("TW", now_utc=dt_rth, open_buffer_minutes=2)
    assert s_rth.session == "rth"
    assert s_rth.can_execute_rth_now is True
    assert s_rth.effective_et_date_str == "2026-10-08"

    # After hours 13:35 TW -> next send skips Fri 2026-10-09 holiday + weekend -> Mon 2026-10-12 08:30 (pre-open)
    dt_ah = datetime(2026, 10, 8, 13, 35, tzinfo=TW_TZ).astimezone(timezone.utc)
    s_ah = get_tw_market_session(now_utc=dt_ah, open_buffer_minutes=2)
    assert s_ah.session == "after_hours"
    assert "10/12 08:30" in s_ah.next_rth_exec_tw

    # Holiday 2026-10-09 10:00 TW -> holiday
    dt_hol = datetime(2026, 10, 9, 10, 0, tzinfo=TW_TZ).astimezone(timezone.utc)
    s_hol = get_tw_market_session(now_utc=dt_hol, open_buffer_minutes=2)
    assert s_hol.session == "holiday"
    assert s_hol.can_execute_rth_now is False

    # TW T+2 settlement skipping Fri 2026-10-09 holiday & weekend:
    # Trade Thu 2026-10-08 -> T+1 = Mon 10/12 -> T+2 = Tue 10/13
    fill_iso = datetime(2026, 10, 8, 10, 0, tzinfo=TW_TZ).astimezone(timezone.utc).isoformat()
    assert tw_equity_fill_settlement_date(fill_iso) == date(2026, 10, 13)
    # On Mon 10/12, both BUY & SELL are still unsettled
    mon_utc = datetime(2026, 10, 12, 11, 0, tzinfo=TW_TZ).astimezone(timezone.utc)
    assert is_tw_equity_fill_unsettled(fill_iso, "BUY", now_utc=mon_utc) is True
    assert is_tw_equity_fill_unsettled(fill_iso, "SELL", now_utc=mon_utc) is True
    # On Tue 10/13 (T+2 day): SELL is settled (< settle_d False), BUY stays conservative (<= settle_d True)
    tue_utc = datetime(2026, 10, 13, 11, 0, tzinfo=TW_TZ).astimezone(timezone.utc)
    assert is_tw_equity_fill_unsettled(fill_iso, "SELL", now_utc=tue_utc) is False
    assert is_tw_equity_fill_unsettled(fill_iso, "BUY", now_utc=tue_utc) is True
    # On Wed 10/14 (T+3): both settled
    wed_utc = datetime(2026, 10, 14, 11, 0, tzinfo=TW_TZ).astimezone(timezone.utc)
    assert is_tw_equity_fill_unsettled(fill_iso, "BUY", now_utc=wed_utc) is False


# ============================================================================
# 2. TW Tick Ladder & Minimum-Cost Common / IntradayOdd Optimizer
# ============================================================================


def test_tw_tick_ladder_and_etf_detection():
    assert is_tw_etf("0050") is True
    assert is_tw_etf("00878") is True
    assert is_tw_etf("00679B") is True
    assert is_tw_etf("2330") is False
    assert is_tw_bond_etf("00679B") is True
    assert is_tw_bond_etf("0050") is False

    # Stock tick brackets: <10: 0.01, <50: 0.05, <100: 0.1, <500: 0.5, <1000: 1.0, >=1000: 5.0
    assert tw_tick_size(9.5, False) == 0.01
    assert tw_tick_size(25.0, False) == 0.05
    assert tw_tick_size(75.0, False) == 0.10
    assert tw_tick_size(250.0, False) == 0.50
    assert tw_tick_size(850.0, False) == 1.00
    assert tw_tick_size(1050.0, False) == 5.00

    # ETF tick brackets: <50: 0.01, >=50: 0.05
    assert tw_tick_size(22.80, True) == 0.01
    assert tw_tick_size(192.50, True) == 0.05

    # Price snapping & ±10% price limit clamp
    assert round_tw_price(1053.0, "2330", "down") == 1050.0
    assert round_tw_price(1051.0, "2330", "up") == 1055.0
    assert round_tw_price(192.53, "0050", "nearest") == 192.55
    assert round_tw_price(99.98, "2317", "up") == 100.0
    assert round_tw_price(1200.0, "2330", "nearest", limit_down=945.0, limit_up=1155.0) == 1155.0
    assert round_tw_price(900.0, "2330", "nearest", limit_down=945.0, limit_up=1155.0) == 945.0


def test_minimum_cost_tw_lot_optimizer_all_scenarios():
    # Wave 2 (B4): ONE split rule — whole lots as Common + remainder as one IntradayOdd. Never moves whole lots onto
    # the thin odd-lot book to save the NT$20 minimum fee (saved_fee_twd is always 0).
    p1 = optimize_tw_order_legs("BUY", 1000, 22.80, "00878")
    assert p1["strategy"] == "single_common"
    assert [(l["quantity"], l["order_lot"]) for l in p1["legs"]] == [(1000, "Common")]
    assert p1["total_commission_twd"] == 20.0
    assert p1["saved_fee_twd"] == 0.0

    p2 = optimize_tw_order_legs("BUY", 1500, 37.50, "0056")
    assert p2["strategy"] == "common_plus_odd"
    assert [(l["quantity"], l["order_lot"]) for l in p2["legs"]] == [(1000, "Common"), (500, "IntradayOdd")]
    assert p2["total_commission_twd"] == 25.0
    assert p2["saved_fee_twd"] == 0.0

    p3 = optimize_tw_order_legs("BUY", 2000, 22.80, "00878")
    assert p3["strategy"] == "single_common"
    assert [(l["quantity"], l["order_lot"]) for l in p3["legs"]] == [(2000, "Common")]
    assert p3["saved_fee_twd"] == 0.0

    # Scenario D: 00878 @ NT$22.80, 4,000 shares (notional NT$91,200 > NT$70,175 breakeven)
    # Common 4,000 raw commission = NT$25.99 -> floor NT$25 (> NT$20 min fee), stays 1 single Common order!
    p4 = optimize_tw_order_legs("BUY", 4000, 22.80, "00878")
    assert p4["strategy"] == "single_common"
    assert [(l["quantity"], l["order_lot"]) for l in p4["legs"]] == [(4000, "Common")]
    assert p4["total_commission_twd"] == 25.0
    assert p4["saved_fee_twd"] == 0.0

    # Scenario E: 2330 @ NT$1,050, 1,000 shares -> stays single Common (anti-micro-split guard!)
    p5 = optimize_tw_order_legs("BUY", 1000, 1050.0, "2330")
    assert p5["strategy"] == "single_common"
    assert [(l["quantity"], l["order_lot"]) for l in p5["legs"]] == [(1000, "Common")]
    assert p5["total_commission_twd"] == 299.0

    # Scenario F: 2330 @ NT$1,050, 1,250 shares -> Common 1,000 (NT$299) + IntradayOdd 250 (NT$74) = NT$373
    p6 = optimize_tw_order_legs("BUY", 1250, 1050.0, "2330")
    assert p6["strategy"] == "common_plus_odd"
    assert [(l["quantity"], l["order_lot"]) for l in p6["legs"]] == [
        (1000, "Common"),
        (250, "IntradayOdd"),
    ]
    assert p6["total_commission_twd"] == 373.0

    # SELL transaction taxes: stock 0.3%, equity ETF 0.1%, bond ETF 0.0%
    fb_stock = compute_tw_order_fees("SELL", 1000, 1000.0, "2330")
    assert fb_stock.tax_usd == 3000.0
    assert fb_stock.currency == "TWD"

    fb_etf = compute_tw_order_fees("SELL", 1000, 200.0, "0050")
    assert fb_etf.tax_usd == 200.0

    fb_bond = compute_tw_order_fees("SELL", 1000, 30.0, "00679B")
    assert fb_bond.tax_usd == 0.0

    # MKT / IOC / FOK reject odd / non-1000-multiple shares
    with pytest.raises(ValueError, match="1,000 股整數倍"):
        optimize_tw_order_legs("BUY", 500, 22.80, "00878", order_type="MKT", tif="ROD")
    with pytest.raises(ValueError, match="1,000 股整數倍"):
        optimize_tw_order_legs("BUY", 1500, 22.80, "00878", order_type="LMT", tif="IOC")
    # Valid Common IOC passes cleanly
    p_ioc = optimize_tw_order_legs("BUY", 1000, 22.80, "00878", order_type="LMT", tif="IOC")
    assert [(l["quantity"], l["order_lot"]) for l in p_ioc["legs"]] == [(1000, "Common")]


# ============================================================================
# 3. End-to-End TW Paper Engine: Multi-Leg Spot, Bot, Custom ETF & Compensation
# ============================================================================


def _make_tw_paper_engine(tmp_path: Path) -> StrategyEngine:
    mgr = AccountManager(db_path=tmp_path / "grid.db", enable_live_yahoo=False)
    return mgr.get_account("paper_tw").engine


def test_tw_spot_multi_leg_splitting_and_idempotency(tmp_path: Path):
    eng = _make_tw_paper_engine(tmp_path)
    eng.market_data.set_override("00878", 22.80)
    # Wave 2 (A10/B4): 1,200 shares = 1,000 Common + 200 IntradayOdd, both sent in one go
    req = SpotOrderRequest(symbol="00878", action="BUY", quantity=1200, order_type="LMT", limit_price=22.80, tif="ROD")
    res1 = eng.place_spot_order(req, idempotency_key="spot-tw-00878-1200")
    assert res1["filled"] is True
    assert res1["split_legs_count"] == 2
    assert [o["quantity"] for o in res1["split_orders"]] == [1000, 200]
    assert res1["tw_lot_plan"]["strategy"] == "common_plus_odd"
    assert res1["tw_lot_plan"]["saved_fee_twd"] == 0.0
    pos = eng.db.get_manual_position("00878")
    assert pos is not None and pos.shares == 1200

    res_replay = eng.place_spot_order(req, idempotency_key="spot-tw-00878-1200")
    assert res_replay["idempotent_replay"] is True
    assert res_replay["split_legs_count"] == 2
    assert sum(o["quantity"] for o in res_replay["split_orders"]) == 1200
    assert eng.db.get_manual_position("00878").shares == 1200


def test_tw_bot_multi_leg_tranche_and_tp_execution(tmp_path: Path):
    eng = _make_tw_paper_engine(tmp_path)
    eng.market_data.set_override("00878", 22.80)

    # Create a full-auto TW wide-grid bot with NT$100,000 budget (35% T1 = NT$35,000 -> ~1,535 shares!)
    # 1,535 shares @ NT$22.80 -> splits into 2 IntradayOdd legs (768 + 767) instead of Common + Odd!
    bot = eng.create_bot(
        CreateBotRequest(
            name="00878 台灣高息寬網格",
            symbol="00878",
            strategy_type="wide_grid",
            budget_usd=100_000.0,
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            reference_high=22.80,
            tranche_weights=[35.0, 35.0, 30.0],
            buy_drops_pct=[0.0, 5.0, 10.0],
            tp1_pct=10.0,
            tp2_pct=20.0,
            skim_ratio_pct=50.0,
        )
    )
    t1_target = bot.tranches[0].planned_shares
    assert t1_target > 1000  # non-multiple of 1,000 shares!

    # Wave 2 (A5/A10): TW rests a real ROD at the T1 price with whole lots + odd remainder sent together
    eng._t0_locked = lambda **_k: 0  # this test is about the split, not the T+1 lock (covered in test_phase19_p1)
    eng.evaluate_all_bots()
    bot_after_buy = eng.db.get_bot(bot.id)
    assert bot_after_buy is not None
    assert bot_after_buy.total_shares == t1_target
    assert bot_after_buy.tranches[0].status == "filled"
    buy_qtys = sorted(o.quantity for o in eng.db.list_orders() if o.action == "BUY")
    assert buy_qtys == sorted([1000, t1_target - 1000])

    # TP1 / TP2 now rest as real ROD sell orders at their targets; a +16% move fills TP1
    assert any(o.action == "SELL" and o.status == "submitted" for o in eng.db.list_orders())
    eng.market_data.set_override("00878", 26.50)
    eng.evaluate_all_bots()
    bot_after_tp = eng.db.get_bot(bot.id)
    assert bot_after_tp is not None
    assert bot_after_tp.total_shares < t1_target
    assert bot_after_tp.skimmed_profit_usd > 0


def test_tw_custom_etf_buy_and_offhours_compensation_flush(tmp_path: Path):
    eng = _make_tw_paper_engine(tmp_path)
    eng.market_data.set_override("2330", 1000.0)
    eng.market_data.set_override("00878", 22.80)

    etf = eng.create_custom_etf(
        CreateCustomETFRequest(
            name="台股核心自組",
            ticker="TWCORE",
            bipartisan_thesis="台積電 + 00878",
            constituents=[
                CustomETFConstituentInput(symbol="2330", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="00878", target_weight_pct=50.0),
            ],
        )
    )

    # Force off-hours compensation mode by enabling enforce_rth_in_paper and mocking TW session as after_hours
    eng.db.save_settings(eng.db.get_settings().model_copy(update={"enforce_rth_in_paper": True}))
    import backend.engine.strategy_engine as se_mod

    orig_session_fn = se_mod.get_market_session

    def _fake_after_hours(market="US", now_utc=None, open_buffer_minutes=2):
        dt = datetime(2026, 10, 8, 15, 0, tzinfo=TW_TZ).astimezone(timezone.utc)
        return orig_session_fn("TW", now_utc=dt, open_buffer_minutes=open_buffer_minutes)

    def _fake_rth(market="US", now_utc=None, open_buffer_minutes=2):
        dt = datetime(2026, 10, 8, 10, 30, tzinfo=TW_TZ).astimezone(timezone.utc)
        return orig_session_fn("TW", now_utc=dt, open_buffer_minutes=open_buffer_minutes)

    try:
        se_mod.get_market_session = _fake_after_hours
        res_q = eng.trade_custom_etf(
            etf["id"],
            TradeCustomETFRequest(
                action="BUY",
                budget_usd=60_000.0,
                order_type="LMT",
                tif="ROD",
            ),
            idempotency_key="tw-etf-offhours-1",
        )
        assert res_q["queued"] is True
        assert len(eng.db.list_compensation_orders(status="queued")) == 2

        # Flush during RTH -> 00878 leg (~1,315 shares) auto-splits into cost-optimized odd lots & fills completely!
        se_mod.get_market_session = _fake_rth
        flush_res = eng.process_compensation_queue(force_simulate_open=True)
        assert len(flush_res) >= 2

        etf_after = eng.db.get_custom_etf(etf["id"])
        assert etf_after is not None
        by_sym = {c.symbol: c for c in etf_after.constituents}
        assert by_sym["2330"].shares > 0
        assert by_sym["00878"].shares > 1000  # full multi-leg fill credited to Custom ETF!
    finally:
        se_mod.get_market_session = orig_session_fn


# ============================================================================
# 4. ShioajiTWBroker: S-Account, Lot Routing, *1000 Normalization & Streaming
# ============================================================================


def _build_fake_shioaji_sdk():
    """Minimal mock of Shioaji v1.8.0 SDK supporting both TW (S) and US (H) streaming & orders."""
    sj = types.SimpleNamespace()
    action_ns = types.SimpleNamespace(Buy="Buy", Sell="Sell")
    price_type_ns = types.SimpleNamespace(LMT="LMT", MKT="MKT")
    order_type_ns = types.SimpleNamespace(ROD="ROD", IOC="IOC", FOK="FOK")
    order_lot_ns = types.SimpleNamespace(Common="Common", IntradayOdd="IntradayOdd")
    order_cond_ns = types.SimpleNamespace(Cash="Cash")
    unit_ns = types.SimpleNamespace(Share="Share", Common="Common")
    quote_type_ns = types.SimpleNamespace(Tick="Tick")
    quote_ver_ns = types.SimpleNamespace(v1="v1")
    sj.Action = action_ns
    sj.StockPriceType = price_type_ns
    sj.OrderType = order_type_ns
    sj.StockOrderLot = order_lot_ns
    sj.StockOrderCond = order_cond_ns
    sj.Unit = unit_ns
    sj.QuoteType = quote_type_ns
    sj.QuoteVersion = quote_ver_ns
    sj.StockOrder = lambda **kw: types.SimpleNamespace(**kw)
    sj.Order = sj.StockOrder
    sj.constant = types.SimpleNamespace(
        Action=action_ns,
        StockPriceType=price_type_ns,
        OrderType=order_type_ns,
        StockOrderLot=order_lot_ns,
        StockOrderCond=order_cond_ns,
        Unit=unit_ns,
        QuoteType=quote_type_ns,
        QuoteVersion=quote_ver_ns,
    )
    return sj


class _FakeContracts:
    def __init__(self, tw_map: dict[str, Any], us_map: dict[str, Any]):
        self._tw = tw_map
        self._us = us_map
        self.Stocks = types.SimpleNamespace(TSE=tw_map, OTC={}, OES={})

    def get(self, symbol: str, region: str = "TW"):
        if str(region).upper() == "US":
            return self._us.get(symbol.upper())
        return self._tw.get(symbol.upper())


class _FakeShioajiAPI:
    def __init__(self, *, signed: bool = True, ca_ok: bool = True):
        self.signed = signed
        self.ca_ok = ca_ok
        self.stock_account = types.SimpleNamespace(
            account_id="9809999",
            account_type="S",
            signed=signed,
        )
        self.subbrokerage_account = types.SimpleNamespace(
            account_id="H-888888",
            account_type="H",
            signed=signed,
        )
        self._contracts_tw: dict[str, Any] = {}
        self._contracts_us: dict[str, Any] = {}
        self.contracts = _FakeContracts(self._contracts_tw, self._contracts_us)
        self.subscribe = MagicMock()
        self.unsubscribe = MagicMock()
        self.quote = types.SimpleNamespace(
            subscribe=self.subscribe,
            unsubscribe=self.unsubscribe,
            set_event_callback=MagicMock(),
        )
        self.tick_cb = None
        self.us_tick_cb = None
        self.order_cb = None
        self.placed_orders: list[tuple[Any, Any]] = []
        self.snapshots_calls: int = 0
        self.update_status_calls: int = 0
        self.usage_calls: int = 0
        self.trades: list[Any] = []
        self.positions_tw: list[Any] = []
        self.balance_tw = types.SimpleNamespace(acc_balance=500_000.0, status="Fetched")
        self.settlements_tw = [
            types.SimpleNamespace(date="2026-10-12", amount=-10_000.0, T=1),
            types.SimpleNamespace(date="2026-10-13", amount=25_000.0, T=2),
        ]

    def ensure_tw_contract(self, code: str, ref: float = 100.0, limit_up: float = 110.0, limit_down: float = 90.0):
        c = types.SimpleNamespace(
            code=code,
            symbol=code,
            reference=ref,
            limit_up=limit_up,
            limit_down=limit_down,
        )
        self._contracts_tw[code] = c
        return c

    def ensure_us_contract(self, code: str):
        c = types.SimpleNamespace(code=code, symbol=code)
        self._contracts_us[code] = c
        return c

    def login(self, api_key: str, secret_key: str):
        return [self.stock_account, self.subbrokerage_account]

    def activate_ca(self, ca_path: str, ca_passwd: str, person_id: str | None = None):
        return self.ca_ok

    def logout(self):
        return True

    def set_order_callback(self, cb):
        self.order_cb = cb

    def set_on_tick_stk_v1_callback(self, cb):
        self.tick_cb = cb

    def set_on_tick_stk_us_v1_callback(self, cb):
        self.us_tick_cb = cb

    def set_session_down_callback(self, cb):
        self.session_down_cb = cb

    def Order(self, **kwargs):
        return types.SimpleNamespace(**kwargs)

    def place_order(self, contract, order):
        self.placed_orders.append((contract, order))
        oid = f"TW-{len(self.placed_orders)}"
        order_obj = types.SimpleNamespace(
            id=oid,
            action=getattr(order, "action", "Buy"),
            quantity=getattr(order, "quantity", 1),
            price=getattr(order, "price", 100.0),
            order_lot=getattr(order, "order_lot", "Common"),
        )
        trade = types.SimpleNamespace(
            contract=contract,
            order=order_obj,
            status=types.SimpleNamespace(id=oid, status="Submitted", deals=[]),
        )
        self.trades.append(trade)
        return trade

    def update_status(self, account=None):
        self.update_status_calls += 1

    def list_trades(self):
        return list(self.trades)

    def list_positions(self, account=None, unit=None):
        return list(self.positions_tw)

    def account_balance(self, account=None):
        return self.balance_tw

    def settlements(self, account=None):
        return list(self.settlements_tw)

    def snapshots(self, contracts):
        self.snapshots_calls += 1
        out = []
        # Naive Asia/Taipei epoch nanoseconds: 2026-10-08 10:00:00 TW treated naively as UTC epoch by Shioaji!
        naive_tw_sec = datetime(2026, 10, 8, 10, 0, 0, tzinfo=timezone.utc).timestamp()
        for c in contracts:
            out.append(
                types.SimpleNamespace(
                    code=c.code,
                    close=1050.0 if c.code == "2330" else 22.80,
                    open=1040.0 if c.code == "2330" else 22.50,
                    high=1055.0 if c.code == "2330" else 23.00,
                    low=1035.0 if c.code == "2330" else 22.40,
                    change_rate=1.25,
                    ts=int(naive_tw_sec * 1e9),
                )
            )
        return out

    def usage(self):
        self.usage_calls += 1
        return types.SimpleNamespace(
            connections=1,
            bytes=10 * 1024 * 1024,
            limit_bytes=500 * 1024 * 1024,
            remaining_bytes=490 * 1024 * 1024,
        )


def test_shioaji_tw_broker_connect_guards_orders_normalization_and_balance(monkeypatch):
    fake_sj = _build_fake_shioaji_sdk()
    fake_api = _FakeShioajiAPI(signed=False)
    fake_sj.Shioaji = lambda simulation=True: fake_api

    md = MarketDataProvider(enable_live_yahoo=False, market="TW")
    # 1. Live mode blocks unsigned S account
    live_settings = AppSettings(
        broker_type="shioaji_tw_live",
        shioaji_simulation=False,
        shioaji_api_key="K",
        shioaji_secret_key="S",
        shioaji_ca_path="/tmp/fake.pfx",
        shioaji_ca_password="pw",
    )
    b_unsigned = ShioajiTWBroker(live_settings, md)
    monkeypatch.setattr(ShioajiTWBroker, "_import_shioaji", staticmethod(lambda: fake_sj))
    st_unsigned = b_unsigned.connect()
    assert st_unsigned.connected is False
    assert "signed=False" in st_unsigned.message

    # 2. Live signed S account connects cleanly
    fake_api_ok = _FakeShioajiAPI(signed=True)
    fake_api_ok.ensure_tw_contract("2330", ref=1050.0, limit_up=1155.0, limit_down=945.0)
    fake_api_ok.ensure_tw_contract("00878", ref=22.80, limit_up=25.05, limit_down=20.55)
    fake_sj.Shioaji = lambda simulation=True: fake_api_ok

    b = ShioajiTWBroker(live_settings, md)
    st = b.connect()
    assert st.connected is True
    assert st.market == "TW"
    assert st.currency == "TWD"

    # 3. Order lot routing: 2,000 shares -> Common (quantity = 2 lots!); 500 shares -> IntradayOdd (quantity = 500 shares!)
    r_common = b.place_order(
        BrokerOrderRequest(symbol="2330", action="BUY", quantity=2000, order_type="LMT", limit_price=1053.0, tif="ROD")
    )
    assert r_common.status == "submitted"
    _, ord_common = fake_api_ok.placed_orders[-1]
    assert ord_common.order_lot == "Common"
    assert ord_common.quantity == 2  # 2,000 shares == 2 lots!
    assert ord_common.price == 1050.0  # Snapped to valid NT$5 tick (direction="down" for BUY)!

    r_odd = b.place_order(
        BrokerOrderRequest(symbol="00878", action="BUY", quantity=500, order_type="LMT", limit_price=22.80, tif="ROD")
    )
    assert r_odd.status == "submitted"
    _, ord_odd = fake_api_ok.placed_orders[-1]
    assert ord_odd.order_lot == "IntradayOdd"
    assert ord_odd.quantity == 500

    # Non-atomic share quantity (e.g., 1,250) rejected at adapter boundary (StrategyEngine must split first!)
    r_bad = b.place_order(
        BrokerOrderRequest(symbol="2330", action="BUY", quantity=1250, order_type="LMT", limit_price=1050.0, tif="ROD")
    )
    assert r_bad.status == "rejected"

    # 4. * 1000 Common trade/deal share normalization!
    common_trade = fake_api_ok.trades[0]
    common_trade.status.status = "Filled"
    common_trade.status.deals = [types.SimpleNamespace(price=1050.0, quantity=2)]
    updates = b.sync_open_orders([r_common.broker_order_id], force=True)
    assert r_common.broker_order_id in updates
    upd = updates[r_common.broker_order_id]
    assert upd.status == "filled"
    assert upd.filled_qty == 2000  # 2 lots * 1000 = 2,000 shares!
    assert upd.avg_fill_price == 1050.0

    # 5. Unit.Share positions + TWD balance + T+2 settlements
    fake_api_ok.positions_tw = [
        types.SimpleNamespace(code="2330", quantity=2000, price=1050.0, last_price=1060.0)
    ]
    pos_list = b.list_positions()
    assert len(pos_list) == 1
    assert pos_list[0].symbol == "2330"
    assert pos_list[0].quantity == 2000

    bal = b.get_account_balance()
    assert bal is not None
    assert bal.currency == "TWD"
    assert bal.total_cash_usd == 500_000.0
    assert bal.available_cash_usd == 500_000.0
    assert bal.pending_payable_usd == 10_000.0
    assert bal.pending_receivable_usd == 25_000.0
    assert bal.pending_settlement_usd == 15_000.0
    assert bal.settlement_verified is True

    # 6. Taipei naive Snapshot.ts -> exact UTC timestamp (10:00:00 TW == 02:00:00 UTC)
    q = b.get_quote("2330")
    assert q.source == "shioaji_tw"
    assert q.price == 1050.0
    assert "T02:00:00" in q.timestamp


def test_shioaji_tw_streaming_subscription_simtrade_skip_and_traffic_optimization(monkeypatch):
    fake_sj = _build_fake_shioaji_sdk()
    fake_api = _FakeShioajiAPI(signed=True)
    for idx in range(160):
        fake_api.ensure_tw_contract(f"{2000 + idx}", ref=100.0)
    fake_sj.Shioaji = lambda simulation=True: fake_api

    md = MarketDataProvider(enable_live_yahoo=False, market="TW")
    sim_settings = AppSettings(
        broker_type="shioaji_tw_sim",
        shioaji_simulation=True,
        shioaji_api_key="K",
        shioaji_secret_key="S",
    )
    b = ShioajiTWBroker(sim_settings, md)
    monkeypatch.setattr(ShioajiTWBroker, "_import_shioaji", staticmethod(lambda: fake_sj))
    assert b.connect().connected is True

    # 1. Subscription cap <= 150 + seed-once batched snapshots()
    syms = [f"{2000 + idx}" for idx in range(160)]
    count = b.sync_subscriptions(syms)
    assert count == 150
    assert fake_api.quote.subscribe.call_count == 150
    seed_snap_calls = fake_api.snapshots_calls
    assert seed_snap_calls >= 1

    # 2. Streaming tick updates cache with ZERO snapshots() calls; simtrade=True MUST be ignored!
    assert fake_api.tick_cb is not None
    fake_api.tick_cb(
        types.SimpleNamespace(
            code="2000",
            close=Decimal("108.5"),
            open=Decimal("100.0"),
            high=Decimal("109.0"),
            low=Decimal("99.5"),
            pct_chg=Decimal("8.5"),
            simtrade=True,  # Pre-open / closing simulated matching MUST NOT overwrite real price!
        )
    )
    q_before = b.get_quote("2000")
    assert q_before.price != 108.5  # simtrade tick was skipped!

    fake_api.tick_cb(
        types.SimpleNamespace(
            code="2000",
            close=Decimal("104.5"),
            open=Decimal("100.0"),
            high=Decimal("105.0"),
            low=Decimal("99.5"),
            pct_chg=Decimal("4.5"),
            simtrade=False,
        )
    )
    q_stream = b.get_quote("2000")
    assert q_stream.price == 104.5
    assert q_stream.source == "shioaji_tw"
    # Zero additional snapshots() calls when streaming tick is fresh!
    assert fake_api.snapshots_calls == seed_snap_calls

    # 3. LRU unsubscribe when desired symbol set shrinks
    new_count = b.sync_subscriptions(["2000", "2001"])
    assert new_count == 2
    assert fake_api.quote.unsubscribe.call_count == 148

    # 4. Callback-driven sync_open_orders(force=False) skips redundant update_status()!
    r_open = b.place_order(
        BrokerOrderRequest(symbol="2000", action="BUY", quantity=500, order_type="LMT", limit_price=100.0, tif="ROD")
    )
    assert r_open.status == "submitted"
    b.sync_open_orders([r_open.broker_order_id], force=True)
    calls_after_first = fake_api.update_status_calls
    assert calls_after_first >= 1
    b.sync_open_orders([r_open.broker_order_id], force=False)  # Clean + callback registered -> skipped!
    assert fake_api.update_status_calls == calls_after_first
    # Firing order callback marks dirty -> next sync_open_orders(force=False) DOES poll!
    fake_api.order_cb("OrderState.StockOrder", {"status": "Filled"})
    b.sync_open_orders([r_open.broker_order_id], force=False)
    assert fake_api.update_status_calls == calls_after_first + 1

    # 5. Cached api.usage() telemetry (called once within 5-min TTL)
    u1 = b.get_api_usage()
    u2 = b.get_api_usage()
    assert u1 is not None and u1["bytes"] == 10 * 1024 * 1024
    assert u2 == u1
    assert fake_api.usage_calls == 1
    st = b.get_status()
    assert st.subscribed_count == 2
    assert st.subscription_limit == 150
    assert st.usage_bytes == 10 * 1024 * 1024


def test_shioaji_us_streaming_subscription_and_traffic_optimization(monkeypatch):
    fake_sj = _build_fake_shioaji_sdk()
    fake_api = _FakeShioajiAPI(signed=True)
    for sym in ("SMH", "NVDA", "TSM", "QQQ"):
        fake_api.ensure_us_contract(sym)
    fake_sj.Shioaji = lambda simulation=True: fake_api

    md = MarketDataProvider(enable_live_yahoo=False, market="US")
    us_settings = AppSettings(
        broker_type="shioaji_sim",
        shioaji_simulation=True,
        shioaji_api_key="K",
        shioaji_secret_key="S",
    )
    b = ShioajiUSBroker(us_settings, md)
    monkeypatch.setattr(ShioajiUSBroker, "_import_shioaji", staticmethod(lambda: fake_sj))
    assert b.connect().connected is True

    count = b.sync_subscriptions(["SMH", "NVDA", "TSM"])
    assert count == 3
    assert fake_api.quote.subscribe.call_count == 3
    seed_calls = fake_api.snapshots_calls

    # Streaming US tick updates cache with zero extra snapshots() calls!
    assert fake_api.us_tick_cb is not None
    fake_api.us_tick_cb(
        types.SimpleNamespace(
            code="NVDA",
            close=Decimal("142.75"),
            open=Decimal("140.0"),
            high=Decimal("143.0"),
            low=Decimal("139.5"),
            pct_chg=Decimal("2.1"),
            halt=False,
        )
    )
    q = b.get_quote("NVDA")
    assert q.price == 142.75
    assert q.source == "shioaji_us"
    assert fake_api.snapshots_calls == seed_calls

    # Callback-driven sync_open_orders(force=False) skips redundant update_status()!
    b.sync_open_orders([], force=True)
    before = fake_api.update_status_calls
    b.sync_open_orders([], force=False)
    assert fake_api.update_status_calls == before

    # Cached usage telemetry
    u1 = b.get_api_usage()
    assert u1 is not None and u1["limit_bytes"] == 500 * 1024 * 1024
    assert b.get_status().subscribed_count == 3


# ============================================================================
# 5. Seven-Account Isolation, Combined US+TW Global Live Net Worth & Credential Copy
# ============================================================================


def test_seven_accounts_combined_global_live_net_worth_and_safe_credential_copy(tmp_path: Path):
    mgr = AccountManager(db_path=tmp_path / "grid.db", enable_live_yahoo=False)
    assert set(mgr._accounts.keys()) == {
        "paper",
        "shioaji_sim",
        "shioaji_live",
        "ibkr",
        "paper_tw",
        "shioaji_tw_sim",
        "shioaji_tw_live",
    }
    assert account_market("paper_tw") == "TW"
    assert account_currency("paper_tw") == "TWD"
    assert account_market("shioaji_tw_live") == "TW"
    assert account_currency("shioaji_tw_live") == "TWD"
    assert account_market("shioaji_live") == "US"
    assert account_currency("shioaji_live") == "USD"

    # 1. Live confirmation required on BOTH shioaji_live AND shioaji_tw_live
    with pytest.raises(ValueError, match="confirm_live_switch"):
        mgr.switch_account("shioaji_live", confirm_live_switch=False)
    with pytest.raises(ValueError, match="confirm_live_switch"):
        mgr.switch_account("shioaji_tw_live", confirm_live_switch=False)
    mgr.switch_account("shioaji_tw_live", confirm_live_switch=True)
    assert mgr.get_active_account_id() == "shioaji_tw_live"

    # 2. Combined global_live_summary includes BOTH shioaji_live (USD) + shioaji_tw_live (TWD)
    #    and STRICTLY excludes all 4 simulation accounts (paper, shioaji_sim, paper_tw, shioaji_tw_sim) + ibkr!
    fx = 32.0
    for sim_id, cash_val in (
        ("paper", 999_999.0),
        ("paper_tw", 9_999_999.0),
        ("shioaji_sim", 888_888.0),
        ("shioaji_tw_sim", 8_888_888.0),
    ):
        mgr.get_account(sim_id).db.save_pools(
            PoolAllocation(
                broker_cash_usd=cash_val,
                sgov_parked_usd=0.0,
                skimmed_cash_pool_usd=0.0,
                emergency_cash_usd=0.0,
                balance_confirmed=True,
            )
        )

    # Seed live pools: US Live = $10,000 USD, TW Live = NT$320,000 (= $10,000 USD @ fx=32)
    us_live_eng = mgr.get_account("shioaji_live").engine
    tw_live_eng = mgr.get_account("shioaji_tw_live").engine
    us_live_eng.db.save_pools(
        PoolAllocation(
            broker_cash_usd=10_000.0,
            sgov_parked_usd=0.0,
            skimmed_cash_pool_usd=0.0,
            emergency_cash_usd=0.0,
            balance_confirmed=True,
        )
    )
    tw_live_eng.db.save_pools(
        PoolAllocation(
            broker_cash_usd=320_000.0,
            sgov_parked_usd=0.0,
            skimmed_cash_pool_usd=0.0,
            emergency_cash_usd=0.0,
            balance_confirmed=True,
        )
    )

    us_live_eng.market_data._fx_cache = (time.monotonic(), fx)
    tw_live_eng.market_data._fx_cache = (time.monotonic(), fx)
    mgr.live_market_data._fx_cache = (time.monotonic(), fx)

    summary = mgr.build_global_live_summary_from_accounts(
        mgr.list_accounts_summary(), usd_twd_rate=fx
    )
    assert summary["included_account_ids"] == ["shioaji_live", "shioaji_tw_live"]
    assert set(summary["excluded_simulation_account_ids"]) == {
        "paper",
        "shioaji_sim",
        "paper_tw",
        "shioaji_tw_sim",
    }
    assert summary["us_live_net_worth_usd"] == pytest.approx(10_000.0, abs=1.0)
    assert summary["tw_live_net_worth_twd"] == pytest.approx(320_000.0, abs=1.0)
    assert summary["total_net_worth_usd"] == pytest.approx(20_000.0, abs=1.0)
    assert summary["total_net_worth_twd"] == pytest.approx(640_000.0, abs=20.0)

    # 3. Same-tier Shioaji credential copy: sim <-> tw_sim & live <-> tw_live ALLOWED, sim <-> live BLOCKED!
    sim_db = mgr.get_account("shioaji_sim").db
    sim_db.save_settings(
        sim_db.get_settings().model_copy(
            update={
                "shioaji_api_key": "SIM_API_KEY",
                "shioaji_secret_key": "SIM_SECRET_KEY",
                "shioaji_ca_path": "/certs/sim.pfx",
                "shioaji_ca_password": "SIM_CA_PASSWORD",
                "shioaji_person_id": "A123456789",
            }
        )
    )
    res_copy = mgr.copy_shioaji_credentials("shioaji_sim", "shioaji_tw_sim")
    assert res_copy["source_account_id"] == "shioaji_sim"
    assert res_copy["target_account_id"] == "shioaji_tw_sim"
    assert "shioaji_api_key" in res_copy["copied_fields"]
    # Response MUST NEVER leak secret values!
    assert "SIM_API_KEY" not in str(res_copy)
    assert "SIM_SECRET_KEY" not in str(res_copy)
    assert "SIM_CA_PASSWORD" not in str(res_copy)
    # Target DB actually received the encrypted secrets
    tw_sim_settings = mgr.get_account("shioaji_tw_sim").db.get_settings()
    assert tw_sim_settings.shioaji_api_key == "SIM_API_KEY"
    assert tw_sim_settings.shioaji_secret_key == "SIM_SECRET_KEY"
    assert tw_sim_settings.shioaji_ca_password == "SIM_CA_PASSWORD"

    # Cross-environment copy (sim -> live or live -> sim) MUST BE BLOCKED!
    with pytest.raises(ValueError, match="同環境"):
        mgr.copy_shioaji_credentials("shioaji_sim", "shioaji_tw_live")
    with pytest.raises(ValueError, match="同環境"):
        mgr.copy_shioaji_credentials("shioaji_live", "shioaji_tw_sim")

    # 4. kill_all_accounts freezes BOTH shioaji_live and shioaji_tw_live!
    kill_res = mgr.kill_all_accounts()
    assert "shioaji_live" in kill_res["accounts"]
    assert "shioaji_tw_live" in kill_res["accounts"]
    assert mgr.get_account("shioaji_live").db.get_settings().kill_switch is True
    assert mgr.get_account("shioaji_tw_live").db.get_settings().kill_switch is True


def test_copy_shioaji_credentials_fastapi_endpoint(tmp_path: Path):
    import backend.main as main_mod

    mgr = AccountManager(db_path=tmp_path / "grid.db", enable_live_yahoo=False)
    orig = (main_mod.account_manager, main_mod.db, main_mod.market_data, main_mod.engine)
    main_mod.account_manager = mgr
    main_mod._sync_active_globals()
    try:
        live_db = mgr.get_account("shioaji_live").db
        live_db.save_settings(
            live_db.get_settings().model_copy(
                update={
                    "shioaji_api_key": "LIVE_K",
                    "shioaji_secret_key": "LIVE_S",
                    "shioaji_ca_path": "/certs/Sinopac.pfx",
                    "shioaji_ca_password": "LIVE_PW",
                    "shioaji_person_id": "A123456789",
                }
            )
        )

        client = TestClient(main_mod.app)
        r_ok = client.post(
            "/api/accounts/copy-shioaji-credentials",
            json={"source_account_id": "shioaji_live", "target_account_id": "shioaji_tw_live"},
        )
        assert r_ok.status_code == 200
        body = r_ok.json()
        assert "LIVE_K" not in r_ok.text
        assert "LIVE_S" not in r_ok.text
        assert "LIVE_PW" not in r_ok.text
        assert "shioaji_api_key" in body["copied_fields"]
        assert mgr.get_account("shioaji_tw_live").db.get_settings().shioaji_api_key == "LIVE_K"

        # Cross-tier blocked with HTTP 400
        r_bad = client.post(
            "/api/accounts/copy-shioaji-credentials",
            json={"source_account_id": "shioaji_sim", "target_account_id": "shioaji_tw_live"},
        )
        assert r_bad.status_code == 400
    finally:
        (main_mod.account_manager, main_mod.db, main_mod.market_data, main_mod.engine) = orig
