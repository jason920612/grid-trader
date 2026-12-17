"""Unit and end-to-end tests for the wide-grid calculator and strategy state machine."""

from __future__ import annotations

from pathlib import Path

import pytest

from backend.tests.live_identity import SyntheticBrokerAdapter
from backend.brokers.base import (
    BrokerAccountBalance,
    BrokerConnectionStatus,
    BrokerOrderRequest,
    BrokerOrderResult,
    BrokerOrderUpdate,
    BrokerPosition,
)
from backend.brokers.paper import MarketDataProvider
from backend.database import Database
from backend.engine.calculator import (
    compute_order_fees,
    compute_profit_skim,
    compute_tranche_plan,
    split_whole_shares_three_tiers,
)
from backend.engine.strategy_engine import StrategyEngine
from backend.models import CreateBotRequest, SpotOrderRequest


def make_engine(
    tmp_path: Path, velocity_guard_enabled: bool = False
) -> tuple[Database, MarketDataProvider, StrategyEngine]:
    db = Database(tmp_path / "test.db")
    s = db.get_settings()
    s.velocity_guard_enabled = velocity_guard_enabled
    db.save_settings(s)
    md = MarketDataProvider(cache_ttl_sec=300, enable_live_yahoo=False)
    eng = StrategyEngine(db=db, market_data=md)
    return db, md, eng


def test_whole_share_three_tier_splits():
    assert split_whole_shares_three_tiers(0) == (0, 0, 0)
    assert split_whole_shares_three_tiers(1) == (0, 0, 1)
    assert split_whole_shares_three_tiers(2) == (1, 0, 1)
    assert split_whole_shares_three_tiers(3) == (1, 1, 1)
    assert split_whole_shares_three_tiers(10) == (3, 3, 4)
    assert split_whole_shares_three_tiers(17) == (5, 5, 7)


def test_deep_dip_prevents_firing_all_bullets_day_one(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    # SMH fallback is 449.22 vs 52w high 671.83 (-33.1%)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=19272.0,
            tranche_weights=[25.0, 31.0, 44.0],
            buy_drops_pct=[0.0, 10.0, 20.0],
            immediate_first_tranche=True,
        )
    )

    assert bot.tranches[0].status == "filled"
    assert bot.tranches[1].status == "waiting"
    assert bot.tranches[2].status == "waiting"
    # T2 must anchor at -10% below T1 fill price (~404.30), NOT -10% below 671.83!
    assert bot.tranches[1].trigger_price == round(bot.t1_anchor_price * 0.90, 2)
    assert bot.tranches[2].trigger_price == round(bot.t1_anchor_price * 0.80, 2)

    # Evaluating again at the same price must NOT trigger T2 or T3
    events = eng.evaluate_bot(bot)
    assert events == []


def test_direct_execution_deduplication_and_kill_switch(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    md.set_override("GRID", 100.0)
    # Kill Switch on -> neither the immediate first tranche, the tick loop, nor a manual order may buy
    settings = db.get_settings()
    settings.kill_switch = True
    db.save_settings(settings)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="GRID",
            strategy_type="wide_grid",
            anchor_mode="deep_dip",
            budget_usd=19272.0,
            immediate_first_tranche=True,
        )
    )
    eng.evaluate_all_bots()
    with pytest.raises(ValueError, match="全域急停"):
        eng.place_manual_bot_order(bot.id, "BUY")
    assert db.list_orders() == []
    assert db.get_bot(bot.id).total_shares == 0

    # Kill Switch off -> the trigger fills directly on the next tick, exactly once
    settings.kill_switch = False
    db.save_settings(settings)
    evs = eng.evaluate_all_bots()
    assert [e["event"] for e in evs] == ["order_filled"]
    updated = db.get_bot(bot.id)
    assert updated is not None
    assert updated.total_shares == bot.tranches[0].planned_shares
    assert updated.status == "holding"

    # Re-evaluating must not buy again
    eng.evaluate_all_bots()
    assert len(db.list_orders()) == 1
    assert db.list_signals() == []


def test_full_cycle_tp1_tp2_trailing_stop_skim_and_reset(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    md.set_override("GRID", 100.0)

    bot = eng.create_bot(
        CreateBotRequest(
            symbol="GRID",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=12000.0,
            tranche_weights=[25.0, 31.0, 44.0],
            buy_drops_pct=[0.0, 10.0, 20.0],
            tp1_pct=20.0,
            tp2_pct=30.0,
            trailing_stop_pct=10.0,
            skim_ratio_pct=70.0,
            immediate_first_tranche=True,
        )
    )
    # T1 bought at $100 with ~$3000 -> 29 shares (accounting for 0.08% fee)
    assert bot.total_shares == 29
    assert bot.avg_cost == 100.0
    assert [t.planned_shares for t in bot.tp_tiers] == [9, 9, 11]

    # Rally +22% -> TP1 triggers (sells 9 shares @ $122)
    md.set_override("GRID", 122.0)
    eng.evaluate_all_bots()
    bot = db.get_bot(bot.id)
    assert bot.total_shares == 20
    assert bot.tp_tiers[0].status == "filled"
    assert bot.skimmed_profit_usd > 0

    # Rally +35% -> TP2 triggers (sells half of remaining 20 = 10 shares @ $135) & arms Trailing Stop!
    md.set_override("GRID", 135.0)
    eng.evaluate_all_bots()
    bot = db.get_bot(bot.id)
    assert bot.total_shares == 10
    assert bot.tp_tiers[1].status == "filled"
    assert bot.trailing_armed is True
    assert bot.status == "trailing"

    # Continues rallying to $150 -> trailing_high rises to 150, stop line = 135
    md.set_override("GRID", 150.0)
    eng.evaluate_all_bots()
    bot = db.get_bot(bot.id)
    assert bot.trailing_high_price == 150.0
    assert bot.total_shares == 10  # still holding!

    # Pulls back -10% to $134.5 -> Trailing Stop triggers final 10 shares & resets to Cycle 2!
    md.set_override("GRID", 134.5)
    eng.evaluate_all_bots()
    bot = db.get_bot(bot.id)
    assert bot.total_shares == 0
    assert bot.cycle_count == 2
    assert bot.status == "monitoring"
    # P1-13: After trailing-stop exit at $134.5, anchor Cycle 2 at exit fill price ($134.5),
    # NOT stale pre-pullback $150 high (which would put B1 -6% = $141 > $134.5 and instantly rebuy!).
    assert bot.reference_high == 134.5
    # Wave 2 (B5): the new cycle keeps the user's OWN anchor_mode / buy_drops_pct (no silent swing_high rewrite)
    assert bot.anchor_mode == "deep_dip"
    assert bot.buy_drops_pct == [0.0, 10.0, 20.0]
    assert bot.tranches[0].drop_pct == 0.0

    # Ledger has 3 profit-skimming entries & skimmed cash pool increased
    ledger = db.list_ledger()
    assert len(ledger) == 3
    pools = db.get_pools()
    assert pools.skimmed_cash_pool_usd == round(sum(e.profit_skimmed_usd for e in ledger), 2)


def test_buying_power_guard_and_monthly_quota_warning_at_50k(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    # Place a $45,000 paper bot fill first (leaving ~$8,900 broker cash)
    md.set_override("QQQM", 250.0)
    eng.create_bot(
        CreateBotRequest(
            symbol="QQQM",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=45000.0,
            tranche_weights=[100.0, 0.0, 0.0],
            buy_drops_pct=[0.0, 10.0, 20.0],
            immediate_first_tranche=True,
        )
    )
    # Attempting $12,000 when only ~$8,900 cash remains is safely blocked by buying-power check
    blocked = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            anchor_mode="deep_dip",
            budget_usd=12000.0,
            tranche_weights=[100.0, 0.0, 0.0],
            buy_drops_pct=[0.0, 10.0, 20.0],
            immediate_first_tranche=True,
        )
    )
    assert blocked.total_shares == 0
    assert [o for o in db.list_orders() if o.bot_id == blocked.id] == []
    cash_before = db.get_pools().broker_cash_usd

    # A $7,500 order fits remaining cash (~$8,900) AND crosses the $50,000 monthly SinoPac cap!
    prev = eng.preview_spot_order(
        SpotOrderRequest(symbol="GRID", action="BUY", order_type="LMT", quantity=50, limit_price=145.0)
    )
    assert "50,000" in (prev["fees"]["warning"] or "")
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="GRID",
            strategy_type="wide_grid",
            anchor_mode="deep_dip",
            budget_usd=7500.0,
            tranche_weights=[100.0, 0.0, 0.0],
            buy_drops_pct=[0.0, 10.0, 20.0],
            immediate_first_tranche=True,
        )
    )
    orders = [o for o in db.list_orders() if o.bot_id == bot.id]
    assert len(orders) == 1 and orders[0].status == "filled"
    # The directly executed order is billed at the blended rate, i.e. above the 0.08% promo rate
    assert orders[0].fee_usd > round(orders[0].notional_usd * 0.0008, 2) + 1.0
    assert db.get_pools().broker_cash_usd == pytest.approx(
        cash_before - orders[0].notional_usd - orders[0].fee_usd, abs=0.01
    )


def test_fee_breakdown_taf_and_overflow_above_50k():
    # Under $50k BUY: 0.08% promo, $0 TAF
    buy_f = compute_order_fees(
        action="BUY",
        quantity=10,
        unit_price=400.0,
        monthly_used_before_usd=10000.0,
        monthly_cap_usd=50000.0,
        promo_fee_rate_pct=0.08,
        overflow_fee_rate_pct=1.0,
    )
    assert buy_f.gross_order_value_usd == 4000.0
    assert buy_f.commission_usd == 3.20
    assert buy_f.taf_fee_usd == 0.0
    assert buy_f.net_settlement_usd == 4003.20
    assert buy_f.cash_delta_usd == -4003.20
    assert buy_f.is_overflow_rate is False

    # SELL 100 shares crossing $50k cap ($45k used + $10k sell -> $5k @ 0.08% + $5k @ 1.0% + FINRA TAF $0.02)
    sell_f = compute_order_fees(
        action="SELL",
        quantity=100,
        unit_price=100.0,
        monthly_used_before_usd=45000.0,
        monthly_cap_usd=50000.0,
        promo_fee_rate_pct=0.08,
        overflow_fee_rate_pct=1.0,
    )
    assert sell_f.gross_order_value_usd == 10000.0
    assert sell_f.is_overflow_rate is True
    assert sell_f.commission_usd == 54.00  # 5000*0.0008 (4) + 5000*0.01 (50)
    assert sell_f.taf_fee_usd == 0.02  # ceil(100 * 0.000166 * 100)/100
    assert sell_f.total_fees_usd == 54.02
    assert sell_f.net_settlement_usd == 9945.98  # net cash coming back!
    assert sell_f.cash_delta_usd == 9945.98
    assert sell_f.warning is not None and "50,000" in sell_f.warning


def test_direct_spot_manual_buy_and_sell_flow(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    md.set_override("TSLA", 400.0)
    initial_cash = db.get_pools().broker_cash_usd

    # Preview buy 10 shares @ $400 -> $4,000 gross + $3.20 fee = $4,003.20 out
    prev_buy = eng.preview_spot_order(
        SpotOrderRequest(symbol="TSLA", action="BUY", order_type="LMT", quantity=10, limit_price=400.0)
    )
    assert prev_buy["fees"]["gross_order_value_usd"] == 4000.0
    assert prev_buy["fees"]["net_settlement_usd"] == 4003.20
    assert prev_buy["sufficient_funds"] is True

    # Execute buy
    eng.place_spot_order(
        SpotOrderRequest(symbol="TSLA", action="BUY", order_type="LMT", quantity=10, limit_price=400.0)
    )
    assert db.get_pools().broker_cash_usd == round(initial_cash - 4003.20, 2)
    pos = db.get_manual_position("TSLA")
    assert pos is not None and pos.shares == 10 and pos.avg_cost == 400.0

    # Price rises to $450 -> preview sell all 10 shares -> $4,500 gross - $3.60 comm - $0.01 TAF = $4,496.39 back
    md.set_override("TSLA", 450.0)
    prev_sell = eng.preview_spot_order(
        SpotOrderRequest(symbol="TSLA", action="SELL", order_type="MKT", quantity=10)
    )
    assert prev_sell["fees"]["gross_order_value_usd"] == 4500.0
    assert prev_sell["fees"]["commission_usd"] == 3.60
    assert prev_sell["fees"]["taf_fee_usd"] == 0.01
    assert prev_sell["fees"]["net_settlement_usd"] == 4496.39
    # R19-18: fee-inclusive sell preview PnL subtracts buy cost basis ($4,003.20) from signed net ($4,496.39).
    assert prev_sell["estimated_realized_pnl_usd"] == 493.19
    assert prev_sell["sufficient_shares"] is True

    # Execute sell
    eng.place_spot_order(
        SpotOrderRequest(symbol="TSLA", action="SELL", order_type="MKT", quantity=10)
    )
    assert db.get_manual_position("TSLA") is None
    assert db.get_pools().broker_cash_usd == round(initial_cash - 4003.20 + 4496.39, 2)


def test_us_market_session_clock_and_open_buffer():
    from datetime import datetime, timezone
    from backend.engine.market_hours import get_us_market_session

    # 2026-12-03 22:20 TW = 09:20 ET (winter pre-open 15-min digest window)
    pre = get_us_market_session(datetime(2026, 12, 3, 14, 20, tzinfo=timezone.utc), open_buffer_minutes=2)
    assert pre.session == "pre_market"
    assert pre.can_execute_rth_now is False
    assert pre.is_preopen_digest_window is True

    # 2026-12-03 22:31 TW = 09:31 ET (inside 2-minute open buffer!)
    buf = get_us_market_session(datetime(2026, 12, 3, 14, 31, tzinfo=timezone.utc), open_buffer_minutes=2)
    assert buf.session == "rth_open_buffer"
    assert buf.is_open_buffer is True
    assert buf.can_execute_rth_now is False

    # 2026-12-03 22:32 TW = 09:32 ET (past buffer -> live execution enabled!)
    live = get_us_market_session(datetime(2026, 12, 3, 14, 32, tzinfo=timezone.utc), open_buffer_minutes=2)
    assert live.session == "rth"
    assert live.can_execute_rth_now is True

    # 2026-12-03 12:00 TW = 23:00 ET previous day (US 23h overnight session)
    night = get_us_market_session(datetime(2026, 12, 3, 4, 0, tzinfo=timezone.utc), open_buffer_minutes=2)
    assert night.session == "overnight_23h"
    assert night.can_execute_rth_now is False


def test_off_hours_compensation_gap_down_fill_and_gap_up_rests_at_cap(tmp_path: Path):
    """Wave 2 (A1): a gap above the user's limit NEVER cancels the reservation — it rests as a real limit at the cap."""
    db, md, eng = make_engine(tmp_path)
    md.set_override("SMH", 450.0)
    md.set_override("GRID", 150.0)
    r1 = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=5, limit_price=450.0, queue_for_open=True)
    )
    r2 = eng.place_spot_order(
        SpotOrderRequest(symbol="GRID", action="BUY", order_type="LMT", quantity=10, limit_price=150.0, queue_for_open=True)
    )
    assert r1["queued"] is True and r2["queued"] is True
    assert r2["compensation"]["intent_max_days"] == 30

    md.set_override("SMH", 435.0)  # gaps DOWN -> sweeter fill
    md.set_override("GRID", 156.0)  # gaps UP +4% -> rests at the $150 cap
    events = eng.process_compensation_queue(force_simulate_open=True)
    assert len(events) == 2
    smh_comp = db.get_compensation_order(r1["compensation"]["id"])
    grid_comp = db.get_compensation_order(r2["compensation"]["id"])
    assert smh_comp.status == "executed" and grid_comp.status == "executed"
    assert "嚴守上限 $150.00" in grid_comp.resolution_note
    smh_pos = db.get_manual_position("SMH")
    assert smh_pos is not None and smh_pos.shares == 5 and smh_pos.avg_cost == 435.0
    grid_ord = next(o for o in db.list_open_orders() if o.symbol == "GRID")
    assert grid_ord.action == "BUY" and grid_ord.limit_price == 150.0  # real order resting at the cap
    assert db.get_manual_position("GRID") is None

    md.set_override("GRID", 149.5)  # falls back -> fills at/below the cap
    eng.sync_broker_orders()
    assert db.get_manual_position("GRID").shares == 10


def test_sell_compensation_gap_down_rests_real_limit_at_tp_floor_and_fills_on_rebound(tmp_path: Path):
    """Wave 2 (A2-comp): a take-profit is never cancelled by a gap-down (no `cancelled_gap_drop`, no software
    `resting_limit`): a REAL limit rests at the TP target (never below the round-trip cost) and fills on the rebound."""
    db, md, eng = make_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH", strategy_type="wide_grid", execution_mode="full_auto", anchor_mode="deep_dip",
            budget_usd=10000.0, tranche_weights=[30, 35, 35], buy_drops_pct=[0, 10, 20],
            tp1_pct=15.0, tp2_pct=25.0, trailing_stop_pct=8.0, skim_ratio_pct=70.0, immediate_first_tranche=True,
        )
    )
    initial_shares = bot.total_shares
    assert initial_shares > 0
    s = db.get_settings()
    s.enforce_rth_in_paper = True
    s.protect_sell_avg_cost = True
    db.save_settings(s)

    from datetime import datetime, timezone
    from backend.engine.market_hours import get_us_market_session

    eng.get_market_session = lambda: get_us_market_session(
        datetime(2026, 12, 3, 4, 0, tzinfo=timezone.utc), open_buffer_minutes=2
    )
    md.set_override("SMH", 116.0)  # off-hours TP1 hit -> queued
    evs = eng.evaluate_bot(db.get_bot(bot.id))
    comp_id = next(e for e in evs if e["event"] == "compensation_queued")["compensation"]["id"]

    md.set_override("SMH", 98.0)  # opens BELOW avg cost
    flushed = eng.process_compensation_queue(force_simulate_open=True)
    assert [e["event"] for e in flushed] == ["compensation_executed"]
    comp = db.get_compensation_order(comp_id)
    assert comp.status == "executed" and "不取消、不降價" in comp.resolution_note
    rest = next(o for o in db.list_open_orders() if o.action == "SELL")
    assert rest.limit_price == 115.0  # the TP target, never a loss
    assert db.get_bot(bot.id).total_shares == initial_shares
    assert db.list_compensation_orders(status="resting_limit") == []

    md.set_override("SMH", 115.50)  # rebound -> the real resting order fills
    eng.evaluate_all_bots()
    assert db.get_bot(bot.id).total_shares < initial_shares
    assert db.get_pools().skimmed_cash_pool_usd > 0


def test_manual_spot_lmt_sell_floor_protection_and_gap_up_bonus(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    md.set_override("TSLA", 400.0)
    md.set_override("GRID", 150.0)
    eng.place_spot_order(
        SpotOrderRequest(symbol="TSLA", action="BUY", order_type="LMT", quantity=10, limit_price=400.0),
        bypass_rth_queue=True,
    )
    eng.place_spot_order(
        SpotOrderRequest(symbol="GRID", action="BUY", order_type="LMT", quantity=10, limit_price=150.0),
        bypass_rth_queue=True,
    )
    q_tsla = eng.place_spot_order(
        SpotOrderRequest(symbol="TSLA", action="SELL", order_type="LMT", quantity=10, limit_price=500.0, queue_for_open=True)
    )
    q_grid = eng.place_spot_order(
        SpotOrderRequest(symbol="GRID", action="SELL", order_type="LMT", quantity=10, limit_price=160.0, queue_for_open=True)
    )
    md.set_override("TSLA", 485.0)
    md.set_override("GRID", 170.0)
    eng.process_compensation_queue(force_simulate_open=True)

    c_tsla = db.get_compensation_order(q_tsla["compensation"]["id"])
    c_grid = db.get_compensation_order(q_grid["compensation"]["id"])
    # Wave 2 (A2-comp): TSLA rests as a REAL limit at $500 (never slashed to $485, never a software monitor)
    assert c_tsla.status == "executed"
    tsla_ord = next(o for o in db.list_open_orders() if o.symbol == "TSLA")
    assert tsla_ord.limit_price == 500.0 and tsla_ord.action == "SELL"
    assert db.get_manual_position("TSLA").shares == 10
    assert c_grid.status == "executed"
    assert db.get_manual_position("GRID") is None  # sold at the sweeter open

    md.set_override("TSLA", 502.0)
    eng.evaluate_all_bots()
    assert db.get_manual_position("TSLA") is None


def test_smart_proximity_staging_and_auto_withdraw_releases_capital(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    md.set_override("SMH", 100.0)

    # Create full-auto deep_dip bot: T1=$100 filled immediately, T2=$90 (-10%), T3=$80 (-20%), TP1=$115 (+15%)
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
            tp2_pct=28.0,
            trailing_stop_pct=8.0,
            skim_ratio_pct=70.0,
            immediate_first_tranche=True,
        )
    )

    # 1) Far away from T2 ($90) at $96 (+6.67%) -> MUST remain software-monitored, $0 buying power tied up!
    md.set_override("SMH", 96.0)
    evs_far = eng.evaluate_bot(db.get_bot(bot.id))
    assert evs_far == []
    snap_far = eng.get_dashboard_snapshot()
    assert snap_far["summary"]["staged_buy_reserved_usd"] == 0.0
    assert snap_far["summary"]["staged_orders_count"] == 0
    assert db.get_bot(bot.id).tranches[1].status == "waiting"

    # 2) Approaches within <= 0.8% of T2 ($90.50 is +0.56% above $90) -> stages LMT buy, reserves buying power!
    md.set_override("SMH", 90.50)
    evs_stage = eng.evaluate_bot(db.get_bot(bot.id))
    assert any(e["event"] == "order_staged" and e["leg"] == "B2" for e in evs_stage)
    assert db.get_bot(bot.id).tranches[1].status == "staged"
    snap_staged = eng.get_dashboard_snapshot()
    assert snap_staged["summary"]["staged_buy_reserved_usd"] > 2500.0
    assert snap_staged["summary"]["staged_orders_count"] == 1

    # 3) Price bounces away > +2.0% ($92.50 is +2.78% above $90) -> auto-withdraws & releases ALL buying power!
    md.set_override("SMH", 92.50)
    evs_withdraw = eng.evaluate_bot(db.get_bot(bot.id))
    assert any(e["event"] == "order_withdrawn" and e["leg"] == "B2" for e in evs_withdraw)
    assert db.get_bot(bot.id).tranches[1].status == "waiting"
    snap_released = eng.get_dashboard_snapshot()
    assert snap_released["summary"]["staged_buy_reserved_usd"] == 0.0
    assert snap_released["summary"]["staged_orders_count"] == 0

    # 4) Drops back into proximity ($90.40 -> stages) and touches $89.90 -> fills cleanly!
    md.set_override("SMH", 90.40)
    eng.evaluate_bot(db.get_bot(bot.id))
    assert db.get_bot(bot.id).tranches[1].status == "staged"
    md.set_override("SMH", 89.90)
    evs_fill = eng.evaluate_bot(db.get_bot(bot.id))
    assert any(e["event"] == "order_filled" for e in evs_fill)
    assert db.get_bot(bot.id).tranches[1].status == "filled"

    # 5) TP1 SELL staging & auto-withdraw when receding
    b_now = db.get_bot(bot.id)
    tp1_target = b_now.tp_tiers[0].target_price
    assert tp1_target is not None
    # Within 0.5% below TP1 -> stages TP1 sell
    md.set_override("SMH", round(tp1_target * 0.995, 2))
    evs_tp_stage = eng.evaluate_bot(db.get_bot(bot.id))
    assert any(e["event"] == "order_staged" and e["leg"] == "TP1" for e in evs_tp_stage)
    assert db.get_bot(bot.id).tp_tiers[0].status == "staged"

    # Drops > 2.0% below TP1 -> withdraws TP1 sell, releasing shares!
    md.set_override("SMH", round(tp1_target * 0.97, 2))
    evs_tp_wd = eng.evaluate_bot(db.get_bot(bot.id))
    assert any(e["event"] == "order_withdrawn" and e["leg"] == "TP1" for e in evs_tp_wd)
    assert db.get_bot(bot.id).tp_tiers[0].status == "waiting"


def test_no_velocity_brake_flash_crash_buys_and_spike_takes_profit(tmp_path: Path):
    """Wave 2 (A5): the velocity brake is gone — a flash crash through a buy point buys at once (never withdrawn),
    a vertical spike through TP1 takes profit at once (never "rides" away), and the API keeps `velocity_guards={}`."""
    db, md, eng = make_engine(tmp_path, velocity_guard_enabled=True)  # the legacy toggle is ignored
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH", strategy_type="wide_grid", execution_mode="full_auto", anchor_mode="deep_dip",
            budget_usd=10000.0, tranche_weights=[25, 31, 44], buy_drops_pct=[0, 10, 20],
            tp1_pct=15.0, tp2_pct=28.0, trailing_stop_pct=8.0, skim_ratio_pct=70.0, immediate_first_tranche=True,
        )
    )
    md.set_override("SMH", 90.50)
    eng.evaluate_bot(db.get_bot(bot.id), now_ts=100.0)
    assert db.get_bot(bot.id).tranches[1].status == "staged"
    md.set_override("SMH", 88.00)  # -2.8% in 30 s
    evs_crash = eng.evaluate_bot(db.get_bot(bot.id), now_ts=130.0)
    assert not any(str(e.get("event", "")).startswith("velocity_brake") for e in evs_crash)
    assert not any(e.get("event") == "order_withdrawn" for e in evs_crash)
    assert db.get_bot(bot.id).tranches[1].status == "filled"
    assert eng.get_dashboard_snapshot()["velocity_guards"] == {}

    db2, md2, eng2 = make_engine(tmp_path / "spike", velocity_guard_enabled=True)
    md2.set_override("SMH", 100.0)
    bot2 = eng2.create_bot(
        CreateBotRequest(
            symbol="SMH", anchor_mode="deep_dip", budget_usd=10000.0, tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20], tp1_pct=15.0, tp2_pct=28.0, trailing_stop_pct=8.0, immediate_first_tranche=True,
        )
    )
    md2.set_override("SMH", 113.00)
    eng2.evaluate_bot(db2.get_bot(bot2.id), now_ts=100.0)
    md2.set_override("SMH", 117.00)  # +3.5% in 30 s through TP1 ($115)
    evs_spike = eng2.evaluate_bot(db2.get_bot(bot2.id), now_ts=130.0)
    assert not any(str(e.get("event", "")).startswith("velocity_brake") for e in evs_spike)
    assert db2.get_bot(bot2.id).tp_tiers[0].status in ("filled", "staged", "submitted") or any(
        e.get("event") == "order_filled" for e in evs_spike
    )
    md2.set_override("SMH", 117.00)
    eng2.evaluate_bot(db2.get_bot(bot2.id), now_ts=140.0)
    assert db2.get_bot(bot2.id).tp_tiers[0].status == "filled"


class MockLiveBroker(SyntheticBrokerAdapter):
    """Simulates SinoPac Shioaji live async order lifecycle: submitted -> partial/filled/cancelled + positions & cash API."""

    def __init__(self, market_data: MarketDataProvider) -> None:
        self.broker_type = "shioaji_live"
        self.market_data = market_data
        self._seq = 0
        self.placed_orders: list[BrokerOrderRequest] = []
        self.order_updates: dict[str, BrokerOrderUpdate] = {}
        self.positions: list[BrokerPosition] = []
        self.balance: BrokerAccountBalance = BrokerAccountBalance(
            currency="USD", available_cash_usd=53962.0, total_cash_usd=53962.0
        )
        self.fail_cancel_ids: set[str] = set()
        self.callback = None

    def connect(self) -> BrokerConnectionStatus:
        return self.get_status()

    def disconnect(self) -> None:
        return None

    def get_status(self) -> BrokerConnectionStatus:
        return BrokerConnectionStatus(
            broker_type="shioaji_live",
            connected=True,
            account_id="H-MOCK-LIVE",
            mode_label="模擬實盤券商 (MockLive)",
            shioaji_installed=True,
            supports_us_subbrokerage=True,
            message="MockLive connected",
        )

    def get_quote(self, symbol: str):
        q = self.market_data.get_quote(symbol)
        if q.is_override and not getattr(self, "expose_override_quote", False):
            return q.model_copy(
                update={"source": "shioaji_us", "is_override": False, "is_stale": False}
            )
        return q

    def get_kbars(self, symbol: str, days: int = 120):
        return self.market_data.get_kbars(symbol, days=days)

    def set_order_callback(self, callback) -> None:
        self.callback = callback

    def place_order(self, req: BrokerOrderRequest) -> BrokerOrderResult:
        self._seq += 1
        oid = f"LIVE-{self._seq:04d}"
        self.placed_orders.append(req)
        self.order_updates[oid] = BrokerOrderUpdate(
            account_identity=self.order_account_identity(),
            broker_order_id=oid,
            symbol=req.symbol,
            action=req.action,
            status="submitted",
            order_qty=req.quantity,
            filled_qty=0,
            avg_fill_price=None,
            message="已送出委託至交易所",
        )
        notional = round(req.limit_price * req.quantity, 2)
        return BrokerOrderResult(
            broker_order_id=oid,
            status="submitted",
            fill_price=None,
            notional_usd=notional,
            fee_usd=round(notional * 0.0008, 2),
            message="MockLive 已接受委託",
        )

    def cancel_order(self, broker_order_id: str) -> tuple[bool, str]:
        if broker_order_id in self.fail_cancel_ids:
            return False, "委託已成交無法撤單"
        upd = self.order_updates.get(broker_order_id)
        if upd:
            upd.status = "cancelled"
            upd.cancel_quantity = upd.order_qty - upd.filled_qty
            upd.message = "已撤單"
        return True, "已撤單"

    def get_order_status(self, broker_order_id: str):
        return self.order_updates.get(broker_order_id)

    def list_positions(self):
        return list(self.positions)

    def get_account_balance(self):
        return self.balance


def make_live_engine(
    tmp_path: Path,
) -> tuple[Database, MarketDataProvider, MockLiveBroker, StrategyEngine]:
    from backend.models import PoolAllocation

    db, md, eng = make_engine(tmp_path, velocity_guard_enabled=False)
    s = db.get_settings()
    s.broker_type = "shioaji_live"
    db.save_settings(s, sync_active_mode=True)
    # Multi-account isolation: shioaji_live has its own independent settings (doesn't inherit Paper's!)
    s_live = db.get_settings()
    s_live.velocity_guard_enabled = False
    db.save_settings(s_live)
    db.save_pools(PoolAllocation())
    live = MockLiveBroker(md)
    live.attach(eng)
    live.set_order_callback(eng._handle_broker_order_callback)
    # Force RTH open so tests execute synchronously regardless of local wall clock
    eng._must_queue_for_rth = lambda _s=None: False  # type: ignore[method-assign]
    return db, md, live, eng


def test_live_broker_deferred_settlement_and_partial_fills(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    cash_before = db.get_pools().broker_cash_usd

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
            tp2_pct=28.0,
            trailing_stop_pct=8.0,
            immediate_first_tranche=True,
        )
    )

    # 1) Immediately after submit: MUST NOT deduct cash or credit shares!
    b0 = db.get_bot(bot.id)
    assert b0.total_shares == 0
    assert b0.tranches[0].status == "submitted"
    assert db.get_pools().broker_cash_usd == cash_before
    open_orders = db.list_open_orders()
    assert len(open_orders) == 1
    oid = open_orders[0].broker_order_id
    planned = open_orders[0].quantity
    assert planned >= 20
    # Reserved buying power should reflect pending submitted BUY order
    assert eng.get_dashboard_snapshot()["summary"]["staged_buy_reserved_usd"] > 0

    # 2) Broker reports partial fill (10 shares @ $99.50)
    live.order_updates[oid].status = "partially_filled"
    live.order_updates[oid].filled_qty = 10
    live.order_updates[oid].avg_fill_price = 99.50
    evs1 = eng.sync_broker_orders()
    assert any(e["event"] == "order_partial_filled" and e["delta_qty"] == 10 for e in evs1)
    b1 = db.get_bot(bot.id)
    assert b1.total_shares == 10
    assert b1.tranches[0].status == "submitted"  # Still waiting for remainder
    assert db.get_order_by_broker_id(oid).status == "partially_filled"
    cash_after_partial = db.get_pools().broker_cash_usd
    assert cash_after_partial < cash_before

    # 3) Duplicate poll with same filled_qty=10 MUST be idempotent (no double count!)
    evs_dup = eng.sync_broker_orders()
    assert evs_dup == []
    assert db.get_bot(bot.id).total_shares == 10
    assert db.get_pools().broker_cash_usd == cash_after_partial

    # 4) Broker reports complete fill (all planned shares @ $99.80)
    live.order_updates[oid].status = "filled"
    live.order_updates[oid].filled_qty = planned
    live.order_updates[oid].avg_fill_price = 99.80
    evs2 = eng.sync_broker_orders()
    assert any(e["event"] == "order_filled" and e["delta_qty"] == planned - 10 for e in evs2)
    b2 = db.get_bot(bot.id)
    assert b2.total_shares == planned
    assert b2.tranches[0].status == "filled"
    assert db.list_open_orders() == []
    assert b2.tp_tiers[0].planned_shares > 0


def test_live_broker_sell_cancel_reverts_leg_without_fake_ledger(tmp_path: Path):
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
            tp2_pct=28.0,
            trailing_stop_pct=8.0,
            immediate_first_tranche=True,
        )
    )
    # Fill T1 first
    t1_oid = db.list_open_orders()[0].broker_order_id
    t1_qty = db.list_open_orders()[0].quantity
    live.order_updates[t1_oid].status = "filled"
    live.order_updates[t1_oid].filled_qty = t1_qty
    live.order_updates[t1_oid].avg_fill_price = 100.0
    eng.sync_broker_orders()
    assert db.get_bot(bot.id).total_shares == t1_qty

    # Surge past TP1 (+18% -> $118) -> live broker submits SELL order, shares NOT deducted yet!
    md.set_override("SMH", 118.0)
    evs = eng.evaluate_all_bots()
    assert any(e["event"] == "order_submitted" for e in evs)
    assert db.get_bot(bot.id).total_shares == t1_qty
    assert db.get_bot(bot.id).tp_tiers[0].status == "submitted"
    assert db.list_ledger() == []

    # Broker cancels order (e.g., manual cancel in app or DAY expiry) -> reverts cleanly!
    sell_oid = db.list_open_orders()[0].broker_order_id
    cancelled = live.order_updates[sell_oid]
    cancelled.status, cancelled.cancel_quantity = "cancelled", cancelled.order_qty - cancelled.filled_qty
    live.order_updates[sell_oid].message = "收盤未成交自動取消"
    evs_c = eng.sync_broker_orders()
    assert any(e["event"] == "order_cancelled" for e in evs_c)
    b_after = db.get_bot(bot.id)
    assert b_after.total_shares == t1_qty
    assert b_after.tp_tiers[0].status == "waiting"
    assert db.list_ledger() == []


def test_live_broker_staged_order_no_duplicate_and_cancel_race_sync(tmp_path: Path):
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
            immediate_first_tranche=True,
        )
    )
    t1_ord = db.list_open_orders()[0]
    live.order_updates[t1_ord.broker_order_id].status = "filled"
    live.order_updates[t1_ord.broker_order_id].filled_qty = t1_ord.quantity
    live.order_updates[t1_ord.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()
    assert len(live.placed_orders) == 1

    # Approach B2 ($90.00) at $90.50 -> live broker places real staged order LIVE-0002
    md.set_override("SMH", 90.50)
    evs_stg = eng.evaluate_all_bots()
    assert any(e["event"] == "order_staged" and e["leg"] == "B2" for e in evs_stg)
    assert len(live.placed_orders) == 2
    b_stg = db.get_bot(bot.id)
    assert b_stg.tranches[1].status == "staged"
    b2_oid = b_stg.tranches[1].staged_order_id
    assert b2_oid == "LIVE-0002"

    # Price touches $89.90 while LIVE-0002 is still open -> MUST NOT place duplicate 3rd order!
    md.set_override("SMH", 89.90)
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == 2

    # Now simulate cancel race: price rebounds to $93.00 (> +2%), triggering withdraw,
    # BUT LIVE-0002 actually filled right before cancel arrived!
    live.fail_cancel_ids.add(b2_oid)
    b2_qty = b_stg.tranches[1].planned_shares
    live.order_updates[b2_oid].status = "filled"
    live.order_updates[b2_oid].filled_qty = b2_qty
    live.order_updates[b2_oid].avg_fill_price = 90.00
    md.set_override("SMH", 93.00)
    evs_race = eng.evaluate_all_bots()
    assert any(e["event"] == "order_filled" for e in evs_race)
    assert db.get_bot(bot.id).tranches[1].status == "filled"
    assert db.get_bot(bot.id).total_shares == t1_ord.quantity + b2_qty


def test_live_broker_position_and_account_cash_reconciliation(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    # Put $23,127 in E.SUN emergency reserve & $1,000 in skimmed profit pool
    pools = db.get_pools()
    pools.emergency_cash_usd = 23127.0
    pools.broker_cash_usd = 50000.0
    pools.skimmed_cash_pool_usd = 1000.0
    db.save_pools(pools)

    # Local has 0 shares; broker reports 10 SMH shares (manual trade in app) AND $65,000 USD cash (user deposited $14k!)
    live.positions = [BrokerPosition(symbol="SMH", quantity=10, avg_price=100.0, last_price=100.0)]
    live.balance = BrokerAccountBalance(
        currency="USD",
        available_cash_usd=65000.0,
        total_cash_usd=65000.0,
    )

    recon = eng.reconcile_positions()
    assert recon["status"] == "mismatch"
    assert len(recon["mismatches"]) == 1
    assert recon["mismatches"][0]["symbol"] == "SMH"
    assert recon["mismatches"][0]["diff_shares"] == 10
    assert recon["cash"]["supported"] is True
    assert recon["cash"]["status"] == "mismatch"
    # Local expected inside broker = broker_cash(50000) + skimmed(1000) = 51000 -> diff = +14000
    assert recon["cash"]["diff_usd"] == 14000.0

    # One-click apply broker cash sync -> updates broker_cash_usd to 64000, preserving emergency & skimmed!
    res = eng.apply_broker_cash_sync()
    assert res["previous_broker_cash_usd"] == 50000.0
    assert res["new_broker_cash_usd"] == 64000.0
    assert res["delta_usd"] == 14000.0
    p_after = db.get_pools()
    assert p_after.emergency_cash_usd == 23127.0  # E.SUN Bank untouched!
    assert p_after.skimmed_cash_pool_usd == 1000.0  # Skimmed pool untouched!
    assert p_after.broker_cash_usd == 64000.0
    assert res["reconciliation"]["cash"]["status"] == "matched"
    assert res["reconciliation"]["cash"]["diff_usd"] == 0.0


def test_live_broker_auto_sync_cash_respects_open_orders_safety(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    s = db.get_settings()
    s.auto_sync_broker_cash = True
    db.save_settings(s)

    pools = db.get_pools()
    pools.broker_cash_usd = 50000.0
    pools.skimmed_cash_pool_usd = 0.0
    db.save_pools(pools)

    # Submit a spot BUY order (remains open "submitted")
    res = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=10, limit_price=100.0)
    )
    assert res["submitted"] is True
    assert len(db.list_open_orders()) == 1

    # Broker reports $50,250 (e.g. $250 dividend landed), BUT because open order is in-flight,
    # auto_sync MUST NOT blindly overwrite broker_cash_usd yet!
    live.balance = BrokerAccountBalance(currency="USD", available_cash_usd=49250.0, total_cash_usd=50250.0)
    recon1 = eng.reconcile_positions()
    assert recon1["cash"]["auto_synced"] is False
    assert recon1["cash"]["status"] == "mismatch"
    assert db.get_pools().broker_cash_usd == 50000.0

    # Cancel open order -> now 0 open orders in flight -> periodic reconciliation safely auto-aligns!
    oid = db.list_open_orders()[0].broker_order_id
    cancelled = live.order_updates[oid]
    cancelled.status, cancelled.cancel_quantity = "cancelled", cancelled.order_qty - cancelled.filled_qty
    eng.sync_broker_orders()
    assert db.list_open_orders() == []

    recon2 = eng.reconcile_positions()
    assert recon2["cash"]["auto_synced"] is True
    assert recon2["cash"]["status"] == "synced"
    assert db.get_pools().broker_cash_usd == 50250.0
    assert recon2["status"] == "matched"


def test_p0_twd_currency_balance_refused_in_reconcile_and_apply(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    pools = db.get_pools()
    pools.broker_cash_usd = 50000.0
    db.save_pools(pools)

    # Simulate Shioaji returning NT$1,500,000 TWD stock account balance!
    live.balance = BrokerAccountBalance(
        currency="TWD", available_cash_usd=1500000.0, total_cash_usd=1500000.0
    )
    recon = eng.reconcile_positions()
    assert recon["cash"]["supported"] is False
    assert db.get_pools().broker_cash_usd == 50000.0

    # Manual apply MUST raise ValueError and refuse to write TWD into USD pool
    with pytest.raises(ValueError, match="非 USD"):
        eng.apply_broker_cash_sync()
    assert db.get_pools().broker_cash_usd == 50000.0


def test_p0_live_mode_blocks_snapshot_and_stale_quotes(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    # Without override & live_yahoo=False, MarketDataProvider returns source="snapshot", is_stale=True
    q_snap = md.get_quote("SMH")
    assert q_snap.source == "snapshot"
    assert q_snap.is_stale is True

    # Create bot while temporarily giving a valid live quote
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
    # Remove override -> quote falls back to stale static snapshot ($449.22 / source='snapshot')
    md.clear_override("SMH")
    evs = eng.evaluate_all_bots()
    assert evs == []
    assert len(live.placed_orders) == 0


def test_p0_partial_fill_exact_marginal_avg_price_and_tp2_no_zombie_shares(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    pools = db.get_pools()
    pools.broker_cash_usd = 50000.0
    db.save_pools(pools)

    # Buy 100 shares in T1 (budget ~ $10,050 @ $100)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10050.0,
            tranche_weights=[100, 0, 0],
            buy_drops_pct=[0, 10, 20],
            tp1_pct=15.0,
            tp2_pct=25.0,
            trailing_stop_pct=8.0,
            immediate_first_tranche=True,
        )
    )
    ord1 = db.list_open_orders()[0]
    assert ord1.quantity == 100

    # Partial fill #1: 40 shares @ $100.00
    live.order_updates[ord1.broker_order_id].status = "partially_filled"
    live.order_updates[ord1.broker_order_id].filled_qty = 40
    live.order_updates[ord1.broker_order_id].avg_fill_price = 100.00
    eng.sync_broker_orders()
    assert db.get_bot(bot.id).avg_cost == 100.00

    # Partial fill #2: remaining 60 shares @ $99.00 -> broker reports cumulative avg $99.40
    live.order_updates[ord1.broker_order_id].status = "filled"
    live.order_updates[ord1.broker_order_id].filled_qty = 100
    live.order_updates[ord1.broker_order_id].avg_fill_price = 99.40
    eng.sync_broker_orders()
    b_filled = db.get_bot(bot.id)
    assert b_filled.total_shares == 100
    assert b_filled.avg_cost == 99.40  # Exact! NOT distorted to $99.64!

    # TP1 fills 33 shares @ $120
    md.set_override("SMH", 120.0)
    eng.evaluate_all_bots()
    tp1_ord = db.list_open_orders()[0]
    live.order_updates[tp1_ord.broker_order_id].status = "filled"
    live.order_updates[tp1_ord.broker_order_id].filled_qty = tp1_ord.quantity
    live.order_updates[tp1_ord.broker_order_id].avg_fill_price = 120.0
    eng.sync_broker_orders()
    assert db.get_bot(bot.id).total_shares == 67

    # TP2 submits 33 shares @ $130, partially fills 25, then remainder 8 cancelled!
    md.set_override("SMH", 130.0)
    eng.evaluate_all_bots()
    tp2_ord = db.list_open_orders()[0]
    assert tp2_ord.quantity == 33
    live.order_updates[tp2_ord.broker_order_id].status = "partially_filled"
    live.order_updates[tp2_ord.broker_order_id].filled_qty = 25
    live.order_updates[tp2_ord.broker_order_id].avg_fill_price = 130.0
    eng.sync_broker_orders()
    assert db.get_bot(bot.id).total_shares == 42

    # Remainder cancelled -> remaining unfilled TP2 + TP3 MUST equal 42 (ZERO zombie shares!)
    cancelled = live.order_updates[tp2_ord.broker_order_id]
    cancelled.status, cancelled.cancel_quantity = "cancelled", cancelled.order_qty - cancelled.filled_qty
    eng.sync_broker_orders()
    b_after = db.get_bot(bot.id)
    assert b_after.total_shares == 42
    rem_unfilled = sum(
        max(t.planned_shares - t.filled_shares, 0)
        for t in b_after.tp_tiers
        if t.status != "filled"
    )
    assert rem_unfilled == 42


def test_p0_cancel_staged_order_preserves_partial_fill(tmp_path: Path):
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
            immediate_first_tranche=True,
        )
    )
    t1_ord = db.list_open_orders()[0]
    live.order_updates[t1_ord.broker_order_id].status = "filled"
    live.order_updates[t1_ord.broker_order_id].filled_qty = t1_ord.quantity
    live.order_updates[t1_ord.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()

    # Approach B2 ($90.00) -> stages LIVE-0002
    md.set_override("SMH", 90.50)
    eng.evaluate_all_bots()
    b2_oid = db.get_bot(bot.id).tranches[1].staged_order_id
    assert b2_oid == "LIVE-0002"

    # B2 partially fills 12 shares right before price rallies to $93 (> +2% withdraw!)
    live.order_updates[b2_oid].status = "partially_filled"
    live.order_updates[b2_oid].filled_qty = 12
    live.order_updates[b2_oid].avg_fill_price = 90.00
    md.set_override("SMH", 93.00)
    eng.evaluate_all_bots()

    # The 12 partially filled shares MUST be preserved, NOT erased!
    b_final = db.get_bot(bot.id)
    assert b_final.total_shares == t1_ord.quantity + 12
    assert b_final.tranches[1].filled_shares == 12
    assert b_final.tranches[1].status == "waiting"


def test_p1_trailing_armed_disarms_on_new_dip_buy_no_instant_liquidation(tmp_path: Path):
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
    # TP1 & TP2 fill -> trailing armed @ $150 (stop line $135)
    md.set_override("GRID", 122.0)
    eng.evaluate_all_bots()
    md.set_override("GRID", 150.0)
    eng.evaluate_all_bots()
    b_armed = db.get_bot(bot.id)
    assert b_armed.trailing_armed is True
    assert b_armed.trailing_high_price == 150.0

    # User buys dip manually at $95 (above B2 $90 trigger, far below old $135 trailing stop line)
    # -> MUST disarm trailing stop so it doesn't instantly liquidate at $95!
    md.set_override("GRID", 95.0)
    eng.place_manual_bot_order(bot.id, "BUY", quantity=10)
    b_after_buy = db.get_bot(bot.id)
    assert b_after_buy.trailing_armed is False
    assert b_after_buy.status == "holding"
    shares_held = b_after_buy.total_shares

    # Next evaluation tick at $95 MUST NOT sell the freshly bought shares!
    evs = eng.evaluate_all_bots()
    assert not any(e.get("event") in ("order_filled", "order_submitted") and e.get("action") == "SELL" for e in evs)
    assert db.get_bot(bot.id).total_shares == shares_held


def test_p1_delete_bot_cancels_live_orders_and_free_shares_guard(tmp_path: Path):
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
            immediate_first_tranche=True,
        )
    )
    oid = db.list_open_orders()[0].broker_order_id
    assert live.order_updates[oid].status == "submitted"

    # Deleting bot MUST cancel open broker order first!
    assert eng.delete_bot(bot.id) is True
    assert live.order_updates[oid].status == "cancelled"
    assert db.list_open_orders() == []

    # Spot SELL free-share guard: hold 10 shares, submit 7-share sell -> trying to sell 5 more MUST fail!
    from backend.models import ManualPosition

    db.save_manual_position(
        ManualPosition(symbol="NVDA", shares=10, avg_cost=100.0, total_cost_basis=1000.0)
    )
    md.set_override("NVDA", 110.0)
    res1 = eng.place_spot_order(
        SpotOrderRequest(symbol="NVDA", action="SELL", order_type="LMT", quantity=7, limit_price=110.0)
    )
    assert res1["submitted"] is True
    with pytest.raises(ValueError, match="手動可賣股數不足"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="NVDA", action="SELL", order_type="LMT", quantity=5, limit_price=110.0)
        )


def test_p1_nyse_holidays_early_close(tmp_path: Path):
    from datetime import datetime
    from zoneinfo import ZoneInfo
    from backend.engine.market_hours import get_us_market_session

    et = ZoneInfo("America/New_York")
    # Christmas 2026-12-25 10:00 ET -> holiday, NOT rth!
    xmas = get_us_market_session(now_utc=datetime(2026, 12, 25, 10, 0, tzinfo=et))
    assert xmas.session == "holiday"
    assert xmas.can_execute_rth_now is False

    # Thanksgiving 2026-11-26 11:00 ET -> holiday!
    tg = get_us_market_session(now_utc=datetime(2026, 11, 26, 11, 0, tzinfo=et))
    assert tg.session == "holiday"
    assert tg.can_execute_rth_now is False

    # Black Friday 2026-11-27 13:05 ET -> early close (13:00 ET), so after_hours!
    bf_after = get_us_market_session(now_utc=datetime(2026, 11, 27, 13, 5, tzinfo=et))
    assert bf_after.session == "after_hours"
    assert bf_after.can_execute_rth_now is False



def test_p0_security_pin_hash_rate_limit_masking_and_live_simulate_blocked(tmp_path: Path):
    from fastapi.testclient import TestClient
    import backend.main as main_mod

    # Point module globals temporarily at isolated tmp DB/engine
    orig_db, orig_md, orig_eng = main_mod.db, main_mod.market_data, main_mod.engine
    main_mod._pin_failures.clear()
    main_mod._ws_tickets.clear()
    try:
        db, md, live, eng = make_live_engine(tmp_path)
        s = db.get_settings()
        s.broker_type = "shioaji_live"
        s.shioaji_api_key = "REAL-API-KEY"
        s.shioaji_person_id = "A123456789"
        s.shioaji_ca_path = "/secret/Sinopac.pfx"
        s.access_pin_hash = main_mod._hash_pin("2468")
        s.access_pin = ""
        db.save_settings(s)

        main_mod.db = db
        main_mod.market_data = md
        main_mod.engine = eng
        client = TestClient(main_mod.app)

        # 1) Wrong PIN -> 401; after 8 failures -> 429 rate limited!
        for _ in range(8):
            r = client.post("/api/auth/verify", json={"pin": "0000"})
            assert r.status_code == 401
        r_blocked = client.post("/api/auth/verify", json={"pin": "2468"})
        assert r_blocked.status_code == 429

        # Clear rate limit & verify valid PIN works
        main_mod._pin_failures.clear()
        assert client.post("/api/auth/verify", json={"pin": "2468"}).status_code == 200
        hdrs = {"X-Access-Pin": "2468"}

        # 2) Dashboard masks api_key, person_id, ca_path!
        dash = client.get("/api/dashboard", headers=hdrs).json()
        assert dash["settings"]["shioaji_api_key"] == "••••••••"
        assert dash["settings"]["shioaji_person_id"] == "••••••••"
        assert dash["settings"]["shioaji_ca_path"] == "••••••••"
        assert "access_pin_hash" not in dash["settings"]

        # 3) Live mode MUST block /api/market/simulate with 403!
        r_sim = client.post("/api/market/simulate", json={"symbol": "SMH", "price": 50.0}, headers=hdrs)
        assert r_sim.status_code == 403

        # 4) WS ticket is single-use
        tk = client.post("/api/auth/ws-ticket", headers=hdrs).json()["ticket"]
        assert main_mod._consume_ws_ticket(tk) is True
        assert main_mod._consume_ws_ticket(tk) is False

        # 5) Invalid symbol rejected cleanly
        r_bad = client.get("/api/market/kbars/BAD$SYM!", headers=hdrs)
        assert r_bad.status_code == 400
    finally:
        main_mod.db, main_mod.market_data, main_mod.engine = orig_db, orig_md, orig_eng
        main_mod._pin_failures.clear()
        main_mod._ws_tickets.clear()
