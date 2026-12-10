"""Dedicated regression tests covering all Claude Opus 5.5 Phase 10 audit findings
(P0-1..3, P1-1..9, P1-13, P2-1..12, P2-14..15, P3-1, P3-3..5).
"""

from __future__ import annotations

import time
import types
from datetime import date, datetime, timezone
from pathlib import Path
from unittest.mock import MagicMock

import pytest

from backend.brokers.base import BrokerOrderRequest, BrokerOrderResult, BrokerOrderUpdate
from backend.brokers.paper import MarketDataProvider, PaperBroker
from backend.brokers.shioaji_tw import ShioajiTWBroker
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.database import Database
from backend.engine.account_manager import AccountManager
from backend.engine.calculator import (
    TW_MAX_COMMON_SHARES_PER_ORDER,
    compute_tw_order_fees,
    optimize_tw_order_legs,
    round_tw_price,
)
from backend.engine.market_hours import TW_TZ, is_twse_settlement_day, tw_equity_fill_settlement_date
from backend.engine.strategy_engine import StrategyEngine
from backend.models import (
    AppSettings,
    CreateBotRequest,
    CreateCustomETFRequest,
    CustomETFConstituentInput,
    PoolAllocation,
    QueuedCompensationOrder,
    Quote,
    SpotOrderRequest,
)
from backend.tests.test_taiwan_stock_and_subscriptions import (
    _FakeShioajiAPI,
    _build_fake_shioaji_sdk,
)


def _make_tw_paper_engine(tmp_path: Path, cash_twd: float = 1_000_000.0) -> StrategyEngine:
    tmp_path.mkdir(parents=True, exist_ok=True)
    mgr = AccountManager(db_path=tmp_path / "grid.db", enable_live_yahoo=False)
    eng = mgr.get_account("paper_tw").engine
    eng.db.save_pools(PoolAllocation(broker_cash_usd=cash_twd, balance_confirmed=True))
    return eng


# ============================================================================
# P0-1 & P2-1: Raw 25% fat-finger collar, directional clamp, after-hours floor,
# and float-noise elimination in tick snapping
# ============================================================================


def test_p0_1_and_p2_1_tick_float_noise_directional_clamp_and_spot_collar(tmp_path: Path):
    # P2-1: Float noise (100.0 * 1.10 == 110.00000000000001) must snap to 110.0, NOT 110.5!
    assert round_tw_price(100.0 * 1.10, "up") == 110.0
    assert round_tw_price(100.0 * 0.90, "down") == 90.0

    # P0-1: Directional clamp only clamps BUY down to limit_up and SELL up to limit_down
    assert round_tw_price(10.0, "down", limit_up=110.0, limit_down=90.0, clamp_action="BUY") == 10.0
    assert round_tw_price(1000.0, "down", limit_up=110.0, limit_down=90.0, clamp_action="BUY") == 110.0
    assert round_tw_price(1.0, "up", limit_up=110.0, limit_down=90.0, clamp_action="SELL") == 90.0
    assert round_tw_price(120.0, "up", limit_up=110.0, limit_down=90.0, clamp_action="SELL") == 120.0

    # Engine-level P0-1 check on spot orders
    eng = _make_tw_paper_engine(tmp_path, cash_twd=2_000_000.0)
    eng.market_data.set_override("2330", 100.0)
    # Give broker daily limits (limit_down=90, limit_up=110)
    eng.broker.get_price_limits = lambda sym: (90.0, 110.0)  # type: ignore[attr-defined]
    # Seed 500 shares for SELL tests
    eng.place_spot_order(
        SpotOrderRequest(symbol="2330", action="BUY", quantity=500, order_type="LMT", limit_price=100.0, tif="ROD"),
        idempotency_key="seed-2330-500",
    )

    # BUY typo at 10 -> MUST fail 25% fat-finger collar (NOT be silently raised to 90!)
    with pytest.raises(ValueError, match="防胖手指"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="2330", action="BUY", quantity=100, order_type="LMT", limit_price=10.0, tif="ROD"),
            idempotency_key="p0-1-buy-10",
        )
    # BUY typo at 1000 -> MUST fail 25% fat-finger collar (NOT be clamped to 110!)
    with pytest.raises(ValueError, match="防胖手指"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="2330", action="BUY", quantity=100, order_type="LMT", limit_price=1000.0, tif="ROD"),
            idempotency_key="p0-1-buy-1000",
        )
    # SELL typo at 1 -> MUST fail 25% fat-finger collar (NOT be raised to 90!)
    with pytest.raises(ValueError, match="防胖手指"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="2330", action="SELL", quantity=100, order_type="LMT", limit_price=1.0, tif="ROD"),
            idempotency_key="p0-1-sell-1",
        )
    # Wave 2 (A9): in-session user SELL at 115 (above today's 110 limit-up) is NOT rejected and NEVER clamped:
    # the intent is queued (band_wait, 30-day limit) with its own 115 floor and placed once 115 is inside the band
    res_band = eng.place_spot_order(
        SpotOrderRequest(symbol="2330", action="SELL", quantity=100, order_type="LMT", limit_price=115.0, tif="ROD"),
        idempotency_key="p0-1-sell-115",
    )
    assert res_band["queued"] is True and res_band["wait_code"] == "band_wait"
    assert res_band["compensation"]["min_sell_floor_price"] == 115.0
    assert res_band["compensation"]["intent_max_days"] == 30
    # After-hours queued SELL at 112 (legal tomorrow!) -> MUST preserve min_sell_floor_price == 112.0!
    res_q = eng.place_spot_order(
        SpotOrderRequest(
            symbol="2330",
            action="SELL",
            quantity=100,
            order_type="LMT",
            limit_price=112.0,
            tif="ROD",
            queue_for_open=True,
        ),
        idempotency_key="p0-1-sell-queue-112",
    )
    assert res_q["queued"] is True
    comps = [c for c in eng.db.list_compensation_orders() if c.id == res_q["compensation"]["id"]]
    assert len(comps) == 1
    assert comps[0].min_sell_floor_price == 112.0


# ============================================================================
# P0-2: Multi-leg manual bot BUY must NOT unlock tranche while sibling is open
# ============================================================================


def test_p0_2_multi_leg_manual_bot_buy_keeps_tranche_locked_while_sibling_open(tmp_path: Path):
    eng = _make_tw_paper_engine(tmp_path, cash_twd=1_000_000.0)
    eng.market_data.set_override("00878", 22.80)
    # Budget 22,800 with 100% in T1 -> ~1,000 shares @ 22.80 -> splits into 500 + 500 odd lots
    bot = eng.create_bot(
        CreateBotRequest(
            name="00878 P0-2 Test",
            symbol="00878",
            strategy_type="wide_grid",
            budget_usd=22_810.0,
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            reference_high=22.80,
            tranche_weights=[100.0, 0.0, 0.0],
            buy_drops_pct=[0.0, 5.0, 10.0],
            tp1_pct=10.0,
            tp2_pct=20.0,
            skim_ratio_pct=50.0,
        )
    )
    # Intercept broker.place_order so leg 1 & leg 2 stay submitted (resting)
    placed_ids: list[str] = []
    orig_place = eng.broker.place_order

    placed_actions: list[str] = []

    def _submit_resting(req: BrokerOrderRequest) -> BrokerOrderResult:
        oid = f"REST-{len(placed_ids) + 1}"
        placed_ids.append(oid)
        placed_actions.append(req.action)
        return BrokerOrderResult(
            broker_order_id=oid,
            status="submitted",
            fill_price=None,
            notional_usd=0.0,
            fee_usd=0.0,
            message="resting",
        )

    eng.broker.place_order = _submit_resting  # type: ignore[method-assign]
    # Wave 2 (B4/A10): 1,200 shares = 1,000 whole-lot + 200 odd-lot legs sent together
    res = eng.place_manual_bot_order(bot.id, "BUY", quantity=1200, idempotency_key="p0-2-man-buy")
    assert res["split_legs_count"] == 2
    assert len(placed_ids) == 2

    # Now leg 1 fills (1,000 shares), leg 2 stays submitted!
    orders = eng.db.list_open_orders()
    assert len(orders) == 2
    leg1, leg2 = orders[0], orders[1]
    assert leg1.quantity == 1000 and leg2.quantity == 200

    eng._process_single_order_update(
        BrokerOrderUpdate(
            broker_order_id=leg1.broker_order_id,
            symbol="00878",
            action="BUY",
            status="filled",
            order_qty=1000,
            filled_qty=1000,
            avg_fill_price=22.80,
        ),
    )

    bot_after = eng.db.get_bot(bot.id)
    assert bot_after is not None
    t1 = bot_after.tranches[0]
    assert t1.filled_shares == 1000
    # Tranche MUST remain locked to sibling leg 2 (NOT reverted to 'waiting'!)
    assert t1.status == "submitted"
    assert t1.staged_order_id == leg2.broker_order_id
    assert eng._remaining_tranche_shares(bot_after, t1) == 0

    # Evaluating bots on next tick MUST NOT place a 3rd duplicate BUY (TW TP sells may now rest at their targets)
    eng.evaluate_all_bots()
    assert placed_actions.count("BUY") == 2

    # Also test leg 2 rejection while leg 1 is open (using a fresh bot)
    eng.broker.place_order = orig_place  # type: ignore[method-assign]
    bot2 = eng.create_bot(
        CreateBotRequest(
            name="00878 P0-2 Reject Test",
            symbol="00878",
            strategy_type="wide_grid",
            budget_usd=22_810.0,
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            reference_high=22.80,
            tranche_weights=[100.0, 0.0, 0.0],
            buy_drops_pct=[0.0, 5.0, 10.0],
            tp1_pct=10.0,
            tp2_pct=20.0,
            skim_ratio_pct=50.0,
        )
    )
    call_n = {"n": 0}

    def _first_sub_second_rej(req: BrokerOrderRequest) -> BrokerOrderResult:
        call_n["n"] += 1
        if call_n["n"] == 1:
            return BrokerOrderResult(
                broker_order_id="REST-A",
                status="submitted",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message="resting",
            )
        return BrokerOrderResult(
            broker_order_id="",
            status="rejected",
            fill_price=None,
            notional_usd=0.0,
            fee_usd=0.0,
            message="simulated leg 2 reject",
        )

    eng.broker.place_order = _first_sub_second_rej  # type: ignore[method-assign]
    res2 = eng.place_manual_bot_order(bot2.id, "BUY", quantity=1200, idempotency_key="p0-2-man-rej")
    assert res2["partial_failure"] is True
    assert res2["sent_quantity"] == 1000
    assert res2["failed_quantity"] == 200
    bot2_after = eng.db.get_bot(bot2.id)
    assert bot2_after is not None
    # Leg 1 is still open -> tranche MUST remain locked to leg 1!
    assert bot2_after.tranches[0].status == "submitted"
    assert bot2_after.tranches[0].staged_order_id is not None


# ============================================================================
# P0-3: Sequential TW take-profit legs must sell EXACTLY planned shares (no oversell)
# ============================================================================


def test_p0_3_sequential_tw_take_profit_exact_planned_shares_no_oversell(tmp_path: Path):
    eng = _make_tw_paper_engine(tmp_path, cash_twd=1_000_000.0)
    eng.market_data.set_override("00878", 18.0)

    # Create bot and seed exact 4,500 shares @ avg cost NT$18.0 (exact Opus 5.5 scenario!)
    bot = eng.create_bot(
        CreateBotRequest(
            name="00878 P0-3 TP Exact",
            symbol="00878",
            strategy_type="wide_grid",
            budget_usd=81_200.0,
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            reference_high=18.0,
            tranche_weights=[100.0, 0.0, 0.0],
            buy_drops_pct=[0.0, 5.0, 10.0],
            tp1_pct=10.0,
            tp2_pct=20.0,
            skim_ratio_pct=50.0,
        )
    )
    # Manually buy exact 4,500 shares across fills
    bot.total_shares = 4500
    bot.avg_cost = 18.0
    bot.total_cost_basis = 4500 * 18.0
    bot.tranches[0].status = "filled"
    bot.tranches[0].filled_shares = 4500
    bot.tranches[0].planned_shares = 4500
    from backend.engine.calculator import compute_tp_tiers

    bot.tp_tiers = compute_tp_tiers(
        4500, 18.0, 10.0, 20.0, 8.0, market="TW", symbol="00878"
    )
    eng.db.save_bot(bot)
    # Disable velocity guard so instant simulated +10%/+20% price jumps trigger TP directly
    eng.db.save_settings(eng.db.get_settings().model_copy(update={"velocity_guard_enabled": False}))

    assert [tp.planned_shares for tp in bot.tp_tiers] == [1500, 1500, 1500]

    # Jump to TP1 target (+10% = 19.80) and pump ticks until TP1 finishes across odd-lot legs
    eng.market_data.set_override("00878", 19.85)
    for _ in range(10):
        eng.evaluate_all_bots()
        cur = eng.db.get_bot(bot.id)
        if cur and cur.tp_tiers[0].status == "filled":
            break

    cur = eng.db.get_bot(bot.id)
    assert cur is not None
    assert cur.tp_tiers[0].status == "filled"
    # EXACTLY 1,500 shares sold at TP1 (NEVER 2,764!)
    assert cur.tp_tiers[0].filled_shares == 1500
    assert cur.total_shares == 3000
    assert cur.tp_tiers[1].planned_shares == 1500

    # Jump to TP2 target (+20% = 21.60) and pump ticks until TP2 finishes
    eng.market_data.set_override("00878", 21.65)
    for _ in range(10):
        eng.evaluate_all_bots()
        cur = eng.db.get_bot(bot.id)
        if cur and cur.tp_tiers[1].status == "filled":
            break

    cur = eng.db.get_bot(bot.id)
    assert cur is not None
    assert cur.tp_tiers[1].status == "filled"
    assert cur.tp_tiers[1].filled_shares == 1500
    assert cur.total_shares == 1500
    assert cur.tp_tiers[2].planned_shares == 1500


# ============================================================================
# P1-1: Daily contract cache invalidation & stale update_date guard
# ============================================================================


def test_p1_1_tw_contract_daily_rollover_and_stale_update_date_guard(monkeypatch):
    import backend.brokers.shioaji_tw as sj_tw_mod

    fake_sj = _build_fake_shioaji_sdk()
    fake_api = _FakeShioajiAPI(signed=True)
    c_day1 = fake_api.ensure_tw_contract("2330", ref=100.0, limit_up=110.0, limit_down=90.0)
    c_day1.update_date = "2026/10/07"
    fetch_calls = {"n": 0}
    fake_api.fetch_contracts = lambda **kw: fetch_calls.__setitem__("n", fetch_calls["n"] + 1)
    fake_sj.Shioaji = lambda simulation=True: fake_api

    md = MarketDataProvider(enable_live_yahoo=False, market="TW")
    b = ShioajiTWBroker(
        AppSettings(broker_type="shioaji_tw_sim", shioaji_api_key="K", shioaji_secret_key="S"),
        md,
    )
    monkeypatch.setattr(ShioajiTWBroker, "_import_shioaji", staticmethod(lambda: fake_sj))
    assert b.connect().connected is True

    # Day 1 (Wed 2026-10-07 09:00 TW) lookup caches contract
    class _Day1DT(datetime):
        @classmethod
        def now(cls, tz=None):
            return datetime(2026, 10, 7, 9, 0, 0, tzinfo=tz or TW_TZ)

    monkeypatch.setattr(sj_tw_mod, "datetime", _Day1DT)
    monkeypatch.setattr(ShioajiTWBroker, "_today_tw_date_str", staticmethod(lambda: "2026-10-07"))
    c1 = b._get_tw_contract("2330")
    assert c1 is not None and c1.limit_down == 90.0
    assert b._contract_limits_fresh_today(c1) is True

    # Roll over to Day 2 (Thu 2026-10-08 09:00 TW): contract still has stale yesterday update_date -> MUST NOT clamp SELL at 84.5 up to 90!
    class _Day2DT(datetime):
        @classmethod
        def now(cls, tz=None):
            return datetime(2026, 10, 8, 9, 0, 0, tzinfo=tz or TW_TZ)

    monkeypatch.setattr(sj_tw_mod, "datetime", _Day2DT)
    monkeypatch.setattr(ShioajiTWBroker, "_today_tw_date_str", staticmethod(lambda: "2026-10-08"))
    c_stale = b._get_tw_contract("2330")
    assert fetch_calls["n"] >= 1
    assert b._contract_limits_fresh_today(c_stale) is False
    ord_stale, _, _, _ = b._build_shioaji_tw_order(
        fake_sj,
        BrokerOrderRequest(symbol="2330", action="SELL", quantity=1000, order_type="LMT", limit_price=84.5, tif="ROD"),
        c_stale,
    )
    assert ord_stale.price == 84.5  # NOT clamped to yesterday's 90.0!

    # Now broker updates contract to Day 2 with limit_down=81.9
    c_day2 = fake_api.ensure_tw_contract("2330", ref=91.0, limit_up=100.0, limit_down=81.9)
    c_day2.update_date = "2026/10/08"
    b._contract_cache.clear()
    c_fresh = b._get_tw_contract("2330")
    assert b._contract_limits_fresh_today(c_fresh) is True
    ord_fresh, _, _, _ = b._build_shioaji_tw_order(
        fake_sj,
        BrokerOrderRequest(symbol="2330", action="SELL", quantity=1000, order_type="LMT", limit_price=80.0, tif="ROD"),
        c_fresh,
    )
    assert ord_fresh.price == 81.9  # Fresh limit_down applied directionally for SELL


# ============================================================================
# P1-2: Tier 3 Trailing Stop exits Common block first for speed
# ============================================================================


def test_p1_2_tier3_trailing_stop_exits_common_block_first(tmp_path: Path):
    eng = _make_tw_paper_engine(tmp_path, cash_twd=1_000_000.0)
    # Wave 2 (B4): there is only ONE split rule now — whole lots first (4,000 Common) for every order, never odd lots
    normal_first = eng._first_optimal_leg_qty("SELL", 4500, 15.0, "00878", prefer_fast_exit=False)
    fast_first = eng._first_optimal_leg_qty("SELL", 4500, 15.0, "00878", prefer_fast_exit=True)
    assert normal_first == 4000
    assert fast_first == 4000
    # After 4,000 Common exits, 500 odd remainder exits in a single leg
    assert eng._first_optimal_leg_qty("SELL", 500, 15.0, "00878", prefer_fast_exit=True) == 500


# ============================================================================
# P1-3: _refresh_broker_trades updates _cached_trade_updates & preserves dirty flag
# ============================================================================


def test_p1_3_refresh_broker_trades_updates_cache_and_concurrent_dirty_flag(monkeypatch):
    fake_sj = _build_fake_shioaji_sdk()
    fake_api = _FakeShioajiAPI(signed=True)
    fake_api.ensure_tw_contract("2330", ref=1000.0, limit_up=1100.0, limit_down=900.0)
    fake_sj.Shioaji = lambda simulation=True: fake_api

    md = MarketDataProvider(enable_live_yahoo=False, market="TW")
    b = ShioajiTWBroker(
        AppSettings(broker_type="shioaji_tw_sim", shioaji_api_key="K", shioaji_secret_key="S"),
        md,
    )
    monkeypatch.setattr(ShioajiTWBroker, "_import_shioaji", staticmethod(lambda: fake_sj))
    assert b.connect().connected is True

    res = b.place_order(
        BrokerOrderRequest(symbol="2330", action="BUY", quantity=1000, order_type="LMT", limit_price=1000.0, tif="ROD")
    )
    oid = res.broker_order_id
    # Initial cached sync sees Submitted
    u0 = b.sync_open_orders([oid], force=True)
    assert u0[oid].status == "submitted"

    # Trade fills on broker side; _refresh_broker_trades() runs (e.g. from unknown reconciler)
    fake_api.trades[0].status.status = "Filled"
    fake_api.trades[0].status.deals = [types.SimpleNamespace(price=1000.0, quantity=1)]
    b._refresh_broker_trades()

    # Subsequent non-forced sync_open_orders(force=False) MUST immediately see Filled from updated cache!
    u1 = b.sync_open_orders([oid], force=False)
    assert u1[oid].status == "filled"
    assert u1[oid].filled_qty == 1000

    # Concurrent callback firing DURING update_status() MUST leave _trades_dirty == True!
    orig_upd = fake_api.update_status

    def _upd_with_concurrent_cb(account=None):
        orig_upd(account=account)
        # Simulate order callback arriving mid-update_status
        b._trades_dirty = True

    fake_api.update_status = _upd_with_concurrent_cb  # type: ignore[method-assign]
    b._trades_dirty = True
    b._refresh_broker_trades()
    assert b._trades_dirty is True

    # Failure during update_status() MUST re-set _trades_dirty == True!
    fake_api.update_status = lambda account=None: (_ for _ in ()).throw(RuntimeError("net drop"))  # type: ignore[method-assign]
    b._trades_dirty = False
    b._refresh_broker_trades()
    assert b._trades_dirty is True

    # Same verification for ShioajiUSBroker!
    fake_api_us = _FakeShioajiAPI(signed=True)
    fake_api_us.ensure_us_contract("SMH")
    fake_sj.Shioaji = lambda simulation=True: fake_api_us
    b_us = ShioajiUSBroker(
        AppSettings(broker_type="shioaji_sim", shioaji_api_key="K", shioaji_secret_key="S"),
        MarketDataProvider(enable_live_yahoo=False, market="US"),
    )
    monkeypatch.setattr(ShioajiUSBroker, "_import_shioaji", staticmethod(lambda: fake_sj))
    assert b_us.connect().connected is True
    # Seed a trade and refresh
    t_us = types.SimpleNamespace(
        contract=types.SimpleNamespace(code="SMH"),
        order=types.SimpleNamespace(id="US-1", action="Buy", quantity=5, price=200.0),
        status=types.SimpleNamespace(id="US-1", status="Filled", deals=[types.SimpleNamespace(price=200.0, quantity=5)]),
    )
    fake_api_us.trades.append(t_us)
    b_us._refresh_broker_trades()
    us_updates = b_us.sync_open_orders(["US-1"], force=False)
    assert "US-1" in us_updates and us_updates["US-1"].status == "filled"


# ============================================================================
# P1-4 & P1-5: Actual-lot fee booking (IOC/FOK/MKT/partial Common) & MKT BUY limit_up reserve
# ============================================================================


def test_p1_4_and_p1_5_actual_lot_fees_and_tw_mkt_buy_limit_up_reserve(tmp_path: Path):
    # P1-4: 1,000 shares @ 22.80 with IOC cannot split into odd lots -> MUST book NT$20 Common min fee!
    f_ioc = compute_tw_order_fees("BUY", 1000, 22.80, "00878", order_type="LMT", tif="IOC")
    assert f_ioc.commission_usd == 20.0
    # Partial Common fill (400 shares of a Common order) MUST also book NT$20 Common min fee!
    f_part = compute_tw_order_fees("BUY", 400, 22.80, "00878", actual_order_lot="Common")
    assert f_part.commission_usd == 20.0

    # Engine-level P1-4 & P1-5 check
    eng = _make_tw_paper_engine(tmp_path, cash_twd=102_000.0)
    eng.market_data.set_override("00878", 22.80)
    res_ioc = eng.place_spot_order(
        SpotOrderRequest(symbol="00878", action="BUY", quantity=1000, order_type="LMT", limit_price=22.80, tif="IOC"),
        idempotency_key="p1-4-ioc-fee",
    )
    assert res_ioc["order"]["fee_usd"] == 20.0

    # P1-5: TW MKT BUY 1,000 shares @ last=100 with limit_up=110 needs ~110,031 TWD, NOT ~100,028 TWD!
    eng2 = _make_tw_paper_engine(tmp_path / "mkt", cash_twd=102_000.0)
    eng2.market_data.set_override("2330", 100.0)
    eng2.broker.get_price_limits = lambda sym: (90.0, 110.0)  # type: ignore[attr-defined]
    prev = eng2.preview_spot_order(
        SpotOrderRequest(symbol="2330", action="BUY", quantity=1000, order_type="MKT", tif="ROD")
    )
    assert prev["sufficient_funds"] is False
    with pytest.raises(ValueError, match="不足|防違約"):
        eng2.place_spot_order(
            SpotOrderRequest(symbol="2330", action="BUY", quantity=1000, order_type="MKT", tif="ROD"),
            idempotency_key="p1-5-mkt-blocked",
        )


# ============================================================================
# P1-6 & P2-8: Multi-leg spot partial failure, stop on unknown, mixed flags
# ============================================================================


def test_p1_6_and_p2_8_multi_leg_spot_partial_failure_unknown_stop_and_mixed_flags(tmp_path: Path):
    # Case A: Leg 1 fills (500), Leg 2 rejects -> partial_failure=True, accurate sent/failed quantities
    eng = _make_tw_paper_engine(tmp_path / "case_a", cash_twd=1_000_000.0)
    eng.market_data.set_override("00878", 22.80)
    calls = {"n": 0}
    orig_place = eng.broker.place_order

    def _fill_then_reject(req: BrokerOrderRequest) -> BrokerOrderResult:
        calls["n"] += 1
        if calls["n"] == 1:
            return orig_place(req)
        return BrokerOrderResult(
            broker_order_id="", status="rejected", fill_price=None, notional_usd=0.0, fee_usd=0.0, message="rejected leg 2"
        )

    eng.broker.place_order = _fill_then_reject  # type: ignore[method-assign]
    res_a = eng.place_spot_order(
        SpotOrderRequest(symbol="00878", action="BUY", quantity=1500, order_type="LMT", limit_price=22.80, tif="ROD"),
        idempotency_key="p1-6-case-a",
    )
    # Wave 2 (B4): 1,500 = 1,000 whole-lot leg (fills) + 500 odd-lot leg (rejected)
    assert res_a["requested_quantity"] == 1500
    assert res_a["sent_quantity"] == 1000
    assert res_a["filled_quantity"] == 1000
    assert res_a["failed_quantity"] == 500
    assert res_a["partial_failure"] is True
    assert res_a["partially_sent"] is True
    assert res_a["filled"] is False
    assert len(res_a["leg_results"]) == 2

    # Case B: 3-leg split where leg 1 fills, leg 2 is unknown -> leg 3 MUST NOT be sent!
    eng_b = _make_tw_paper_engine(tmp_path / "case_b", cash_twd=1_000_000.0)
    eng_b.market_data.set_override("00878", 22.80)
    calls_b = {"n": 0}
    orig_b = eng_b.broker.place_order

    def _fill_then_unknown(req: BrokerOrderRequest) -> BrokerOrderResult:
        calls_b["n"] += 1
        return BrokerOrderResult(
            broker_order_id="", status="unknown", fill_price=None, notional_usd=0.0, fee_usd=0.0, message="timeout leg 2"
        )

    eng_b.broker.place_order = _fill_then_unknown  # type: ignore[method-assign]
    # Wave 2 (B4): 2,400 = 2,000 whole-lot + 400 odd-lot; the FIRST leg is unknown -> the odd leg is never sent
    res_b = eng_b.place_spot_order(
        SpotOrderRequest(symbol="00878", action="BUY", quantity=2400, order_type="LMT", limit_price=22.80, tif="ROD"),
        idempotency_key="p1-6-case-b",
    )
    assert calls_b["n"] == 1  # STOPPED immediately on the unknown leg; the remaining leg is NEVER placed!
    assert res_b["unknown"] is True

    # Case C (P2-8): Leg 1 fills (500), Leg 2 stays submitted (500) -> filled=False, submitted=True!
    eng_c = _make_tw_paper_engine(tmp_path / "case_c", cash_twd=1_000_000.0)
    eng_c.market_data.set_override("00878", 22.80)
    calls_c = {"n": 0}
    orig_c = eng_c.broker.place_order

    def _fill_then_sub(req: BrokerOrderRequest) -> BrokerOrderResult:
        calls_c["n"] += 1
        if calls_c["n"] == 1:
            return orig_c(req)
        return BrokerOrderResult(
            broker_order_id="SUB-LEG2", status="submitted", fill_price=None, notional_usd=0.0, fee_usd=0.0, message="open"
        )

    eng_c.broker.place_order = _fill_then_sub  # type: ignore[method-assign]
    res_c = eng_c.place_spot_order(
        SpotOrderRequest(symbol="00878", action="BUY", quantity=1500, order_type="LMT", limit_price=22.80, tif="ROD"),
        idempotency_key="p2-8-case-c",
    )
    assert res_c["filled"] is False
    assert res_c["submitted"] is True
    assert res_c["unknown"] is False
    assert res_c["filled_quantity"] == 1000
    assert res_c["sent_quantity"] == 1500
    # Replay preserves the exact same flags!
    rep_c = eng_c.place_spot_order(
        SpotOrderRequest(symbol="00878", action="BUY", quantity=1500, order_type="LMT", limit_price=22.80, tif="ROD"),
        idempotency_key="p2-8-case-c",
    )
    assert rep_c["idempotent_replay"] is True
    assert rep_c["filled"] is False
    assert rep_c["submitted"] is True


# ============================================================================
# P1-7 & P2-11: Partial split compensation requeues remainder & IOC budget trim
# ============================================================================


def test_p1_7_and_p2_11_partial_split_comp_requeues_remainder_and_ioc_trim(tmp_path: Path):
    # P1-7 / Wave 2 (B4): queued TW spot BUY for 1,500 shares (1,000 + 500); leg 2 rejects -> new comp for 500!
    eng = _make_tw_paper_engine(tmp_path / "p1_7", cash_twd=1_000_000.0)
    eng.market_data.set_override("00878", 22.80)
    eng.place_spot_order(
        SpotOrderRequest(
            symbol="00878",
            action="BUY",
            quantity=1500,
            order_type="LMT",
            limit_price=22.80,
            tif="ROD",
            queue_for_open=True,
        ),
        idempotency_key="p1-7-q-1000",
    )
    calls = {"n": 0}
    orig_place = eng.broker.place_order

    def _first_ok_second_rej(req: BrokerOrderRequest) -> BrokerOrderResult:
        calls["n"] += 1
        if calls["n"] == 1:
            return orig_place(req)
        return BrokerOrderResult(
            broker_order_id="", status="rejected", fill_price=None, notional_usd=0.0, fee_usd=0.0, message="broker busy"
        )

    eng.broker.place_order = _first_ok_second_rej  # type: ignore[method-assign]
    events = eng.process_compensation_queue(force_simulate_open=True)
    assert any(e.get("event") == "compensation_partial_shortfall" for e in events)
    all_comps = eng.db.list_compensation_orders()
    queued_rems = [c for c in all_comps if c.status == "queued"]
    assert len(queued_rems) == 1
    assert queued_rems[0].quantity == 500  # Exact unsent remainder!

    # P2-11: Queued TW IOC BUY for 1,000 shares trimmed by small gap up -> downgrades to LMT/ROD instead of failing!
    eng2 = _make_tw_paper_engine(tmp_path / "p2_11", cash_twd=1_000_000.0)
    eng2.market_data.set_override("00878", 22.80)
    eng2.db.save_compensation_order(
        QueuedCompensationOrder(
            id="comp-p2-11-ioc",
            source="spot",
            leg_type="spot",
            reason="P2-11 IOC budget trim test",
            symbol="00878",
            action="BUY",
            quantity=1000,
            original_trigger_price=22.80,
            order_type="MKT",
            tif="IOC",
            budget_cap_usd=23_000.0,  # At gap up 23.00 -> 1000 shares costs 23,020 > cap -> trimmed < 1000!
            max_chase_pct=5.0,
        )
    )
    eng2.market_data.set_override("00878", 23.00)
    events2 = eng2.process_compensation_queue(force_simulate_open=True)
    assert events2
    done_c = eng2.db.list_compensation_orders()[0]
    assert done_c.status == "executed"
    assert "自動轉為 ROD 限價執行" in done_c.resolution_note


# ============================================================================
# P1-8: copy_shioaji_credentials uses full reload_broker & propagates errors
# ============================================================================


def test_p1_8_copy_shioaji_credentials_full_reload_and_error_propagation(tmp_path: Path):
    mgr = AccountManager(db_path=tmp_path / "grid.db", enable_live_yahoo=False)
    sim_db = mgr.get_account("shioaji_sim").db
    sim_db.save_settings(
        sim_db.get_settings().model_copy(
            update={
                "shioaji_api_key": "K_SIM",
                "shioaji_secret_key": "S_SIM",
                "shioaji_ca_path": "/certs/sim.pfx",
                "shioaji_ca_password": "PW",
                "shioaji_person_id": "A123456789",
            }
        )
    )
    target_eng = mgr.get_account("shioaji_tw_sim").engine
    gen_before = target_eng._broker_generation
    target_eng._live_balance_cache = (time.monotonic(), None)  # type: ignore[assignment]

    res = mgr.copy_shioaji_credentials("shioaji_sim", "shioaji_tw_sim")
    assert res["ok"] is True
    assert target_eng._broker_generation == gen_before + 1
    assert target_eng._live_balance_cache is None
    assert target_eng.broker._order_callback is not None

    # If reload_broker fails, copy_shioaji_credentials MUST raise (never swallow & return ok=True!)
    target_eng.reload_broker = lambda **kw: (_ for _ in ()).throw(RuntimeError("reload boom"))  # type: ignore[method-assign]
    with pytest.raises(RuntimeError, match="reload boom"):
        mgr.copy_shioaji_credentials("shioaji_sim", "shioaji_tw_sim")


# ============================================================================
# P1-9: paper_tw resting PTW- orders survive restart
# ============================================================================


def test_p1_9_paper_tw_resting_orders_restored_on_restart(tmp_path: Path):
    db_file = tmp_path / "paper_tw_restart.db"
    db1 = Database(db_file, fixed_mode="paper_tw")
    db1.save_settings(AppSettings(broker_type="paper_tw", enforce_rth_in_paper=False))
    db1.save_pools(PoolAllocation(broker_cash_usd=500_000.0, balance_confirmed=True))
    md1 = MarketDataProvider(enable_live_yahoo=False, market="TW")
    md1.set_override("2330", 1000.0)
    eng1 = StrategyEngine(db1, md1)
    # Place resting limit BUY below market (980 < 1000) -> stays 'submitted' with ID 'PTW-...'
    res = eng1.place_spot_order(
        SpotOrderRequest(symbol="2330", action="BUY", quantity=100, order_type="LMT", limit_price=980.0, tif="ROD"),
        idempotency_key="p1-9-rest-ptw",
    )
    assert res["submitted"] is True
    oid = res["order"]["broker_order_id"]
    assert oid.startswith("PTW-")

    # Simulate process restart with fresh StrategyEngine + PaperBroker over the SAME SQLite DB!
    db2 = Database(db_file, fixed_mode="paper_tw")
    md2 = MarketDataProvider(enable_live_yahoo=False, market="TW")
    md2.set_override("2330", 975.0)  # Drops below 980 limit!
    eng2 = StrategyEngine(db2, md2)
    eng2.sync_broker_orders()

    reloaded = db2.get_order_by_id(res["order"]["id"])
    assert reloaded is not None
    assert reloaded.status == "filled"
    assert reloaded.filled_quantity == 100


# ============================================================================
# P1-13, P2-14, P2-15: Cross-market symbol validation, TW theme K-bars, settings limits
# ============================================================================


def test_p1_13_p2_14_p2_15_cross_market_validation_tw_themes_and_settings_bounds(tmp_path: Path):
    eng_tw = _make_tw_paper_engine(tmp_path / "tw", cash_twd=1_000_000.0)
    # P1-13: US ticker rejected on TW account across bot, spot, custom ETF
    with pytest.raises(ValueError, match="台股"):
        eng_tw.create_bot(CreateBotRequest(symbol="NVDA", budget_usd=100_000.0))
    with pytest.raises(ValueError, match="台股"):
        eng_tw.place_spot_order(SpotOrderRequest(symbol="NVDA", action="BUY", quantity=10, order_type="LMT", limit_price=100.0))
    with pytest.raises(ValueError, match="台股"):
        eng_tw.create_custom_etf(
            CreateCustomETFRequest(
                name="Bad",
                ticker="BADTW",
                constituents=[
                    CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                    CustomETFConstituentInput(symbol="2330", target_weight_pct=50.0),
                ],
            )
        )

    # TW numeric ticker rejected on US account
    db_us = Database(tmp_path / "us.db", fixed_mode="paper")
    db_us.save_settings(AppSettings(broker_type="paper", enforce_rth_in_paper=False))
    eng_us = StrategyEngine(db_us, MarketDataProvider(enable_live_yahoo=False, market="US"))
    with pytest.raises(ValueError, match="美股"):
        eng_us.create_bot(CreateBotRequest(symbol="2330", budget_usd=5000.0))
    with pytest.raises(ValueError, match="美股"):
        eng_us.place_spot_order(SpotOrderRequest(symbol="2330", action="BUY", quantity=10, order_type="LMT", limit_price=100.0))

    # P2-14: TW theme K-bars & theme_label lookup succeed on TW account!
    kbars_res = eng_tw.get_bipartisan_theme_kbars("tw_ai_semi", days=30)
    assert kbars_res is not None
    assert kbars_res["theme_id"] == "tw_ai_semi"
    assert len(kbars_res["bars"]) > 0
    etf_tw = eng_tw.create_custom_etf(
        CreateCustomETFRequest(
            name="台股 AI",
            ticker="TWAIX",
            theme_id="tw_ai_semi",
            constituents=[
                CustomETFConstituentInput(symbol="2330", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="2454", target_weight_pct=50.0),
            ],
        )
    )
    assert etf_tw["theme_label"]  # Resolved from TW_ETF_THEMES_BY_ID!

    # P2-15: AppSettings limits aligned with SettingsPatchRequest!
    s = AppSettings(tw_odd_lot_min_fee_twd=500.0, cash_reconcile_tolerance_usd=100_000.0)
    assert s.tw_odd_lot_min_fee_twd == 500.0
    assert s.cash_reconcile_tolerance_usd == 100_000.0


# ============================================================================
# P2-2, P2-3, P2-4, P2-6, P2-7, P3-3, P3-5: Remaining adapter & math edge cases
# ============================================================================


def test_p2_and_p3_adapter_calendar_optimizer_tax_and_positions_edge_cases(tmp_path: Path, monkeypatch):
    # P2-6: 2027-02-01 trade settles on 2027-02-03 (counting settlement-only days 02-02 & 02-03, NOT 02-12!)
    assert is_twse_settlement_day(date(2027, 2, 2)) is True
    assert is_twse_settlement_day(date(2027, 2, 3)) is True
    assert tw_equity_fill_settlement_date("2027-02-01T10:00:00+08:00") == date(2027, 2, 3)

    # P2-7: >499 lots (600,000 shares) splits Common legs at max 499,000 shares each!
    plan = optimize_tw_order_legs("BUY", 600_000, 100.0, "2330")
    assert sum(l["quantity"] for l in plan["legs"]) == 600_000
    assert all(l["quantity"] <= TW_MAX_COMMON_SHARES_PER_ORDER for l in plan["legs"] if l["order_lot"] == "Common")
    assert [l["quantity"] for l in plan["legs"]] == [499_000, 101_000]

    # P2-2 & P3-3: Unified subscription symbol set & TW sell tax in no-loss floor!
    eng = _make_tw_paper_engine(tmp_path / "p2_2", cash_twd=1_000_000.0)
    eng.market_data.set_override("2330", 1000.0)
    eng.market_data.set_override("0050", 200.0)
    eng.create_bot(CreateBotRequest(symbol="2330", budget_usd=100_000.0, reference_high=1000.0))
    eng.place_spot_order(
        SpotOrderRequest(symbol="0050", action="BUY", quantity=100, order_type="LMT", limit_price=200.0),
        idempotency_key="p2-2-hold-0050",
    )
    all_sub_syms, prio_sub_syms = eng._collect_subscription_symbols()
    assert "2330" in all_sub_syms and "0050" in all_sub_syms
    assert "2330" in prio_sub_syms
    # P3-3: Stock sell tax (0.3%) > ETF sell tax (0.1%) > Bond ETF sell tax (0%)
    s_tw = eng.db.get_settings()
    rt_stock = eng._effective_roundtrip_cost_rate(s_tw, "2330")
    rt_etf = eng._effective_roundtrip_cost_rate(s_tw, "0050")
    rt_bond = eng._effective_roundtrip_cost_rate(s_tw, "00679B")
    assert rt_stock > 0.0035
    assert 0.0014 < rt_etf < 0.0025
    assert rt_bond < 0.001

    # P2-3, P2-4, P3-5 on ShioajiTWBroker
    fake_sj = _build_fake_shioaji_sdk()
    fake_api = _FakeShioajiAPI(signed=True)
    c_halt = fake_api.ensure_tw_contract("2330", ref=1000.0, limit_up=1100.0, limit_down=900.0)
    c_halt.trading_suspended = True
    fake_sj.Shioaji = lambda simulation=True: fake_api
    b = ShioajiTWBroker(
        AppSettings(broker_type="shioaji_tw_sim", shioaji_api_key="K", shioaji_secret_key="S"),
        MarketDataProvider(enable_live_yahoo=False, market="TW"),
    )
    monkeypatch.setattr(ShioajiTWBroker, "_import_shioaji", staticmethod(lambda: fake_sj))
    assert b.connect().connected is True

    # P2-3 & Round 2 P2-4: Snapshot detects contract trading_suspended=True, clears when unsuspended (no sticky halt!),
    # and preserves halt ONLY when a live tick TODAY reported suspend=True!
    snap = types.SimpleNamespace(code="2330", close=1000.0, change_rate=0.0, ts=0)
    q_halt = b._parse_snapshot_quote("2330", snap)
    assert q_halt is not None and q_halt.is_halted is True

    c_halt.trading_suspended = False
    b._snap_cache["2330"] = (time.monotonic(), q_halt.model_copy(update={"is_halted": True}))
    # Without a tick halt today, clearing contract.trading_suspended MUST NOT leave halt stuck!
    q_cleared = b._parse_snapshot_quote("2330", snap)
    assert q_cleared is not None and q_cleared.is_halted is False

    # With a live tick halt TODAY, snapshot without `suspend` preserves halt; stale yesterday tick halt does NOT!
    b._tick_halt_tw_date["2330"] = (b._today_tw_date_str(), True)
    q_preserve = b._parse_snapshot_quote("2330", snap)
    assert q_preserve is not None and q_preserve.is_halted is True
    b._tick_halt_tw_date["2330"] = ("1999-01-01", True)
    q_next_day = b._parse_snapshot_quote("2330", snap)
    assert q_next_day is not None and q_next_day.is_halted is False

    # P2-4: Missing order_lot on unmapped trade fails closed to status='unknown' (NEVER guesses 1000x!)
    bad_trade = types.SimpleNamespace(
        contract=types.SimpleNamespace(code="2330"),
        order=types.SimpleNamespace(id="TW-NOLOT", action="Buy", quantity=5, price=1000.0, order_lot=None),
        status=types.SimpleNamespace(id="TW-NOLOT", status="Filled", deals=[types.SimpleNamespace(price=1000.0, quantity=5)]),
    )
    upd_bad = b._parse_trade_to_update(bad_trade)
    assert upd_bad is not None
    assert upd_bad.status == "unknown"
    assert upd_bad.filled_qty == 0

    # P3-5: list_positions() excludes MarginTrading / ShortSelling and keeps Cash rows only!
    fake_api.positions_tw = [
        types.SimpleNamespace(code="2330", quantity=1000, price=1000.0, last_price=1010.0, cond="Cash"),
        types.SimpleNamespace(code="2330", quantity=2000, price=1000.0, last_price=1010.0, cond="MarginTrading"),
        types.SimpleNamespace(code="0050", quantity=500, price=200.0, last_price=202.0, cond="ShortSelling"),
    ]
    pos = b.list_positions()
    assert len(pos) == 1
    assert pos[0].symbol == "2330" and pos[0].quantity == 1000


# ============================================================================
# Round 2 Regression Tests (P1-A..P1-E, P2-1..P2-7, P3-1..P3-4)
# ============================================================================


def test_r2_p1_a_queued_buy_below_limit_down_and_out_of_band_staging_skipped(tmp_path: Path):
    """P1-A: Queued manual BUY at 89 MUST NOT be raised to limit-down 90; out-of-band staging MUST be skipped!"""
    eng = _make_tw_paper_engine(tmp_path, cash_twd=1_000_000.0)
    eng.market_data.set_override("2330", 89.0)
    # Queue overnight BUY LMT 89 (below next day's limit-down 90)
    eng.place_spot_order(
        SpotOrderRequest(
            symbol="2330",
            action="BUY",
            quantity=100,
            order_type="LMT",
            limit_price=89.0,
            tif="ROD",
            queue_for_open=True,
        ),
        idempotency_key="r2-p1a-q-buy-89",
    )
    # Next morning: stock opens at 90 (gap +1.1% < 2% chase cap), today's band is [90, 110]
    eng.market_data.set_override("2330", 90.0)
    eng.broker.get_price_limits = lambda sym: (90.0, 110.0)  # type: ignore[attr-defined]
    placed_prices: list[float] = []
    orig_place = eng.broker.place_order

    def _spy_place(req: BrokerOrderRequest) -> BrokerOrderResult:
        placed_prices.append(float(req.limit_price))
        return orig_place(req)

    eng.broker.place_order = _spy_place  # type: ignore[method-assign]
    eng.process_compensation_queue(force_simulate_open=True)
    # MUST NEVER send an order at 90 above user's 89 limit! Wave 2 (A9): the intent is NOT failed either —
    # it waits in the queue (band_wait) and is placed on the first day 89 is inside the daily band.
    assert placed_prices == []
    comp = eng.db.list_compensation_orders()[0]
    assert comp.status == "queued" and comp.wait_code == "band_wait"
    assert "跌停" in comp.resolution_note

    # Staged TP SELL at 110.5 with limit_up=110 and market=110 (within 0.8% stage band) MUST NOT stage at 110!
    eng2 = _make_tw_paper_engine(tmp_path / "stage", cash_twd=1_000_000.0)
    eng2.market_data.set_override("2330", 100.0)
    eng2.broker.get_price_limits = lambda sym: (90.0, 110.0)  # type: ignore[attr-defined]
    eng2.db.save_settings(
        eng2.db.get_settings().model_copy(update={"proximity_stage_pct": 0.8, "velocity_guard_enabled": False})
    )
    bot = eng2.create_bot(
        CreateBotRequest(
            symbol="2330",
            budget_usd=100_000.0,
            execution_mode="full_auto",
            reference_high=100.0,
            tranche_weights=[100.0, 0.0, 0.0],
            buy_drops_pct=[0.0, 5.0, 10.0],
            tp1_pct=10.5,  # target = 110.5 > limit_up 110!
            tp2_pct=20.0,
        )
    )
    bot.total_shares = 300
    bot.avg_cost = 100.0
    bot.total_cost_basis = 30_000.0
    bot.tranches[0].status = "filled"
    bot.tranches[0].filled_shares = 300
    from backend.engine.calculator import compute_tp_tiers

    bot.tp_tiers = compute_tp_tiers(300, 100.0, 10.5, 20.0, 8.0, market="TW", symbol="2330")
    eng2.db.save_bot(bot)
    assert bot.tp_tiers[0].target_price == 110.5

    # Price hits 110.0 (within 0.8% of 110.5) -> MUST NOT stage below target!
    eng2.market_data.set_override("2330", 110.0)
    eng2.evaluate_all_bots()
    bot_after = eng2.db.get_bot(bot.id)
    assert bot_after is not None
    assert bot_after.tp_tiers[0].status == "waiting"  # NOT staged at 110!


def test_r2_p1_b_and_p2_5_needs_review_sibling_and_rollback_keep_tranche_locked(tmp_path: Path):
    """P1-B & P2-5: A `needs_review` sibling keeps tranche locked when resolving leg A as cancelled;
    `_rollback_unsent_order` also preserves sibling lock!"""
    eng = _make_tw_paper_engine(tmp_path, cash_twd=1_000_000.0)
    eng.market_data.set_override("00878", 22.80)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="00878",
            budget_usd=22_810.0,
            execution_mode="full_auto",
            reference_high=22.80,
            tranche_weights=[100.0, 0.0, 0.0],
            buy_drops_pct=[0.0, 5.0, 10.0],
        )
    )
    cnt = {"n": 0}

    def _submit_two(req: BrokerOrderRequest) -> BrokerOrderResult:
        cnt["n"] += 1
        return BrokerOrderResult(
            broker_order_id=f"SIB-{cnt['n']}",
            status="submitted",
            fill_price=None,
            notional_usd=0.0,
            fee_usd=0.0,
            message="open",
        )

    eng.broker.place_order = _submit_two  # type: ignore[method-assign]
    eng.place_manual_bot_order(bot.id, "BUY", quantity=1200, idempotency_key="r2-p1b-two")  # 1,000 + 200 legs
    ords = eng.db.list_open_orders()
    assert len(ords) == 2
    leg_a, leg_b = ords[0], ords[1]

    # Both legs transition to `needs_review` (e.g., crossed trading date)
    for o in (leg_a, leg_b):
        o.status = "needs_review"
        eng.db.save_order(o)
    b_cur = eng.db.get_bot(bot.id)
    assert b_cur is not None
    b_cur.tranches[0].status = "unknown"
    b_cur.tranches[0].staged_order_id = leg_a.broker_order_id
    eng.db.save_bot(b_cur)

    # Resolve leg A as cancelled while leg B is STILL `needs_review`!
    eng.resolve_review_order(leg_a.id, action="mark_cancelled", note="leg A not filled")
    b_after = eng.db.get_bot(bot.id)
    assert b_after is not None
    # Tranche MUST remain locked to `needs_review` sibling leg B (status='unknown', NOT 'waiting'!)
    assert b_after.tranches[0].status == "unknown"
    assert b_after.tranches[0].staged_order_id == leg_b.broker_order_id
    assert eng._remaining_tranche_shares(b_after, b_after.tranches[0]) == 800  # planned 1,000 - open 200 odd leg

    # P2-5: `_rollback_unsent_order` on a blocked synthetic 3rd order MUST NOT unlock while leg B is still reserved!
    from backend.models import OrderRecord

    ord_c = OrderRecord(
        id="ord-unsent-c",
        broker_order_id="",
        broker_type="paper_tw",
        bot_id=bot.id,
        bot_name=bot.name,
        leg_type="tranche",
        leg_index=1,
        cycle_count=b_after.cycle_count,
        symbol="00878",
        action="BUY",
        order_type="LMT",
        tif="ROD",
        quantity=500,
        limit_price=22.80,
        notional_usd=11400.0,
        fee_usd=3.0,
        status="pending_submit",
        created_at="2026-10-09T01:00:00+00:00",
    )
    eng.db.save_order(ord_c)
    b_after.tranches[0].status = "submitted"
    b_after.tranches[0].staged_order_id = ord_c.id
    eng.db.save_bot(b_after)
    eng._rollback_unsent_order(ord_c.id, bot_id=bot.id, leg_type="tranche", leg_index=1)
    b_after_rb = eng.db.get_bot(bot.id)
    assert b_after_rb is not None
    assert b_after_rb.tranches[0].status == "unknown"
    assert b_after_rb.tranches[0].staged_order_id == leg_b.broker_order_id


def test_r2_p1_c_p1_e_p2_3_p2_7_shioaji_tw_morning_retry_t0_receivable_and_lot_map(monkeypatch, tmp_path: Path):
    """P1-C, P1-E, P2-3, P2-7: Morning stale-contract retry + stale reference ignored + T=0 receivable before 10:00
    + immutable order_id->lot map + `unknown` update moves order to `needs_review`!"""
    fake_sj = _build_fake_shioaji_sdk()
    fake_api = _FakeShioajiAPI(signed=True)
    c_old = fake_api.ensure_tw_contract("2330", ref=999.0, limit_up=1098.0, limit_down=900.0)
    c_old.update_date = "2026/10/07"
    fetch_n = {"n": 0}

    def _fetch_contracts(**kw):
        fetch_n["n"] += 1
        if fetch_n["n"] >= 2:
            c_new = fake_api.ensure_tw_contract("2330", ref=1050.0, limit_up=1155.0, limit_down=945.0)
            c_new.update_date = "2026/10/08"

    fake_api.fetch_contracts = _fetch_contracts
    fake_sj.Shioaji = lambda simulation=True: fake_api

    b = ShioajiTWBroker(
        AppSettings(broker_type="shioaji_tw_live", shioaji_simulation=False, shioaji_api_key="K", shioaji_secret_key="S", shioaji_ca_path="/c.pfx", shioaji_ca_password="pw"),
        MarketDataProvider(enable_live_yahoo=False, market="TW"),
    )
    monkeypatch.setattr(ShioajiTWBroker, "_import_shioaji", staticmethod(lambda: fake_sj))
    assert b.connect().connected is True

    # Roll over to 2026-10-08 (Thursday trading day): at 00:05 AM MUST NOT burn a midnight fetch!
    import backend.brokers.shioaji_tw as sj_tw_mod

    class _EarlyMorningDT(datetime):
        @classmethod
        def now(cls, tz=None):
            return datetime(2026, 10, 8, 0, 5, 0, tzinfo=tz or TW_TZ)

    monkeypatch.setattr(sj_tw_mod, "datetime", _EarlyMorningDT)
    monkeypatch.setattr(ShioajiTWBroker, "_today_tw_date_str", staticmethod(lambda: "2026-10-08"))
    c0 = b._get_tw_contract("2330")
    assert fetch_n["n"] == 0
    assert b._contract_limits_fresh_today(c0) is False

    # At 08:05 TW, first post-08:00 fetch runs (still returns stale 2026/10/07 contract -> NOT cached, NOT marked done)
    class _Morning805DT(datetime):
        @classmethod
        def now(cls, tz=None):
            return datetime(2026, 10, 8, 8, 5, 0, tzinfo=tz or TW_TZ)

    monkeypatch.setattr(sj_tw_mod, "datetime", _Morning805DT)
    c1 = b._get_tw_contract("2330")
    assert fetch_n["n"] == 1
    assert b._contract_limits_fresh_today(c1) is False
    # Stale contract MUST NOT be cached and MUST NOT mark daily refetch done!
    assert "2330" not in b._contract_cache
    assert b._contract_refetch_done_tw_date != "2026-10-08"
    # Snapshot MUST ignore stale contract.reference (999.0) for prev_close!
    snap_stale = types.SimpleNamespace(code="2330", close=1050.0, change_price=10.0, change_rate=1.0, ts=0)
    q_s = b._parse_snapshot_quote("2330", snap_stale)
    assert q_s is not None and q_s.prev_close == 1040.0  # close - change_price, NOT stale 999.0!

    # Simulate morning 09:15 TW and > 180s elapsed -> retry fetches fresh 2026/10/08 contract!
    class _MorningDT(datetime):
        @classmethod
        def now(cls, tz=None):
            return datetime(2026, 10, 8, 9, 15, 0, tzinfo=tz or TW_TZ)

    monkeypatch.setattr(sj_tw_mod, "datetime", _MorningDT)
    b._contract_refetch_last_mono = time.monotonic() - 300.0
    c2 = b._get_tw_contract("2330")
    assert fetch_n["n"] == 2
    assert b._contract_limits_fresh_today(c2) is True
    assert b._contract_refetch_done_tw_date == "2026-10-08"
    assert b.get_price_limits("2330") == (945.0, 1155.0)

    # P1-E: Before 10:00 AM TW (09:15 AM), positive T=0 settlement MUST count in pending_receivable (not dropped!)
    fake_api.settlements_tw = [
        types.SimpleNamespace(date="2026-10-09", amount=50_000.0, T=0),
        types.SimpleNamespace(date="2026-10-09", amount=-10_000.0, T=0),
    ]
    bal = b.get_account_balance()
    assert bal is not None
    assert bal.available_cash_usd == 500_000.0  # Raw bank balance NOT inflated!
    assert bal.pending_receivable_usd == 50_000.0
    assert bal.pending_payable_usd == 10_000.0

    # P2-3: Placement lot map survives `_refresh_broker_trades()` even if list_trades returns `order_lot=None`!
    r_odd = b.place_order(
        BrokerOrderRequest(symbol="2330", action="BUY", quantity=50, order_type="LMT", limit_price=1050.0, tif="ROD")
    )
    oid = r_odd.broker_order_id
    fake_api.trades[0].order.order_lot = None  # Broker drops order_lot!
    fake_api.trades[0].status.status = "Filled"
    fake_api.trades[0].status.deals = [types.SimpleNamespace(price=1050.0, quantity=50)]
    b._refresh_broker_trades()
    u_odd = b.sync_open_orders([oid], force=False)[oid]
    assert u_odd.status == "filled"
    assert u_odd.filled_qty == 50  # Resolved from immutable `_order_lot_mult_by_id` (1x, NOT 1000x, NOT unknown!)

    # Engine P2-3: An `unknown` BrokerOrderUpdate transitions local order to `needs_review`!
    eng = _make_tw_paper_engine(tmp_path / "unk_upd", cash_twd=1_000_000.0)
    eng.market_data.set_override("2330", 1000.0)
    res_rest = eng.place_spot_order(
        SpotOrderRequest(symbol="2330", action="BUY", quantity=100, order_type="LMT", limit_price=950.0, tif="ROD"),
        idempotency_key="r2-p2-3-unk",
    )
    bid = res_rest["order"]["broker_order_id"]
    ev_u = eng._process_single_order_update(
        BrokerOrderUpdate(
            broker_order_id=bid,
            symbol="2330",
            action="BUY",
            status="unknown",
            order_qty=100,
            filled_qty=0,
            message="missing order_lot",
        )
    )
    assert ev_u is not None and ev_u["event"] == "order_needs_review"
    ord_after = eng.db.get_order_by_id(res_rest["order"]["id"])
    assert ord_after is not None and ord_after.status == "needs_review"


def test_r2_p1_d_p2_1_p2_2_resting_sell_shortfall_crash_recovery_telegram_and_1leg_replay(tmp_path: Path):
    """P1-D, P2-1, P2-2: Resting SELL partial split shortfall creates remainder + Telegram formatter works
    + crash recovery sums `find_orders_by_comp_id` + 1-leg partial failure replays preserve `partial_failure=True`!"""
    from backend.notifier import format_event_telegram_html

    # P2-1: Telegram formatter supports `compensation_partial_shortfall`
    tg_msg = format_event_telegram_html(
        {
            "event": "compensation_partial_shortfall",
            "account_id": "shioaji_tw_live",
            "account_label": "永豐台股實盤",
            "symbol": "00878",
            "action": "SELL",
            "planned_qty": 1000,
            "sent_qty": 500,
            "shortfall_qty": 500,
            "remainder_comp_id": "comp-rem1",
            "reason": "test shortfall",
        }
    )
    assert tg_msg is not None and "500" in tg_msg and "00878" in tg_msg

    # P1-D / Wave 2 (A2-comp): a LEGACY software resting SELL (1,500 -> 1,000 + 500) is migrated back to `queued`
    # and placed as a real limit at its locked price; leg 2 rejects -> a queued 500-share remainder (no resting_limit)
    eng = _make_tw_paper_engine(tmp_path / "rest_sell", cash_twd=1_000_000.0)
    eng.market_data.set_override("00878", 22.80)
    eng._t0_locked = lambda **_k: 0  # seed buy is not the subject here (T+1 covered in test_phase19_p1)
    eng.place_spot_order(
        SpotOrderRequest(symbol="00878", action="BUY", quantity=1500, order_type="LMT", limit_price=22.80, tif="ROD"),
        idempotency_key="r2-p1d-seed",
    )
    eng.db.save_compensation_order(
        QueuedCompensationOrder(
            id="comp-rest-sell-1000",
            source="spot",
            leg_type="spot",
            reason="resting sell test",
            symbol="00878",
            action="SELL",
            order_type="LMT",
            tif="ROD",
            quantity=1500,
            original_trigger_price=22.80,
            resting_limit_price=22.80,
            min_sell_floor_price=22.80,
            status="resting_limit",
        )
    )
    calls = {"n": 0}
    orig_place = eng.broker.place_order

    def _sell_1_reject_2(req: BrokerOrderRequest) -> BrokerOrderResult:
        calls["n"] += 1
        if calls["n"] == 1:
            return orig_place(req)
        return BrokerOrderResult(
            broker_order_id="", status="rejected", fill_price=None, notional_usd=0.0, fee_usd=0.0, message="reject leg 2"
        )

    eng.broker.place_order = _sell_1_reject_2  # type: ignore[method-assign]
    mig = eng.evaluate_resting_compensation_orders()
    assert [e["event"] for e in mig] == ["compensation_migrated"]
    assert eng.db.get_compensation_order("comp-rest-sell-1000").status == "queued"
    evs = eng.process_compensation_queue(force_simulate_open=True)
    assert any(e.get("event") == "compensation_partial_shortfall" for e in evs)
    assert [c for c in eng.db.list_compensation_orders() if c.status == "resting_limit"] == []
    rems = [c for c in eng.db.list_compensation_orders() if c.status == "queued"]
    assert len(rems) == 1 and rems[0].quantity == 500

    # P2-2: 1-leg partial failure replay on BOTH spot AND manual bot MUST preserve `partial_failure=True`!
    eng2 = _make_tw_paper_engine(tmp_path / "replay1", cash_twd=1_000_000.0)
    eng2.market_data.set_override("00878", 22.80)
    c2 = {"n": 0}
    orig2 = eng2.broker.place_order

    def _one_ok_one_rej(req: BrokerOrderRequest) -> BrokerOrderResult:
        c2["n"] += 1
        if c2["n"] == 1:
            return orig2(req)
        return BrokerOrderResult(
            broker_order_id="", status="rejected", fill_price=None, notional_usd=0.0, fee_usd=0.0, message="leg2 fail"
        )

    eng2.broker.place_order = _one_ok_one_rej  # type: ignore[method-assign]
    r_spot1 = eng2.place_spot_order(
        SpotOrderRequest(symbol="00878", action="BUY", quantity=1500, order_type="LMT", limit_price=22.80, tif="ROD"),
        idempotency_key="r2-p2-2-spot",
    )
    assert r_spot1["partial_failure"] is True and r_spot1["split_legs_count"] == 1
    r_spot_rep = eng2.place_spot_order(
        SpotOrderRequest(symbol="00878", action="BUY", quantity=1500, order_type="LMT", limit_price=22.80, tif="ROD"),
        idempotency_key="r2-p2-2-spot",
    )
    assert r_spot_rep["idempotent_replay"] is True
    assert r_spot_rep["partial_failure"] is True
    assert r_spot_rep["requested_quantity"] == 1500  # Wave 2 (B4): 1,000 whole lot sent + 500 odd leg rejected
    assert r_spot_rep["sent_quantity"] == 1000
    assert r_spot_rep["failed_quantity"] == 500
    assert r_spot_rep["filled"] is False

    # Manual bot 1-leg partial failure replay
    bot_r = eng2.create_bot(
        CreateBotRequest(
            symbol="00878",
            budget_usd=22_810.0,
            reference_high=22.80,
            tranche_weights=[100.0, 0.0, 0.0],
        )
    )
    c2["n"] = 0
    r_mb1 = eng2.place_manual_bot_order(bot_r.id, "BUY", quantity=1500, idempotency_key="r2-p2-2-mb")
    assert r_mb1["partial_failure"] is True
    r_mb_rep = eng2.place_manual_bot_order(bot_r.id, "BUY", quantity=1500, idempotency_key="r2-p2-2-mb")
    assert r_mb_rep["idempotent_replay"] is True
    assert r_mb_rep["partial_failure"] is True
    assert r_mb_rep["requested_quantity"] == 1500
    assert r_mb_rep["sent_quantity"] == 1000
    assert r_mb_rep["failed_quantity"] == 500

    # P1-D crash recovery (`_finalize_comp_with_existing_order`) detects partial 500/1000 and enqueues 500 remainder!
    comp_crash = QueuedCompensationOrder(
        id="comp-crash-1000",
        source="spot",
        leg_type="spot",
        reason="crash recovery test",
        symbol="00878",
        action="SELL",
        order_type="LMT",
        tif="ROD",
        quantity=1000,
        original_trigger_price=22.80,
        status="processing",
    )
    eng2.db.save_compensation_order(comp_crash)
    from backend.models import OrderRecord

    ord_half = OrderRecord(
        id="ord-crash-half",
        broker_order_id="PTW-HALF",
        broker_type="paper_tw",
        comp_id="comp-crash-1000",
        symbol="00878",
        action="SELL",
        order_type="LMT",
        tif="ROD",
        quantity=500,
        filled_quantity=500,
        limit_price=22.80,
        fill_price=22.80,
        notional_usd=11400.0,
        fee_usd=14.0,
        status="filled",
        created_at="2026-10-09T01:00:00+00:00",
    )
    eng2.db.save_order(ord_half)
    eng2._finalize_comp_with_existing_order(comp_crash, ord_half, "2026-10-09T01:05:00+00:00")
    rems_crash = [c for c in eng2.db.list_compensation_orders() if c.status == "queued" and c.quantity == 500]
    assert len(rems_crash) == 1
    assert rems_crash[0].id == "comp-crash-1000-rem"


# ============================================================================
# Round 3 Regression Tests (P1-1, P1-2, P2-1, P3-1)
# ============================================================================


def test_r3_p1_1_atomic_remainder_no_duplicate_on_sqlite_lock(tmp_path: Path):
    """P1-1: If saving the original item fails right after the remainder write (SQLite lock),
    the atomic rollback + deterministic `f'{item.id}-rem'` ID leaves EXACTLY ONE remainder after recovery!"""
    import sqlite3

    eng = _make_tw_paper_engine(tmp_path / "p1_1", cash_twd=1_000_000.0)
    eng.market_data.set_override("00878", 22.80)
    res_q = eng.place_spot_order(
        SpotOrderRequest(
            symbol="00878",
            action="BUY",
            quantity=1500,  # Wave 2 (B4): 1,000 whole-lot + 500 odd-lot legs
            order_type="LMT",
            limit_price=22.80,
            tif="ROD",
            queue_for_open=True,
        ),
        idempotency_key="r3-p1-1-lock",
    )
    orig_comp_id = res_q["compensation"]["id"]

    # Leg 1 fills (500), Leg 2 rejects -> partial split shortfall!
    calls = {"n": 0}
    orig_place = eng.broker.place_order

    def _ok_then_rej(req: BrokerOrderRequest) -> BrokerOrderResult:
        calls["n"] += 1
        if calls["n"] == 1:
            return orig_place(req)
        return BrokerOrderResult(
            broker_order_id="", status="rejected", fill_price=None, notional_usd=0.0, fee_usd=0.0, message="reject leg 2"
        )

    eng.broker.place_order = _ok_then_rej  # type: ignore[method-assign]

    # Fail the FIRST time the original comp is saved as `executed` (right after rem_comp save inside atomic tx!)
    orig_save_comp = eng.db.save_compensation_order
    lock_fired = {"done": False}

    def _flaky_save_comp(c: QueuedCompensationOrder):
        if c.id == orig_comp_id and c.status == "executed" and not lock_fired["done"]:
            lock_fired["done"] = True
            raise sqlite3.OperationalError("database is locked")
        return orig_save_comp(c)

    eng.db.save_compensation_order = _flaky_save_comp  # type: ignore[method-assign]
    eng.process_compensation_queue(force_simulate_open=True)
    assert lock_fired["done"] is True

    # Because save rolled back atomically and recovery finalized via `_finalize_comp_with_existing_order`,
    # there MUST be EXACTLY ONE remainder (never 2!) with deterministic ID `f"{orig_comp_id}-rem"`!
    all_comps = eng.db.list_compensation_orders()
    rems = [c for c in all_comps if c.id != orig_comp_id]
    assert len(rems) == 1
    assert rems[0].id == f"{orig_comp_id}-rem"
    assert rems[0].quantity == 500
    assert rems[0].status == "queued"

    # Calling `_finalize_comp_with_existing_order` AGAIN must STILL leave strictly ONE remainder!
    orig_item = eng.db.get_compensation_order(orig_comp_id)
    assert orig_item is not None and orig_item.status == "executed"
    ex_ord = eng.db.find_orders_by_comp_id(orig_comp_id)[0]
    eng._finalize_comp_with_existing_order(orig_item, ex_ord, "2026-10-08T01:10:00+00:00")
    rems_again = [c for c in eng.db.list_compensation_orders() if c.id != orig_comp_id]
    assert len(rems_again) == 1


def test_r3_p1_2_crash_recovery_counts_cancelled_and_trimmed_and_skips_us(tmp_path: Path):
    """P1-2:
    1. Restart with leg 1 filled (500) + leg 2 partly filled (300) then cancelled (order qty 500) -> ZERO remainder!
    2. Budget-trimmed BUY (1000 -> 985) whose final save hits SQLite lock -> ZERO remainder!
    3. US non-TW account recovery NEVER creates a remainder!
    """
    import sqlite3
    from backend.models import OrderRecord

    # 1. Leg 1 filled (500) + Leg 2 partly filled then cancelled (order qty 500) -> 500 + 500 == 1000 -> ZERO remainder!
    eng = _make_tw_paper_engine(tmp_path / "cancel_leg", cash_twd=1_000_000.0)
    comp = QueuedCompensationOrder(
        id="comp-r3-cancel",
        source="spot",
        leg_type="spot",
        reason="cancel recovery test",
        symbol="00878",
        action="BUY",
        order_type="LMT",
        tif="ROD",
        quantity=1000,
        original_trigger_price=22.80,
        status="processing",
    )
    eng.db.save_compensation_order(comp)
    o1 = OrderRecord(
        id="ord-c1",
        broker_order_id="TW-C1",
        broker_type="paper_tw",
        comp_id=comp.id,
        symbol="00878",
        action="BUY",
        order_type="LMT",
        tif="ROD",
        quantity=500,
        filled_quantity=500,
        limit_price=22.80,
        fill_price=22.80,
        notional_usd=11400.0,
        fee_usd=3.0,
        status="filled",
        created_at="2026-10-08T01:00:00+00:00",
    )
    o2 = OrderRecord(
        id="ord-c2",
        broker_order_id="TW-C2",
        broker_type="paper_tw",
        comp_id=comp.id,
        symbol="00878",
        action="BUY",
        order_type="LMT",
        tif="ROD",
        quantity=500,
        filled_quantity=300,
        limit_price=22.80,
        fill_price=22.80,
        notional_usd=11400.0,
        fee_usd=2.0,
        status="cancelled",
        created_at="2026-10-08T01:00:01+00:00",
    )
    eng.db.save_order(o1)
    eng.db.save_order(o2)
    eng._finalize_comp_with_existing_order(comp, o1, "2026-10-08T01:05:00+00:00")
    assert [c for c in eng.db.list_compensation_orders() if c.id != comp.id] == []

    # 2. Budget-trimmed BUY (1000 trimmed to ~985 by budget cap) whose final save hits SQLite lock -> ZERO remainder!
    eng2 = _make_tw_paper_engine(tmp_path / "trim_lock", cash_twd=1_000_000.0)
    eng2.market_data.set_override("00878", 22.80)
    comp_trim = QueuedCompensationOrder(
        id="comp-r3-trim",
        source="spot",
        leg_type="spot",
        reason="budget trim test",
        symbol="00878",
        action="BUY",
        order_type="MKT",
        tif="ROD",
        quantity=1000,
        original_trigger_price=22.80,
        budget_cap_usd=22_700.0,  # At gap up 23.00 -> trims 1000 -> ~983 shares!
        max_chase_pct=5.0,
        status="queued",
    )
    eng2.db.save_compensation_order(comp_trim)
    eng2.market_data.set_override("00878", 23.00)

    orig_save2 = eng2.db.save_compensation_order
    lock2 = {"done": False}

    def _lock_final_save(c: QueuedCompensationOrder):
        if c.id == comp_trim.id and c.status == "executed" and not lock2["done"]:
            lock2["done"] = True
            raise sqlite3.OperationalError("database is locked")
        return orig_save2(c)

    eng2.db.save_compensation_order = _lock_final_save  # type: ignore[method-assign]
    eng2.process_compensation_queue(force_simulate_open=True)
    assert lock2["done"] is True
    # Trimmed quantity was persisted BEFORE sending -> recovery sees exact match -> ZERO remainder!
    assert [c for c in eng2.db.list_compensation_orders() if c.id != comp_trim.id] == []

    # 3. US non-TW account NEVER creates remainder on crash recovery!
    db_us = Database(tmp_path / "us_rec.db", fixed_mode="paper")
    db_us.save_settings(AppSettings(broker_type="paper", enforce_rth_in_paper=False))
    eng_us = StrategyEngine(db_us, MarketDataProvider(enable_live_yahoo=False, market="US"))
    comp_us = QueuedCompensationOrder(
        id="comp-us-trim",
        source="spot",
        leg_type="spot",
        reason="us trim test",
        symbol="SMH",
        action="BUY",
        order_type="LMT",
        tif="DAY",
        quantity=100,
        original_trigger_price=200.0,
        status="processing",
    )
    db_us.save_compensation_order(comp_us)
    o_us = OrderRecord(
        id="ord-us-98",
        broker_order_id="PPR-98",
        broker_type="paper",
        comp_id=comp_us.id,
        symbol="SMH",
        action="BUY",
        order_type="LMT",
        tif="DAY",
        quantity=98,
        filled_quantity=98,
        limit_price=202.0,
        fill_price=202.0,
        notional_usd=19796.0,
        fee_usd=15.84,
        status="filled",
        created_at="2026-10-08T13:32:00+00:00",
    )
    db_us.save_order(o_us)
    eng_us._finalize_comp_with_existing_order(comp_us, o_us, "2026-10-08T13:33:00+00:00")
    assert [c for c in db_us.list_compensation_orders() if c.id != comp_us.id] == []


def test_r3_p2_1_and_p3_1_holiday_no_refetch_loop_and_comp_failed_alert(monkeypatch, tmp_path: Path):
    """P2-1: No contract download loop on weekends/holidays or missing update_date; P3-1: `compensation_failed` alert + Telegram formatter!"""
    import backend.brokers.shioaji_tw as sj_tw_mod
    from backend.notifier import format_event_telegram_html

    fake_sj = _build_fake_shioaji_sdk()
    fake_api = _FakeShioajiAPI(signed=True)
    c_2330 = fake_api.ensure_tw_contract("2330", ref=1000.0, limit_up=1100.0, limit_down=900.0)
    c_2330.update_date = "2026/10/08"
    fetch_calls = {"n": 0}
    fake_api.fetch_contracts = lambda **kw: fetch_calls.__setitem__("n", fetch_calls["n"] + 1)
    fake_sj.Shioaji = lambda simulation=True: fake_api

    b = ShioajiTWBroker(
        AppSettings(broker_type="shioaji_tw_sim", shioaji_api_key="K", shioaji_secret_key="S"),
        MarketDataProvider(enable_live_yahoo=False, market="TW"),
    )
    monkeypatch.setattr(ShioajiTWBroker, "_import_shioaji", staticmethod(lambda: fake_sj))
    assert b.connect().connected is True

    # Weekend Saturday 2026-10-10 at 09:00 TW -> MUST NOT call fetch_contracts at all!
    class _SatDT(datetime):
        @classmethod
        def now(cls, tz=None):
            return datetime(2026, 10, 10, 9, 0, 0, tzinfo=tz or TW_TZ)

    monkeypatch.setattr(sj_tw_mod, "datetime", _SatDT)
    monkeypatch.setattr(ShioajiTWBroker, "_today_tw_date_str", staticmethod(lambda: "2026-10-10"))
    b._get_tw_contract("2330")
    assert fetch_calls["n"] == 0
    assert b._contract_refetch_done_tw_date == "2026-10-10"

    # Trading day 2026-10-12 (Monday) at 09:00 TW with contract lacking `update_date` -> fetches ONCE and marks done!
    c_2330.update_date = None

    class _MonDT(datetime):
        @classmethod
        def now(cls, tz=None):
            return datetime(2026, 10, 12, 9, 0, 0, tzinfo=tz or TW_TZ)

    monkeypatch.setattr(sj_tw_mod, "datetime", _MonDT)
    monkeypatch.setattr(ShioajiTWBroker, "_today_tw_date_str", staticmethod(lambda: "2026-10-12"))
    b._get_tw_contract("2330")
    assert fetch_calls["n"] == 1
    assert b._contract_refetch_done_tw_date == "2026-10-12"
    # Even 10 minutes later, no extra fetch!
    b._contract_refetch_last_mono = time.monotonic() - 600.0
    b._get_tw_contract("2330")
    assert fetch_calls["n"] == 1

    # P3-1: Queued BUY at 89 rejected by limit-down 90 emits `compensation_failed` AND Telegram formats it!
    eng = _make_tw_paper_engine(tmp_path / "p3_1", cash_twd=1_000_000.0)
    eng.market_data.set_override("2330", 89.0)
    eng.place_spot_order(
        SpotOrderRequest(
            symbol="2330",
            action="BUY",
            quantity=100,
            order_type="LMT",
            limit_price=89.0,
            tif="ROD",
            queue_for_open=True,
        ),
        idempotency_key="r3-p3-1-fail-alert",
    )
    eng.market_data.set_override("2330", 90.0)
    eng.broker.get_price_limits = lambda sym: (90.0, 110.0)  # type: ignore[attr-defined]
    evs = eng.process_compensation_queue(force_simulate_open=True)
    # Wave 2 (A9): below today's limit-down is NOT a failure — the intent waits (band_wait) for a later day;
    # broker-rejected reservations still emit `compensation_failed` (see test_r4_p2_1_p3_1...)
    assert [e for e in evs if e.get("event") == "compensation_failed"] == []
    comp_bw = eng.db.list_compensation_orders(status="queued")[0]
    assert comp_bw.wait_code == "band_wait" and "跌停" in comp_bw.resolution_note
    tg_html = format_event_telegram_html(
        {"event": "compensation_failed", "account_id": "shioaji_tw_live", "item": comp_bw.model_dump()}
    )
    assert tg_html is not None and "2330" in tg_html and "跌停" in tg_html


# ============================================================================
# Round 4 Regression Tests (P2-1, P3-1, P3-2, P3-3)
# ============================================================================


def test_r4_p2_1_p3_1_p3_2_p3_3_post08_refresh_rejected_alert_and_planned_exec_qty(monkeypatch, tmp_path: Path):
    """P2-1: No pre-08:00 fetch, no-update_date contract rejected until post-08:00 fetch, 15m retry after 09:15,
    counter reset on `allow_refresh=False` rollover;
    P3-1: Broker-rejected queued spot order emits `compensation_failed`;
    P3-2 & P3-3: Budget trim stores `planned_exec_qty` keeping `status='processing'` & original `quantity`,
    and clears `planned_exec_qty` on postponement so pullback recovers full original quantity!
    """
    import backend.brokers.shioaji_tw as sj_tw_mod

    # 1. P2-1: Contract without `update_date` is NOT fresh before 08:00, and IS fresh after post-08:00 fetch!
    fake_sj = _build_fake_shioaji_sdk()
    fake_api = _FakeShioajiAPI(signed=True)
    c_no_ud = fake_api.ensure_tw_contract("2330", ref=1000.0, limit_up=1100.0, limit_down=900.0)
    c_no_ud.update_date = None
    fetch_cnt = {"n": 0}
    fake_api.fetch_contracts = lambda **kw: fetch_cnt.__setitem__("n", fetch_cnt["n"] + 1)
    fake_sj.Shioaji = lambda simulation=True: fake_api

    b = ShioajiTWBroker(
        AppSettings(broker_type="shioaji_tw_sim", shioaji_api_key="K", shioaji_secret_key="S"),
        MarketDataProvider(enable_live_yahoo=False, market="TW"),
    )
    monkeypatch.setattr(ShioajiTWBroker, "_import_shioaji", staticmethod(lambda: fake_sj))
    assert b.connect().connected is True

    # Simulate yesterday having used 10 attempts, then rolling over via `allow_refresh=False` at 00:10 AM!
    b._contract_refetch_attempts_today = 10

    class _MidnightDT(datetime):
        @classmethod
        def now(cls, tz=None):
            return datetime(2026, 10, 12, 0, 10, 0, tzinfo=tz or TW_TZ)

    monkeypatch.setattr(sj_tw_mod, "datetime", _MidnightDT)
    monkeypatch.setattr(ShioajiTWBroker, "_today_tw_date_str", staticmethod(lambda: "2026-10-12"))
    b._get_tw_contract("2330", allow_refresh=False)
    assert b._contract_refetch_attempts_today == 0  # Counter reset even via allow_refresh=False!
    assert b._contract_limits_fresh_today(c_no_ud) is False  # Missing update_date NOT fresh before 08:00!
    assert fetch_cnt["n"] == 0

    # At 10:00 AM (> 09:15) with a stale update_date, first fetch runs; 10m later does NOT retry; 15m+1s later DOES retry!
    c_no_ud.update_date = "2026-10-09"

    class _MidSessionDT(datetime):
        @classmethod
        def now(cls, tz=None):
            return datetime(2026, 10, 12, 10, 0, 0, tzinfo=tz or TW_TZ)

    monkeypatch.setattr(sj_tw_mod, "datetime", _MidSessionDT)
    b._get_tw_contract("2330")
    assert fetch_cnt["n"] == 1
    assert b._contract_refetch_done_tw_date == ""
    # 10 minutes (< 15m retry interval after 09:15) -> must NOT retry yet
    b._contract_refetch_last_mono = time.monotonic() - 600.0
    b._get_tw_contract("2330")
    assert fetch_cnt["n"] == 1
    # 15m + 1s later -> MUST retry after 09:15!
    b._contract_refetch_last_mono = time.monotonic() - 901.0
    b._get_tw_contract("2330")
    assert fetch_cnt["n"] == 2

    # Once contract has no update_date (Optional in SDK) AFTER a post-08:00 fetch succeeded, it IS fresh & marks done!
    c_no_ud.update_date = None
    b._get_tw_contract("2330")
    assert b._contract_limits_fresh_today(c_no_ud) is True
    assert b._contract_refetch_done_tw_date == "2026-10-12"

    # 2. P3-1: Queued spot order rejected by broker -> `_finalize_comp_with_existing_order` emits `compensation_failed`!
    eng = _make_tw_paper_engine(tmp_path / "rej_alert", cash_twd=1_000_000.0)
    eng.market_data.set_override("2330", 1000.0)
    emitted_kinds: list[str] = []
    orig_emit = eng._emit

    def _spy_emit(event_type: str, payload: dict):
        emitted_kinds.append(event_type)
        return orig_emit(event_type, payload)

    eng._emit = _spy_emit  # type: ignore[method-assign]
    eng.place_spot_order(
        SpotOrderRequest(
            symbol="2330", action="BUY", quantity=100, order_type="LMT", limit_price=1000.0, tif="ROD", queue_for_open=True
        ),
        idempotency_key="r4-p3-1-rej",
    )
    eng.broker.place_order = lambda req: BrokerOrderResult(  # type: ignore[method-assign]
        broker_order_id="", status="rejected", fill_price=None, notional_usd=0.0, fee_usd=0.0, message="exchange reject"
    )
    eng.process_compensation_queue(force_simulate_open=True)
    assert "compensation_failed" in emitted_kinds

    # 3. P3-2 & P3-3: Budget-trimmed BUY keeps `status='processing'` + original `quantity=1000` in DB while storing
    # `planned_exec_qty`, and clears `planned_exec_qty` if postponed for cash so price pullback buys full 1,000!
    eng2 = _make_tw_paper_engine(tmp_path / "trim_postpone", cash_twd=10_000.0)  # Insufficient cash at first!
    eng2.market_data.set_override("00878", 22.80)
    comp_pp = QueuedCompensationOrder(
        id="comp-r4-trim-pp",
        source="spot",
        leg_type="spot",
        reason="trim & postpone test",
        symbol="00878",
        action="BUY",
        order_type="MKT",
        tif="ROD",
        quantity=1000,
        original_trigger_price=22.80,
        budget_cap_usd=22_700.0,
        max_chase_pct=5.0,
        status="queued",
    )
    eng2.db.save_compensation_order(comp_pp)
    eng2.market_data.set_override("00878", 23.00)  # Gaps up -> trims to ~983, then cash-deferred!

    seen_pre_submit_status: list[tuple[str, int, int | None]] = []
    orig_save = eng2.db.save_compensation_order

    def _spy_save(c: QueuedCompensationOrder):
        if c.id == comp_pp.id and c.planned_exec_qty is not None:
            seen_pre_submit_status.append((c.status, c.quantity, c.planned_exec_qty))
        return orig_save(c)

    eng2.db.save_compensation_order = _spy_save  # type: ignore[method-assign]
    eng2.process_compensation_queue(force_simulate_open=True)

    # P3-2: Pre-submit save kept `status == "processing"` (NOT "queued"!) and original `quantity == 1000`!
    assert seen_pre_submit_status
    assert seen_pre_submit_status[0][0] == "processing"
    assert seen_pre_submit_status[0][1] == 1000
    assert 0 < (seen_pre_submit_status[0][2] or 0) < 1000

    # P3-3: After cash postponement, item is back to `queued` with `quantity == 1000` & `planned_exec_qty is None`!
    postponed = eng2.db.get_compensation_order(comp_pp.id)
    assert postponed is not None
    assert postponed.status == "queued"
    assert postponed.quantity == 1000
    assert postponed.planned_exec_qty is None

    # After cash becomes sufficient AND price pulls back below budget cap, the full 1,000 shares are bought!
    pools2 = eng2.db.get_pools()
    pools2.broker_cash_usd = 500_000.0
    eng2.db.save_pools(pools2)
    eng2.market_data.set_override("00878", 22.50)
    eng2.process_compensation_queue(force_simulate_open=True)
    filled_pp = eng2.db.get_compensation_order(comp_pp.id)
    assert filled_pp is not None and filled_pp.status == "executed"
    pp_ords = eng2.db.find_orders_by_comp_id(comp_pp.id)
    assert sum(o.quantity for o in pp_ords if o.status == "filled") == 1000

    # Round 5 P3-1: Stuck `processing` item with `planned_exec_qty=980` and zero orders -> recovery clears `planned_exec_qty`!
    stuck_comp = QueuedCompensationOrder(
        id="comp-r5-stuck-clear",
        source="spot",
        leg_type="spot",
        reason="stuck processing recovery test",
        symbol="00878",
        action="BUY",
        order_type="MKT",
        tif="ROD",
        quantity=1000,
        planned_exec_qty=980,
        original_trigger_price=22.80,
        status="processing",
    )
    eng2.db.save_compensation_order(stuck_comp)
    eng2._recover_stuck_processing_compensations()
    recovered = eng2.db.get_compensation_order(stuck_comp.id)
    assert recovered is not None
    assert recovered.status == "queued"
    assert recovered.quantity == 1000
    assert recovered.planned_exec_qty is None



