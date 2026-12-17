"""Comprehensive tests for the Anti-Default Buying Power Hard Gate (防違約買進硬閘門)."""

from __future__ import annotations

from pathlib import Path
from types import SimpleNamespace
from typing import Any, Optional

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
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.database import Database, utc_now_iso
from backend.engine.strategy_engine import StrategyEngine, _InsufficientFundsBlockedOrder
from backend.models import (
    AppSettings,
    CreateBotRequest,
    CreateCustomETFRequest,
    CustomETFConstituentInput,
    PoolAllocation,
    QueuedCompensationOrder,
    Quote,
    SpotOrderRequest,
    TradeCustomETFRequest,
)
from backend.notifier import format_event_telegram_html


class StrictLiveBroker(SyntheticBrokerAdapter):
    """Live broker mock supporting strict USD balance checks, T+1 pending settlement, and outage simulation."""

    broker_type = "shioaji_live"

    def __init__(
        self,
        quotes: dict[str, float],
        *,
        balance: Optional[BrokerAccountBalance] = None,
        supports_balance: bool = True,
    ) -> None:
        self._quotes = dict(quotes)
        self.balance = balance
        self._supports_balance = supports_balance
        self.balance_raises = False
        self.balance_query_count = 0
        self.healthy = True
        self._seq = 0
        self.placed_orders: list[BrokerOrderRequest] = []
        self.order_updates: dict[str, BrokerOrderUpdate] = {}
        self.positions: list[BrokerPosition] = []

    def supports_live_balance_check(self) -> bool:
        return self._supports_balance

    def connect(self) -> BrokerConnectionStatus:
        return self.get_status()

    def disconnect(self) -> None:
        self.healthy = False

    def get_status(self) -> BrokerConnectionStatus:
        return BrokerConnectionStatus(
            broker_type="shioaji_live",
            connected=self.healthy,
            account_id="H-STRICT-LIVE",
            mode_label="永豐實盤防違約測試",
            shioaji_installed=True,
            supports_us_subbrokerage=True,
            degraded=not self.healthy,
            message="OK" if self.healthy else "DISCONNECTED",
        )

    def is_healthy(self) -> bool:
        return self.healthy

    def get_quote(self, symbol: str) -> Quote:
        sym = symbol.upper().strip()
        px = float(self._quotes.get(sym, 100.0))
        return Quote(
            symbol=sym,
            price=px,
            prev_close=px,
            change_pct=0.0,
            high_52w=round(px * 1.25, 2),
            low_52w=round(px * 0.75, 2),
            drawdown_pct=20.0,
            timestamp=utc_now_iso(),
            source="shioaji_us",
            is_override=False,
            is_stale=False,
        )

    def get_kbars(self, symbol: str, days: int = 120):
        return []

    def place_order(self, req: BrokerOrderRequest) -> BrokerOrderResult:
        self._seq += 1
        oid = f"SLIVE-{self._seq:04d}"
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
            message="已送出委託",
        )
        notional = round(float(req.limit_price or 100.0) * req.quantity, 2)
        return BrokerOrderResult(
            broker_order_id=oid,
            status="submitted",
            fill_price=None,
            notional_usd=notional,
            fee_usd=round(notional * 0.0008, 2),
            message="Mock submitted",
        )

    def cancel_order(self, broker_order_id: str) -> tuple[bool, str]:
        upd = self.order_updates.get(broker_order_id)
        if upd:
            upd.status = "cancelled"
            upd.cancel_quantity = upd.order_qty - upd.filled_qty
        return True, "已撤單"

    def get_order_status(self, broker_order_id: str) -> Optional[BrokerOrderUpdate]:
        return self.order_updates.get(broker_order_id)

    def list_positions(self) -> list[BrokerPosition]:
        return list(self.positions)

    def get_account_balance(self) -> Optional[BrokerAccountBalance]:
        self.balance_query_count += 1
        if self.balance_raises:
            raise RuntimeError("SinoPac account_balance timeout")
        return self.balance


def _make_strict_live_engine(
    tmp_path: Path,
    quotes: dict[str, float],
    *,
    local_cash: float = 10_000.0,
    broker_avail: Optional[float] = 10_000.0,
    broker_total: Optional[float] = 10_000.0,
    pending_settlement: float = 0.0,
    skimmed_cash: float = 0.0,
    strict_live: bool = True,
    block_mismatch: bool = True,
    buffer_pct: float = 0.0,
) -> tuple[Database, StrictLiveBroker, StrategyEngine]:
    db = Database(tmp_path / "strict_live.db")
    s0 = db.get_settings()
    s0.broker_type = "shioaji_live"
    db.save_settings(s0, sync_active_mode=True)

    s = db.get_settings()
    s.velocity_guard_enabled = False
    s.strict_live_balance_check = strict_live
    s.block_buy_on_cash_mismatch = block_mismatch
    s.buy_cash_buffer_pct = buffer_pct
    db.save_settings(s)

    db.save_pools(
        PoolAllocation(
            broker_cash_usd=local_cash,
            skimmed_cash_pool_usd=skimmed_cash,
            emergency_cash_usd=0.0,
            sgov_parked_usd=0.0,
        )
    )
    bal = (
        BrokerAccountBalance(
            currency="USD",
            available_cash_usd=broker_avail,
            total_cash_usd=broker_total,
            pending_settlement_usd=pending_settlement,
        )
        if broker_avail is not None
        else None
    )
    broker = StrictLiveBroker(quotes, balance=bal, supports_balance=True)
    md = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    eng = StrategyEngine(db, md)
    broker.attach(eng)
    eng._must_queue_for_rth = lambda _s=None: False  # type: ignore[method-assign]
    return db, broker, eng


def test_shioaji_broker_supports_live_balance_check_flag():
    live_cfg = AppSettings(broker_type="shioaji_live", shioaji_simulation=False)
    sim_cfg = AppSettings(broker_type="shioaji_sim", shioaji_simulation=True)
    md = MarketDataProvider()
    assert ShioajiUSBroker(live_cfg, md).supports_live_balance_check() is True
    assert ShioajiUSBroker(sim_cfg, md).supports_live_balance_check() is False


def test_external_withdrawal_blocks_all_buy_paths_never_blocks_sell_and_auto_recovers(tmp_path: Path):
    """Local ledger has $10,000, but user withdrew $8,000 externally -> broker only has $2,000!
    Every BUY path must block without pausing bots; SELL must remain unblocked; deposit must auto-recover!
    """
    db, broker, eng = _make_strict_live_engine(
        tmp_path,
        {"SMH": 100.0, "NVDA": 100.0, "AVGO": 100.0},
        local_cash=10_000.0,
        broker_avail=2_000.0,
        broker_total=2_000.0,
        block_mismatch=False,  # Test pure conservative available cash bound ($2,000 < $5,000)
    )
    # Isolate the broker balance bound from the separate waiting-grid reserve.
    db.save_settings(db.get_settings().model_copy(update={"protect_active_bot_reserve": False}))
    notifications: list[dict[str, Any]] = []
    eng.on_notify_events = lambda evs: notifications.extend(evs)

    # 1) Automated bot BUY ($5,000) blocked without rejecting/pausing bot
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=5_000.0,
            tranche_weights=[100],
            buy_drops_pct=[0],
            immediate_first_tranche=True,
        )
    )
    assert len(broker.placed_orders) == 0
    b_cur = db.get_bot(bot.id)
    assert b_cur is not None
    assert b_cur.consecutive_rejects == 0
    assert b_cur.is_paused is False
    assert b_cur.tranches[0].status == "waiting"

    # D11-P1-1: Single-order InsufficientCash MUST NOT set global cash_block_active or zero free cash;
    # instead it exposes non-blocking per-order notice while keeping verified $2,000 spendable!
    snap = eng.get_dashboard_snapshot()
    assert snap["anti_default_guard"]["cash_block_active"] is False
    assert snap["anti_default_guard"]["effective_free_cash_usd"] == 2_000.0
    assert len(snap["anti_default_guard"]["cash_insufficient_orders"]) == 1
    assert any(ev.get("event") == "buy_blocked_insufficient_cash" for ev in notifications)

    # 2) Spot BUY preview & placement blocked for $5,000 (50 shares @ $100)
    prev = eng.preview_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=50, limit_price=100.0)
    )
    assert prev["sufficient_funds"] is False
    assert prev["effective_free_cash_usd"] == 2_000.0
    assert prev["max_buyable_shares"] == 19  # $2,000 / ($100 * 1.0008) = 19
    with pytest.raises(ValueError, match="防違約"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=50, limit_price=100.0)
        )
    assert len(broker.placed_orders) == 0

    # 3) Manual bot BUY ($5,000) blocked
    with pytest.raises(ValueError, match="防違約"):
        eng.place_manual_bot_order(bot.id, "BUY", quantity=50)
    assert len(broker.placed_orders) == 0

    # 4) Custom ETF BUY ($5,000) blocked
    etf = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="CHIPS",
            name="晶片雙黨",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        )
    )
    with pytest.raises(ValueError, match="防違約"):
        eng.trade_custom_etf(etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=5_000.0))
    assert len(broker.placed_orders) == 0

    # 5) SELL is NEVER blocked even if broker cash is $0 AND balance API returns None!
    from backend.models import ManualPosition

    db.save_manual_position(
        ManualPosition(symbol="SMH", shares=10, avg_cost=90.0, total_cost_basis=900.0, updated_at=utc_now_iso())
    )
    broker.balance = None
    sell_res = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="SELL", order_type="LMT", quantity=5, limit_price=100.0)
    )
    assert sell_res["submitted"] is True
    assert len(broker.placed_orders) == 1
    assert broker.placed_orders[0].action == "SELL"

    # 6) Self-recovery: broker deposit restores $10,000 -> bot BUY auto-executes and emits recovery event!
    broker.balance = BrokerAccountBalance(currency="USD", available_cash_usd=10_000.0, total_cash_usd=10_000.0)
    evs = eng.evaluate_bot(b_cur)
    assert any(e.get("event") == "order_submitted" for e in evs)
    assert len(broker.placed_orders) == 2
    assert broker.placed_orders[1].action == "BUY"
    assert any(ev.get("event") == "buy_cash_recovered" for ev in notifications)
    assert eng.get_dashboard_snapshot()["anti_default_guard"]["cash_block_active"] is False


def test_unsettled_t1_sell_proceeds_and_negative_t1_buy_payables(tmp_path: Path):
    """Positive T+1 sell proceeds (+$8k) MUST NOT be spendable (no good-faith/default violation),
    yet MUST NOT trigger false cash_mismatch; negative T+1 buy payables (-$3k) MUST reduce buying power!
    """
    # Case A: $2,000 settled + $8,000 unsettled T+1 sell proceeds; local T+0 ledger = $10,000
    db, broker, eng = _make_strict_live_engine(
        tmp_path / "t1_pos",
        {"SMH": 100.0},
        local_cash=10_000.0,
        broker_avail=2_000.0,
        broker_total=2_000.0,
        pending_settlement=8_000.0,
        block_mismatch=True,
    )
    # Buying $3,000 (30 shares) MUST be blocked (cannot spend unsettled $8,000)
    with pytest.raises(ValueError, match="不足"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=30, limit_price=100.0)
        )
    # Buying $1,500 (15 shares) MUST succeed (within settled $2,000 AND zero false cash_mismatch!)
    ok_res = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=15, limit_price=100.0)
    )
    assert ok_res["submitted"] is True

    # Case B: Bank shows $10,000 total & available, but -$3,000 T+1 buy payable settles tomorrow (local = $7,000)
    db2, broker2, eng2 = _make_strict_live_engine(
        tmp_path / "t1_neg",
        {"SMH": 100.0},
        local_cash=7_000.0,
        broker_avail=10_000.0,
        broker_total=10_000.0,
        pending_settlement=-3_000.0,
        block_mismatch=True,
    )
    # Local also adjusted to $9,000 (say stale local) to prove total_cash_usd + min(pending, 0) = $7,000 caps BUY!
    pools2 = db2.get_pools()
    pools2.broker_cash_usd = 9_000.0
    db2.save_pools(pools2)
    s2 = db2.get_settings()
    s2.block_buy_on_cash_mismatch = False
    db2.save_settings(s2)

    with pytest.raises(ValueError, match="不足"):
        eng2.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=80, limit_price=100.0)
        )
    # $6,500 (<= $7,000 settled after payable) succeeds!
    ok2 = eng2.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=65, limit_price=100.0)
    )
    assert ok2["submitted"] is True


def test_strict_live_fail_closed_on_unavailable_or_non_usd_and_comp_requeues(tmp_path: Path):
    """When live balance API fails or returns TWD, BUY fails CLOSED; queued BUY compensation requeues
    for safe self-recovery and executes automatically once USD balance API returns!
    """
    db, broker, eng = _make_strict_live_engine(
        tmp_path,
        {"SMH": 100.0},
        local_cash=10_000.0,
        broker_avail=None,
        strict_live=True,
    )
    # Non-USD ("TWD") balance MUST be rejected as unavailable!
    broker.balance = BrokerAccountBalance(currency="TWD", available_cash_usd=300_000.0, total_cash_usd=300_000.0)
    with pytest.raises(ValueError, match="無法即時向券商 API 驗證美元可用餘額"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=10, limit_price=100.0)
        )
    assert len(broker.placed_orders) == 0

    # Exception during get_account_balance() ALSO fails closed!
    broker.balance_raises = True
    # Queue BOTH a bot compensation BUY and a spot compensation BUY
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=3_000.0,
            tranche_weights=[100],
            buy_drops_pct=[0],
            immediate_first_tranche=False,
        )
    )
    comp_bot = QueuedCompensationOrder(
        id="comp-bot-bal-unavail",
        source="bot",
        bot_id=bot.id,
        bot_name=bot.name,
        symbol="SMH",
        action="BUY",
        order_type="LMT",
        leg_type="tranche",
        leg_index=1,
        cycle_count=1,
        quantity=10,
        budget_cap_usd=2_000.0,
        original_trigger_price=100.0,
        max_chase_pct=5.0,
        slippage_limit_pct=0.3,
        tif="DAY",
        execution_mode="full_auto",
        reason="test",
        queued_session="after_hours",
        scheduled_open_tw="22:32",
        created_at=utc_now_iso(),
    )
    comp_spot = QueuedCompensationOrder(
        id="comp-spot-bal-unavail",
        source="spot",
        bot_id=None,
        bot_name="手動現股交易",
        symbol="SMH",
        action="BUY",
        order_type="LMT",
        leg_type="spot",
        leg_index=0,
        quantity=10,
        budget_cap_usd=2_000.0,
        original_trigger_price=100.0,
        max_chase_pct=5.0,
        slippage_limit_pct=0.3,
        tif="DAY",
        execution_mode="full_auto",
        reason="test spot",
        queued_session="after_hours",
        scheduled_open_tw="22:32",
        created_at=utc_now_iso(),
    )
    db.save_compensation_order(comp_bot)
    db.save_compensation_order(comp_spot)

    eng.process_compensation_queue(force_simulate_open=True)
    # Safe self-recovery: BOTH restored to "queued", NOT permanently failed!
    assert db.get_compensation_order(comp_bot.id).status == "queued"
    assert db.get_compensation_order(comp_spot.id).status == "queued"
    assert len(broker.placed_orders) == 0

    # Broker USD balance API recovers on next monitor tick (>10s negative-cache window) -> executes BOTH!
    broker.balance_raises = False
    broker.balance = BrokerAccountBalance(currency="USD", available_cash_usd=10_000.0, total_cash_usd=10_000.0)
    eng._live_balance_fail_until_mono = 0.0
    eng.process_compensation_queue(force_simulate_open=True)
    assert db.get_compensation_order(comp_bot.id).status == "executed"
    assert db.get_compensation_order(comp_spot.id).status == "executed"
    assert len(broker.placed_orders) == 2


def test_cash_deficit_mismatch_lock_and_immediate_self_recovery(tmp_path: Path):
    """When broker real cash ($15k) < local ledger ($20k), block_buy_on_cash_mismatch=True blocks even $1k BUY;
    once broker is topped up (even inside 15s cache TTL!), self-recovery refreshes and immediately unlocks BUY!
    """
    db, broker, eng = _make_strict_live_engine(
        tmp_path,
        {"SMH": 100.0},
        local_cash=20_000.0,
        broker_avail=15_000.0,
        broker_total=15_000.0,
        block_mismatch=True,
    )
    # Even a small $1,000 BUY is blocked because broker is $5,000 below local ledger!
    with pytest.raises(ValueError, match="低於本機帳本"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=10, limit_price=100.0)
        )
    assert len(broker.placed_orders) == 0

    # User deposits $5,000 to SinoPac -> even within 15s cache window, self-recovery refreshes & succeeds!
    broker.balance = BrokerAccountBalance(currency="USD", available_cash_usd=20_000.0, total_cash_usd=20_000.0)
    res = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=10, limit_price=100.0)
    )
    assert res["submitted"] is True
    assert len(broker.placed_orders) == 1


def test_buy_cash_buffer_pct_enforced_across_spot_bot_and_etf(tmp_path: Path):
    """With $1,000 cash and 5% buy_cash_buffer_pct, a $980 order (effective req ~$1,030) is blocked,
    while a $900 order (effective req ~$946) succeeds!
    """
    db, broker, eng = _make_strict_live_engine(
        tmp_path,
        {"SMH": 100.0, "NVDA": 100.0, "AVGO": 100.0},
        local_cash=1_000.0,
        broker_avail=1_000.0,
        broker_total=1_000.0,
        buffer_pct=5.0,
    )
    # 10 shares @ $98 = $980 gross -> with 5% buffer requires > $1,029 -> BLOCKED!
    prev_hi = eng.preview_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=10, limit_price=98.0)
    )
    assert prev_hi["sufficient_funds"] is False
    assert "5% 安全緩衝" in prev_hi["anti_default_block_reason"]
    with pytest.raises(ValueError, match="安全緩衝"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=10, limit_price=98.0)
        )

    # 9 shares @ $100 = $900.72 net -> with 5% buffer = $945.76 <= $1,000 -> ALLOWED!
    prev_ok = eng.preview_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=9, limit_price=100.0)
    )
    assert prev_ok["sufficient_funds"] is True
    res = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=9, limit_price=100.0)
    )
    assert res["submitted"] is True


def test_bottom_level_submit_order_hard_gate_cannot_be_bypassed_and_rolls_back(tmp_path: Path):
    """Direct call to `_execute_buy` / `_submit_order` bypassing upper checks MUST be intercepted at the
    bottom choke point, roll back `pending_submit` order + tranche cleanly, and NEVER touch broker or reject count!
    """
    db, broker, eng = _make_strict_live_engine(
        tmp_path,
        {"SMH": 100.0},
        local_cash=10_000.0,
        broker_avail=500.0,
        broker_total=500.0,
        block_mismatch=False,
    )
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=3_000.0,
            tranche_weights=[100],
            buy_drops_pct=[0],
            immediate_first_tranche=False,
        )
    )
    tr = bot.tranches[0]

    # Call _execute_buy directly (bypassing _handle_buy_trigger's check!)
    res = eng._execute_buy(bot, tr, 20, 100.0, "direct bypass test")
    assert res["event"] == "buy_blocked_insufficient_cash"
    assert res["block_code"] == "insufficient_cash"
    assert len(broker.placed_orders) == 0
    assert db.list_open_orders() == []  # pending_submit rolled back cleanly!
    b_after = db.get_bot(bot.id)
    assert b_after is not None
    assert b_after.tranches[0].status == "waiting"
    assert b_after.consecutive_rejects == 0
    assert b_after.is_paused is False

    # Direct _submit_order BUY raises _InsufficientFundsBlockedOrder; direct SELL succeeds!
    with pytest.raises(_InsufficientFundsBlockedOrder):
        eng._submit_order(BrokerOrderRequest(symbol="SMH", action="BUY", quantity=20, limit_price=100.0))
    assert len(broker.placed_orders) == 0

    sell_res = eng._submit_order(
        BrokerOrderRequest(symbol="SMH", action="SELL", quantity=20, limit_price=100.0)
    )
    assert sell_res.status == "submitted"
    assert len(broker.placed_orders) == 1


def test_no_double_subtraction_and_multileg_post_snapshot_tightening(tmp_path: Path):
    """1) Existing broker-earmarked open BUY MUST NOT be double-subtracted from broker.available_cash_usd.
    2) Multi-leg basket on a broker returning total_cash_usd=None MUST tighten via _post_bal_snap_buy_order_ids!
    """
    # Part 1: $5,000 total cash; $2,000 already submitted & earmarked by broker (broker avail = $3,000)
    db, broker, eng = _make_strict_live_engine(
        tmp_path / "nodbl",
        {"SMH": 100.0, "NVDA": 100.0},
        local_cash=5_000.0,
        broker_avail=5_000.0,
        broker_total=5_000.0,
    )
    r1 = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=20, limit_price=100.0)
    )
    assert r1["submitted"] is True
    # Now broker reflects the $2,001.60 earmark -> available=$2,998.40, total=$5,000.00
    broker.balance = BrokerAccountBalance(
        currency="USD", available_cash_usd=2_998.40, total_cash_usd=5_000.0
    )
    eng._invalidate_live_balance_cache()
    # A 25-share ($2,502) BUY MUST SUCCEED (no double-subtraction of r1!)
    r2 = eng.place_spot_order(
        SpotOrderRequest(symbol="NVDA", action="BUY", order_type="LMT", quantity=25, limit_price=100.0)
    )
    assert r2["submitted"] is True
    # A 6-share ($600.48) BUY MUST FAIL (only ~$496.40 left!)
    with pytest.raises(ValueError, match="不足"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="NVDA", action="BUY", order_type="LMT", quantity=6, limit_price=100.0)
        )

    # Part 2: Broker returns total_cash_usd=None (avail-only) and DOES NOT decrement avail immediately!
    db2, broker2, eng2 = _make_strict_live_engine(
        tmp_path / "avail_only",
        {"NVDA": 100.0, "AVGO": 100.0},
        local_cash=10_000.0,
        broker_avail=1_500.0,
        broker_total=None,
        block_mismatch=False,
    )
    # First 10-share ($1,000.80) BUY succeeds and adds order_id to _post_bal_snap_buy_order_ids
    ok_a = eng2.place_spot_order(
        SpotOrderRequest(symbol="NVDA", action="BUY", order_type="LMT", quantity=10, limit_price=100.0)
    )
    assert ok_a["submitted"] is True
    # Even though broker2.balance.available_cash_usd is STILL stale at $1,500 (never decremented),
    # calling _submit_order directly for a 2nd 10-share BUY within cache window MUST be blocked!
    with pytest.raises(_InsufficientFundsBlockedOrder):
        eng2._submit_order(
            BrokerOrderRequest(symbol="AVGO", action="BUY", quantity=10, limit_price=100.0)
        )


def test_telegram_anti_default_formatters_escape_html():
    msg_block = format_event_telegram_html(
        {
            "event": "buy_blocked_insufficient_cash",
            "symbol": "SMH",
            "reason": "防違約 <test> & 攔截 $1,000.00",
        }
    )
    assert msg_block is not None
    assert "防違約買進攔截" in msg_block
    assert "&lt;test&gt; &amp;" in msg_block
    assert "賣出與停利不受影響" in msg_block

    msg_rec = format_event_telegram_html(
        {
            "event": "buy_cash_recovered",
            "reason": "可用美元已恢復至 $10,000.00",
        }
    )
    assert msg_rec is not None
    assert "買進資金安全閘門已自動恢復" in msg_rec


# ---------------------------------------------------------------------------
# Phase 5 Round 1 Adversarial Hardening Tests (P0-1 through P3-3)
# ---------------------------------------------------------------------------


class _FakeShioajiAPI:
    """Minimal fake Shioaji SDK object wired directly into real `ShioajiUSBroker`."""

    def __init__(self) -> None:
        self.balance_payload: Any = {"currency": "USD", "available_balance": 10_000.0, "total_balance": 10_000.0}
        self.balance_exc: Optional[Exception] = None
        self.balance_calls: int = 0
        self.settlements_payload: Any = []
        self.settlements_exc: Optional[Exception] = None
        self.positions_payload: list[Any] = []
        self.placed_orders: list[Any] = []

    def account_balance(self, _acct: Any) -> Any:
        self.balance_calls += 1
        if self.balance_exc is not None:
            raise self.balance_exc
        return self.balance_payload

    def settlements(self, _acct: Any) -> Any:
        if self.settlements_exc is not None:
            raise self.settlements_exc
        return self.settlements_payload

    def list_positions(self, _acct: Any) -> list[Any]:
        return list(self.positions_payload)

    def update_status(self, *_a: Any, **_kw: Any) -> None:
        pass

    def list_trades(self) -> list[Any]:
        return []


def _make_real_shioaji_engine(
    tmp_path: Path,
    *,
    local_cash: float = 10_000.0,
    skimmed_cash: float = 0.0,
    auto_sync: bool = False,
) -> tuple[Database, ShioajiUSBroker, _FakeShioajiAPI, StrategyEngine]:
    db = Database(tmp_path / "real_shioaji.db")
    s0 = db.get_settings()
    s0.broker_type = "shioaji_live"
    db.save_settings(s0, sync_active_mode=True)

    s = db.get_settings()
    s.velocity_guard_enabled = False
    s.strict_live_balance_check = True
    s.block_buy_on_cash_mismatch = True
    s.auto_sync_broker_cash = auto_sync
    s.shioaji_simulation = False
    db.save_settings(s)

    db.save_pools(
        PoolAllocation(
            broker_cash_usd=local_cash,
            skimmed_cash_pool_usd=skimmed_cash,
            emergency_cash_usd=0.0,
            sgov_parked_usd=0.0,
        )
    )
    md = MarketDataProvider()
    broker = ShioajiUSBroker(s, md, ledger=db)
    fake_api = _FakeShioajiAPI()
    broker._api = fake_api
    broker._us_account = SimpleNamespace(account_type="H", broker_id="fixture", account_id="synthetic", signed=True)
    broker._connected = True
    broker._degraded = False
    broker.get_quote = lambda sym: Quote(  # type: ignore[method-assign]
        symbol=sym.upper(),
        price=100.0,
        prev_close=100.0,
        change_pct=0.0,
        high_52w=120.0,
        low_52w=80.0,
        drawdown_pct=16.7,
        timestamp=utc_now_iso(),
        source="shioaji_us",
        is_override=False,
        is_stale=False,
    )
    broker.place_order = lambda req: (  # type: ignore[method-assign]
        fake_api.placed_orders.append(req)
        or BrokerOrderResult(
            broker_order_id=f"SJ-{len(fake_api.placed_orders):04d}",
            status="submitted",
            fill_price=None,
            notional_usd=round(float(req.limit_price or 100.0) * req.quantity, 2),
            fee_usd=1.0,
            message="submitted",
        )
    )
    def sync(ids, **kwargs):
        updates = {oid: u for oid in ids if (u := broker.get_order_status(oid)) is not None}
        for update in updates.values():
            update.account_identity = broker.order_account_identity()
        return updates

    broker.sync_open_orders = sync
    eng = StrategyEngine(db, md, auto_connect=False)
    eng.broker = broker
    eng._must_queue_for_rth = lambda _s=None: False  # type: ignore[method-assign]
    return db, broker, fake_api, eng


def test_p0_1_real_shioaji_balance_outage_never_disconnects_broker_or_blocks_sell(tmp_path: Path):
    """10 consecutive `account_balance()` failures MUST NOT disconnect/degrade ShioajiUSBroker or block SELL!"""
    from backend.models import ManualPosition

    db, broker, fake_api, eng = _make_real_shioaji_engine(tmp_path, local_cash=10_000.0)
    db.save_manual_position(
        ManualPosition(symbol="SMH", shares=10, avg_cost=90.0, total_cost_basis=900.0, updated_at=utc_now_iso())
    )
    fake_api.balance_exc = RuntimeError("account_balance 504 timeout")

    # Hammer account_balance 10 times directly AND via BUY attempts
    for _ in range(10):
        assert broker.get_account_balance() is None
    assert broker._connected is True
    assert broker._degraded is False
    assert broker.is_healthy() is True
    assert broker._consecutive_sync_errors == 0
    assert broker._balance_error_count == 10

    # BUY is strictly blocked (fail-closed)
    with pytest.raises(ValueError, match="無法即時向券商 API 驗證美元可用餘額"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=5, limit_price=100.0)
        )
    assert len(fake_api.placed_orders) == 0

    # Negative failure cache prevents preview spam from hammering Shioaji API!
    calls_before = fake_api.balance_calls
    for _ in range(5):
        p = eng.preview_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=5, limit_price=100.0)
        )
        assert p["sufficient_funds"] is False
    assert fake_api.balance_calls == calls_before  # Served from 10s negative failure cache!

    # SELL MUST STILL SUCCEED unconditionally despite 10+ balance failures!
    sell_res = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="SELL", order_type="LMT", quantity=5, limit_price=100.0)
    )
    assert sell_res["submitted"] is True
    assert len(fake_api.placed_orders) == 1
    assert fake_api.placed_orders[0].action == "SELL"


def test_p0_2_p1_1_p2_6_real_shioaji_settlements_unverified_missing_ccy_and_no_netting(tmp_path: Path):
    """1) settlements() failure sets settlement_verified=False -> blocks strict BUY & refuses auto/manual cash sync.
    2) Missing currency on non-zero settlement row sets settlement_verified=False (never treated as USD).
    3) +$10k receivable and -$9k payable MUST NOT net to +$1k (all $9k payable deducted from buying power!).
    """
    db, broker, fake_api, eng = _make_real_shioaji_engine(tmp_path, local_cash=2_000.0, auto_sync=True)
    # 1) settlements() fails while acc_balance still shows $10,000 -> auto-sync MUST NOT rewrite $2k -> $10k!
    fake_api.balance_payload = {"currency": "USD", "acc_balance": 10_000.0}
    fake_api.settlements_exc = TimeoutError("settlements RPC timeout")
    bal = broker.get_account_balance()
    assert bal is not None and bal.settlement_verified is False

    recon = eng.reconcile_positions()
    assert recon["cash"]["auto_synced"] is False
    assert db.get_pools().broker_cash_usd == 2_000.0

    with pytest.raises(ValueError, match="未交割款明細暫無法確認"):
        eng.apply_broker_cash_sync()
    with pytest.raises(ValueError, match="未交割應付款明細"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=5, limit_price=100.0)
        )

    # 2) Missing currency on non-zero settlement row (e.g. TWD 300,000 without ccy field) -> unverified!
    fake_api.settlements_exc = None
    fake_api.settlements_payload = [{"amount": 300_000.0}]
    bal2 = broker.get_account_balance()
    assert bal2 is not None and bal2.settlement_verified is False

    # 3) P1-1: Settled $10k + $10k receivable - $9k payable (net +$1k); local $11k -> ONLY $1k free, NOT $10k!
    pools = db.get_pools()
    pools.broker_cash_usd = 11_000.0
    db.save_pools(pools)
    fake_api.balance_payload = {"currency": "USD", "available_balance": 10_000.0, "total_balance": 10_000.0}
    fake_api.settlements_payload = [
        {"currency": "USD", "amount": 10_000.0},
        {"currency": "USD", "amount": -9_000.0},
    ]
    eng._invalidate_live_balance_cache()
    bal3 = broker.get_account_balance()
    assert bal3 is not None
    assert bal3.settlement_verified is True
    assert bal3.pending_payable_usd == 9_000.0
    assert bal3.pending_receivable_usd == 10_000.0
    assert bal3.pending_settlement_usd == 1_000.0

    # $9,000 BUY MUST be blocked (only $1,000 settled after $9k payable!)
    with pytest.raises(ValueError, match="不足"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=90, limit_price=100.0)
        )
    # $900 BUY (<= $1,000) MUST succeed!
    ok = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=9, limit_price=100.0)
    )
    assert ok["submitted"] is True


def test_p1_2_p1_3_incremental_tracking_partial_fill_gross_hold_and_small_deposit(tmp_path: Path):
    """Verify P1-2 (no double-release of single drop across refreshes + partial fill preserves remainder)
    and P1-3 (broker holding gross without fee releases cleanly + small deposit never locks resting order).
    """
    # Part A (Opus P1-2 exact trace): total=None, avail=$10k, pending=+$10k, local=$20k
    db, broker, eng = _make_strict_live_engine(
        tmp_path / "p1_2",
        {"SMH": 100.0, "NVDA": 100.0, "AVGO": 100.0},
        local_cash=20_000.0,
        broker_avail=10_000.0,
        broker_total=None,
        pending_settlement=10_000.0,
        block_mismatch=False,
    )
    # Submit Order A ($4,003.20) & Order B ($4,003.20) before broker reflects either
    r_a = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=40, limit_price=100.0)
    )
    r_b = eng.place_spot_order(
        SpotOrderRequest(symbol="NVDA", action="BUY", order_type="LMT", quantity=40, limit_price=100.0)
    )
    assert r_a["submitted"] is True and r_b["submitted"] is True

    # Broker reflects ONLY Order A -> avail becomes $5,996.80
    broker.balance = BrokerAccountBalance(
        currency="USD", available_cash_usd=5_996.80, total_cash_usd=None, pending_settlement_usd=10_000.0
    )
    # Refresh 1 releases A, keeps B -> free = $1,993.60
    g1 = eng._evaluate_buy_cash_gate(4_003.20, force_refresh_broker=True)
    assert g1["allowed"] is False and abs(g1["effective_free_cash_usd"] - 1_993.60) < 0.05
    # Refresh 2 MUST NOT re-apply the same drop to B! Free MUST STILL be $1,993.60!
    g2 = eng._evaluate_buy_cash_gate(4_003.20, force_refresh_broker=True)
    assert g2["allowed"] is False and abs(g2["effective_free_cash_usd"] - 1_993.60) < 0.05

    # Partial fill of Order B (10 of 40 shares filled) MUST preserve tracking for remaining 30 shares!
    bid_b = r_b["order"]["broker_order_id"]
    broker.order_updates[bid_b].status = "partially_filled"
    broker.order_updates[bid_b].filled_qty = 10
    broker.order_updates[bid_b].avg_fill_price = 100.0
    eng.sync_broker_orders()
    assert r_b["order"]["id"] in eng._post_bal_snap_buy_orders
    assert eng._post_bal_snap_buy_orders[r_b["order"]["id"]]["remaining_qty"] == 30

    # Part B (P1-3): Broker reserves GROSS ($6,000, excluding $4.80 commission) + small $2,000 deposit!
    db2, broker2, eng2 = _make_strict_live_engine(
        tmp_path / "p1_3",
        {"SMH": 100.0, "NVDA": 100.0},
        local_cash=10_000.0,
        broker_avail=10_000.0,
        broker_total=10_000.0,
        block_mismatch=False,
    )
    r60 = eng2.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=60, limit_price=100.0)
    )
    assert r60["submitted"] is True
    # Broker holds ONLY gross $6,000 (not $6,004.80) AND user deposits $2,000 -> total=$12,000, avail=$6,000!
    pools2 = db2.get_pools()
    pools2.broker_cash_usd = 12_000.0
    db2.save_pools(pools2)
    broker2.balance = BrokerAccountBalance(
        currency="USD", available_cash_usd=6_000.0, total_cash_usd=12_000.0
    )
    # Order must be released via earmark_increase ($6,000 >= est_gross $6,000 - 0.05), NOT deadlocked!
    r50 = eng2.place_spot_order(
        SpotOrderRequest(symbol="NVDA", action="BUY", order_type="LMT", quantity=50, limit_price=100.0)
    )
    assert r50["submitted"] is True


def test_p1_4_unexpected_error_in_submit_gate_rolls_back_cleanly(tmp_path: Path):
    """An unexpected SQLite lock / RuntimeError inside `_submit_order` BUY gate MUST convert to
    `_InsufficientFundsBlockedOrder(balance_unavailable)` and roll back `pending_submit` + tranche cleanly!
    """
    db, broker, eng = _make_strict_live_engine(
        tmp_path, {"SMH": 100.0}, local_cash=10_000.0, broker_avail=10_000.0, broker_total=10_000.0
    )
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=3_000.0,
            tranche_weights=[100],
            buy_drops_pct=[0],
            immediate_first_tranche=False,
        )
    )
    # Inject unexpected DB lock error inside _evaluate_buy_cash_gate
    eng._evaluate_buy_cash_gate = lambda *a, **kw: (_ for _ in ()).throw(RuntimeError("sqlite3 database is locked"))  # type: ignore[method-assign]
    res = eng._execute_buy(bot, bot.tranches[0], 10, 100.0, "lock test")
    assert res["event"] == "buy_blocked_insufficient_cash"
    assert res["block_code"] == "balance_unavailable"
    assert len(broker.placed_orders) == 0
    assert db.list_open_orders() == []  # Rolled back — ZERO stranded pending_submit!
    b_after = db.get_bot(bot.id)
    assert b_after is not None and b_after.tranches[0].status == "waiting"


def test_p1_5_skimmed_cash_pool_cannot_be_spent_by_buy(tmp_path: Path):
    """Local cash=$10k, skimmed=$2k; broker settled=$4k + pending_receivable=+$8k (diff=0).
    Skimmed $2k MUST be subtracted from broker bounds -> effective free = $2,000, NOT $4,000!
    """
    db, broker, eng = _make_strict_live_engine(
        tmp_path,
        {"SMH": 100.0},
        local_cash=10_000.0,
        skimmed_cash=2_000.0,
        broker_avail=4_000.0,
        broker_total=4_000.0,
        pending_settlement=8_000.0,
        block_mismatch=True,
    )
    # $3,900 BUY MUST be blocked (would eat into $2,000 skimmed pool!)
    with pytest.raises(ValueError, match="不足"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=39, limit_price=100.0)
        )
    snap = eng.get_dashboard_snapshot()
    assert snap["anti_default_guard"]["effective_free_cash_usd"] == 2_000.0

    # $1,900 BUY (<= $2,000 non-skimmed settled cash) MUST succeed!
    ok = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=19, limit_price=100.0)
    )
    assert ok["submitted"] is True


def test_p2_2_p3_4_no_false_recovery_alert_and_clears_after_deposit_or_pool_patch(tmp_path: Path):
    """Bot blocked needing $5,000 with $500 cash MUST NOT emit false `buy_cash_recovered` on reconcile;
    must emit recovery ONLY once available cash genuinely covers $5,000!
    """
    db, broker, eng = _make_strict_live_engine(
        tmp_path,
        {"SMH": 100.0},
        local_cash=500.0,
        broker_avail=500.0,
        broker_total=500.0,
    )
    notifs: list[dict[str, Any]] = []
    eng.on_notify_events = lambda evs: notifs.extend(evs)

    # Single-order $5,000 BUY records non-blocking insufficient notice (does not freeze global account buying)
    with pytest.raises(ValueError):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=50, limit_price=100.0)
        )
    assert eng._cash_block_active is False
    assert "SMH" in eng._insufficient_buy_requirements

    # Reconcile at $500 (matched!) MUST NOT falsely claim recovered!
    recon = eng.reconcile_positions()
    assert recon["status"] == "matched"
    assert "SMH" in eng._insufficient_buy_requirements
    assert not any(e.get("event") == "buy_cash_recovered" for e in notifs)

    # Deposit + update pool to $6,000 -> immediately clears insufficient notice & emits genuine recovery!
    from backend.models import PoolPatchRequest

    broker.balance = BrokerAccountBalance(currency="USD", available_cash_usd=6_000.0, total_cash_usd=6_000.0)
    eng.patch_pools(PoolPatchRequest(broker_cash_usd=6_000.0))
    assert eng._cash_block_active is False
    assert eng._insufficient_buy_requirements == {}
    assert any(e.get("event") == "buy_cash_recovered" for e in notifs)


def test_p2_3_p2_5_p2_6b_p2_7_comp_requeue_negative_bal_no_inflate_and_material_tol(tmp_path: Path):
    """1) P2-3: Spot BUY comp blocked by cash_mismatch/insufficient_cash requeues during RTH, recovers on deposit,
       and expires cleanly on RTH close.
    2) P2-5: Confirmed negative balance (-$500) blocks BUY even when strict_live_balance_check=False.
    3) P2-6(b): apply_broker_cash_sync with total_cash_usd=None + queued comp NEVER inflates ledger cash.
    4) P2-7: Tiny $3 ADR fee drift on $50k account does NOT hard-lock buying; $200 deficit DOES hard-lock.
    """
    # 1) P2-3: Spot comp blocked by cash_mismatch requeues, recovers on deposit, or expires at after_hours!
    db, broker, eng = _make_strict_live_engine(
        tmp_path / "p2_3",
        {"SMH": 100.0},
        local_cash=10_000.0,
        broker_avail=8_000.0,
        broker_total=8_000.0,
        block_mismatch=True,
    )
    comp = QueuedCompensationOrder(
        id="comp-spot-mismatch-1",
        source="spot",
        bot_id=None,
        bot_name="手動現股交易",
        symbol="SMH",
        action="BUY",
        order_type="LMT",
        leg_type="spot",
        leg_index=0,
        quantity=10,
        budget_cap_usd=1_100.0,
        original_trigger_price=100.0,
        max_chase_pct=5.0,
        slippage_limit_pct=0.3,
        tif="DAY",
        execution_mode="full_auto",
        reason="spot open buy",
        queued_session="after_hours",
        scheduled_open_tw="22:32",
        created_at=utc_now_iso(),
    )
    db.save_compensation_order(comp)
    eng.process_compensation_queue(force_simulate_open=True)
    # Requeued (NOT permanently failed!)
    c_mid = db.get_compensation_order(comp.id)
    assert c_mid is not None and c_mid.status == "queued"

    # Simulate RTH close expiry on a second comp that waited through real RTH
    comp_exp = comp.model_copy(
        update={"id": "comp-spot-exp-1", "rested_during_real_rth": True, "rested_et_date": "2020-01-01"}
    )
    db.save_compensation_order(comp_exp)
    # Deposit resolves mismatch -> BOTH execute. Wave 2 (A11): a cash-deferred reservation that waited through a
    # whole session is NOT expired at the close — it waits across days until the funds arrive.
    broker.balance = BrokerAccountBalance(currency="USD", available_cash_usd=10_000.0, total_cash_usd=10_000.0)
    evs = eng.process_compensation_queue(force_simulate_open=True)
    assert db.get_compensation_order(comp_exp.id).status == "executed"
    assert not any(e.get("event") == "compensation_expired" for e in evs)
    assert db.get_compensation_order(comp.id).status == "executed"

    # 2) P2-5: Confirmed negative balance (-$500) with strict_live_balance_check=False -> $0 buying power!
    s = db.get_settings()
    s.strict_live_balance_check = False
    s.block_buy_on_cash_mismatch = False
    db.save_settings(s)
    broker.balance = BrokerAccountBalance(currency="USD", available_cash_usd=-500.0, total_cash_usd=-500.0)
    eng._invalidate_live_balance_cache()
    with pytest.raises(ValueError, match="不足"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=1, limit_price=100.0)
        )

    # 3) P2-6(b): apply_broker_cash_sync with total=None & $5,000 queued comp MUST NOT inflate $10k -> $15k!
    db3, broker3, eng3 = _make_strict_live_engine(
        tmp_path / "p2_6b",
        {"SMH": 100.0},
        local_cash=10_000.0,
        broker_avail=10_000.0,
        broker_total=None,
    )
    db3.save_compensation_order(
        comp.model_copy(update={"id": "comp-q-5k", "budget_cap_usd": 5_000.0, "status": "queued"})
    )
    sync_res = eng3.apply_broker_cash_sync()
    assert sync_res["new_broker_cash_usd"] == 10_000.0  # NOT $15,000!

    # 4) P2-7: Tiny $3 ADR fee drift on $50k account allows BUY; $200 deficit hard-locks!
    db4, broker4, eng4 = _make_strict_live_engine(
        tmp_path / "p2_7",
        {"SMH": 100.0},
        local_cash=50_000.0,
        broker_avail=49_997.0,
        broker_total=49_997.0,
        block_mismatch=True,
    )
    ok_tiny = eng4.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=10, limit_price=100.0)
    )
    assert ok_tiny["submitted"] is True

    # Now $200 deficit (> max($25, 0.1%=$50)) MUST hard-lock!
    broker4.balance = BrokerAccountBalance(currency="USD", available_cash_usd=48_799.20, total_cash_usd=49_800.0)
    with pytest.raises(ValueError, match="低於本機帳本"):
        eng4.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=1, limit_price=100.0)
        )


def test_p3_1_p3_2_p3_3_late_balance_block_exact_max_buyable_and_etf_buffer_scaling(tmp_path: Path):
    """1) P3-1: direct auto-buy blocked by the FINAL pre-submit balance gate sends nothing, unlocks the tranche,
       never counts as a broker rejection, and buys normally once the balance is verifiable again.
    2) P3-2: max_buyable_shares at $80k cash reflects SinoPac $50k overflow 1.0% fee tier so 100% buy passes!
    3) P3-3: Custom ETF BUY with budget==cash and 5% buffer auto-trims target spend and succeeds!
    """
    db, broker, eng = _make_strict_live_engine(
        tmp_path,
        {"SMH": 100.0, "NVDA": 100.0, "AVGO": 100.0},
        local_cash=80_000.0,
        broker_avail=80_000.0,
        broker_total=80_000.0,
    )
    # 1) P3-2: At $80k cash, preview 1 share -> max_buyable_shares MUST account for 1.0% overflow fee above $50k!
    prev = eng.preview_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=1, limit_price=100.0)
    )
    max_sh = prev["max_buyable_shares"]
    assert max_sh < 799  # 799 shares costs ~$80,239 > $80,000!
    # Buying exact `max_buyable_shares` MUST pass gate; `max_sh + 1` MUST fail!
    prev_ok = eng.preview_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=max_sh, limit_price=100.0)
    )
    assert prev_ok["sufficient_funds"] is True
    prev_over = eng.preview_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=max_sh + 1, limit_price=100.0)
    )
    assert prev_over["sufficient_funds"] is False

    # 2) P3-1: balance becomes unverifiable between the trigger's pre-check and the final gate inside _submit_order
    sent_before = len(broker.placed_orders)
    orig_gate = eng._evaluate_buy_cash_gate
    gate_calls = {"n": 0}

    def _gate_fails_at_submit(*a, **kw):
        gate_calls["n"] += 1
        res = orig_gate(*a, **kw)
        if gate_calls["n"] == 1:
            return res
        return {
            **res,
            "allowed": False,
            "block_code": "balance_unavailable",
            "reason": "模擬送單瞬間餘額查無回應",
        }

    eng._evaluate_buy_cash_gate = _gate_fails_at_submit  # type: ignore[method-assign]
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            anchor_mode="deep_dip",
            budget_usd=5_000.0,
            tranche_weights=[100],
            buy_drops_pct=[0],
            immediate_first_tranche=True,
        )
    )
    eng._evaluate_buy_cash_gate = orig_gate  # type: ignore[method-assign]
    assert gate_calls["n"] >= 2, "final pre-submit gate was never reached"
    assert len(broker.placed_orders) == sent_before
    b_blk = db.get_bot(bot.id)
    assert b_blk.tranches[0].status == "waiting" and b_blk.tranches[0].staged_order_id is None
    assert b_blk.consecutive_rejects == 0 and b_blk.is_paused is False
    assert [o for o in db.list_open_orders() if o.bot_id == bot.id] == []
    # Balance verifiable again -> the very next tick buys directly, without any human step
    eng.evaluate_bot(b_blk)
    assert len(broker.placed_orders) == sent_before + 1
    assert db.list_signals() == []

    # 3) P3-3: Custom ETF BUY with $10k budget == $10k cash and 5% buffer auto-scales down & succeeds!
    db2, broker2, eng2 = _make_strict_live_engine(
        tmp_path / "etf_buf",
        {"NVDA": 100.0, "AVGO": 100.0},
        local_cash=10_000.0,
        broker_avail=10_000.0,
        broker_total=10_000.0,
        buffer_pct=5.0,
    )
    etf = eng2.create_custom_etf(
        CreateCustomETFRequest(
            ticker="CHIPS",
            name="晶片雙黨",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        )
    )
    p_etf = eng2.preview_custom_etf_trade(
        etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=10_000.0)
    )
    assert p_etf["sufficient_funds"] is True
    assert p_etf["total_buy_net_usd"] <= round(10_000.0 / 1.05, 2) + 0.01
    res_etf = eng2.trade_custom_etf(
        etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=10_000.0)
    )
    assert res_etf["submitted_count"] == 2


# ---------------------------------------------------------------------------
# Phase 5 Round 2 Adversarial Hardening Tests (P0-A through P3-2)
# ---------------------------------------------------------------------------


def test_r2_p0_a_p1_a_unposted_buy_fill_blocks_upward_sync_and_overspend(tmp_path: Path):
    """R2 P0-A & P1-A: Right after a BUY fills while broker `acc_balance` is unchanged and `settlements()`
    returns `[]`:
    1) Auto-sync and manual `apply_broker_cash_sync` MUST refuse UPWARD overwrite ($2k -> $10k),
       while DOWNWARD sync remains allowed.
    2) With $10k settled + $10k unsettled sell receivable ($20k local), filling a $9k BUY ($11k local)
       MUST block a second $9k BUY even when broker still reports $10k settled and 0 payable!
    """
    # 1) P0-A: $10k cash -> $8k BUY fills -> local $2k; broker still shows $10k & settlements=[]
    db, broker, fake_api, eng = _make_real_shioaji_engine(tmp_path / "p0_a", local_cash=10_000.0, auto_sync=True)
    fake_api.balance_payload = {"currency": "USD", "acc_balance": 10_000.0}
    fake_api.settlements_payload = []

    res = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=80, limit_price=100.0)
    )
    bid = res["order"]["broker_order_id"]
    broker.get_order_status = lambda oid: (  # type: ignore[method-assign]
        BrokerOrderUpdate(
            broker_order_id=bid,
            symbol="SMH",
            action="BUY",
            status="filled",
            order_qty=80,
            filled_qty=80,
            avg_fill_price=100.0,
            message="filled",
        )
        if oid == bid
        else None
    )
    eng.sync_broker_orders()
    cash_after_fill = db.get_pools().broker_cash_usd
    assert cash_after_fill < 2_100.0  # ~$1,993.60

    # Auto-sync MUST refuse upward rewrite back to $10,000!
    recon = eng.reconcile_positions()
    assert recon["cash"]["auto_synced"] is False
    assert db.get_pools().broker_cash_usd == cash_after_fill

    # Manual apply_broker_cash_sync MUST also refuse upward overwrite!
    with pytest.raises(ValueError, match="本機買進成交尚未反映"):
        eng.apply_broker_cash_sync()

    # Second $8k BUY MUST be blocked!
    with pytest.raises(ValueError, match="不足"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=80, limit_price=100.0)
        )

    # Phase 12 R2 P1-1: While the same-day $8k BUY is STILL nominally unsettled (unposted at broker),
    # even a downward sync (e.g. bank drops to $1,500 < $1,993.60) MUST be refused so the active
    # anti-default cash_mismatch block is NOT switched off while $8,006.40 is still owed at T+1!
    fake_api.balance_payload = {"currency": "USD", "acc_balance": 1_500.0}
    recon_down_same_day = eng.reconcile_positions()
    assert recon_down_same_day["cash"]["auto_synced"] is False
    assert db.get_pools().broker_cash_usd == cash_after_fill
    with pytest.raises(ValueError, match="本機買進成交尚未反映"):
        eng.apply_broker_cash_sync()
    # Anti-default BUY gate MUST remain blocked for a new $1,000 BUY!
    assert eng._evaluate_buy_cash_gate(1_000.0, force_refresh_broker=True)["allowed"] is False

    # 2) P1-A: $10k settled + $10k unsettled sell receivable ($20k local); $9k BUY fills -> local $11k;
    # broker still reports $10k avail/total + $10k receivable + $0 payable -> 2nd $9k BUY MUST be blocked!
    db2, broker2, fake_api2, eng2 = _make_real_shioaji_engine(tmp_path / "p1_a", local_cash=20_000.0)
    fake_api2.balance_payload = {"currency": "USD", "available_balance": 10_000.0, "total_balance": 10_000.0}
    fake_api2.settlements_payload = [{"currency": "USD", "amount": 10_000.0}]

    res_a = eng2.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=90, limit_price=100.0)
    )
    bid_a = res_a["order"]["broker_order_id"]
    broker2.get_order_status = lambda oid: (  # type: ignore[method-assign]
        BrokerOrderUpdate(
            broker_order_id=bid_a,
            symbol="SMH",
            action="BUY",
            status="filled",
            order_qty=90,
            filled_qty=90,
            avg_fill_price=100.0,
            message="filled",
        )
        if oid == bid_a
        else None
    )
    eng2.sync_broker_orders()
    assert db2.get_pools().broker_cash_usd < 11_000.0

    # Second $9k BUY MUST fail (only ~$993 settled left after the unposted $9k BUY fill!)
    with pytest.raises(ValueError, match="不足"):
        eng2.place_spot_order(
            SpotOrderRequest(symbol="NVDA", action="BUY", order_type="LMT", quantity=90, limit_price=100.0)
        )


def test_r2_p1_b_unknown_settlement_amount_field_fails_closed(tmp_path: Path):
    """R2 P1-B: A settlement row with an unrecognised amount field (missing/None/NaN) MUST set
    `settlement_verified=False` and block strict live BUY (NEVER silently skipped as $0!).
    """
    db, broker, fake_api, eng = _make_real_shioaji_engine(tmp_path, local_cash=10_000.0)
    fake_api.balance_payload = {"currency": "USD", "available_balance": 10_000.0, "total_balance": 10_000.0}
    fake_api.settlements_payload = [{"currency": "USD", "unrecognized_sdk_amt": -8_000.0}]
    bal = broker.get_account_balance()
    assert bal is not None and bal.settlement_verified is False

    with pytest.raises(ValueError, match="未交割應付款明細"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=10, limit_price=100.0)
        )


def test_r2_p2_a_filled_order_drop_isolation_preview_baseline_and_avail_only_payable(tmp_path: Path):
    """R2 P2-A:
    1) Filled order A keeps `closed_pending_drop=True` so A's lagging broker drop absorbs into A, NOT B!
    2) Read-only preview caching $10k below old $12k baseline MUST NOT create a fake $2k drop after submit!
    3) Avail-only broker (`total=None`) whose `avail` ALREADY excludes $9k payable does NOT double-subtract!
    """
    # 1) A ($4k) & B ($4k) submitted; A fills; broker reflects A ($10k -> $5,996.80) -> B MUST stay tracked!
    db, broker, eng = _make_strict_live_engine(
        tmp_path / "drop_iso",
        {"SMH": 100.0, "NVDA": 100.0, "AVGO": 100.0},
        local_cash=20_000.0,
        broker_avail=10_000.0,
        broker_total=None,
        pending_settlement=10_000.0,
        block_mismatch=False,
    )
    r_a = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=40, limit_price=100.0)
    )
    r_b = eng.place_spot_order(
        SpotOrderRequest(symbol="NVDA", action="BUY", order_type="LMT", quantity=40, limit_price=100.0)
    )
    bid_a = r_a["order"]["broker_order_id"]
    broker.order_updates[bid_a].status = "filled"
    broker.order_updates[bid_a].filled_qty = 40
    broker.order_updates[bid_a].avg_fill_price = 100.0
    eng.sync_broker_orders()
    assert eng._post_bal_snap_buy_orders[r_a["order"]["id"]]["closed_pending_drop"] is True

    # Broker reflects A -> avail=$5,996.80. A absorbs drop; B MUST stay tracked so free=$1,993.60!
    broker.balance = BrokerAccountBalance(
        currency="USD", available_cash_usd=5_996.80, total_cash_usd=None, pending_settlement_usd=10_000.0
    )
    g = eng._evaluate_buy_cash_gate(4_003.20, force_refresh_broker=True)
    assert g["allowed"] is False and abs(g["effective_free_cash_usd"] - 1_993.60) < 0.05

    # 2) Stale baseline $12k -> read-only preview caches $10k -> bot submits $1.5k -> refresh $10k keeps order!
    db2, broker2, eng2 = _make_strict_live_engine(
        tmp_path / "base_shift",
        {"SMH": 100.0, "NVDA": 100.0},
        local_cash=10_000.0,
        broker_avail=12_000.0,
        broker_total=None,
        block_mismatch=False,
    )
    eng2._evaluate_buy_cash_gate(0.0, force_refresh_broker=True, read_only=False)  # sets baseline=$12k
    eng2._invalidate_live_balance_cache()
    broker2.balance = BrokerAccountBalance(currency="USD", available_cash_usd=10_000.0, total_cash_usd=None)
    # Read-only preview caches $10k WITHOUT moving _last_observed_broker_avail ($12k)!
    eng2.preview_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=15, limit_price=100.0)
    )
    # Submit $1.5k BUY via _execute_buy using cached $10k -> MUST advance baseline to $10k!
    bot2 = eng2.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=2_000.0,
            tranche_weights=[100],
            buy_drops_pct=[0],
            immediate_first_tranche=False,
        )
    )
    res2 = eng2._execute_buy(bot2, bot2.tranches[0], 15, 100.0, "baseline test")
    assert res2["event"] == "order_submitted"
    # Refresh still at $10k -> MUST NOT see a fake $2k drop ($12k->$10k)! Order stays tracked -> free=$8,498.80!
    g2 = eng2._evaluate_buy_cash_gate(9_000.0, force_refresh_broker=True)
    assert g2["allowed"] is False and abs(g2["effective_free_cash_usd"] - 8_498.80) < 0.05

    # 3) Avail-only (`total=None`) where broker `avail=$1,000` ALREADY excluded `$9,000` payable (`local=$1,000`)
    db3, broker3, eng3 = _make_strict_live_engine(
        tmp_path / "avail_pay",
        {"SMH": 100.0},
        local_cash=1_000.0,
        broker_avail=1_000.0,
        broker_total=None,
        pending_settlement=-9_000.0,
        block_mismatch=True,
    )
    g3 = eng3._evaluate_buy_cash_gate(500.0, force_refresh_broker=True)
    assert g3["allowed"] is True and g3["effective_free_cash_usd"] == 1_000.0


def test_r2_p2_b_fifo_deferred_compensations_do_not_deadlock_each_other(tmp_path: Path):
    """R2 P2-B: Local cash=$7k with two deferred BUY compensations A ($5k) and B ($5k):
    A MUST execute in FIFO order and B stays cleanly queued (ZERO mutual deadlock!).
    """
    db, broker, eng = _make_strict_live_engine(
        tmp_path,
        {"SMH": 100.0, "NVDA": 100.0},
        local_cash=7_000.0,
        broker_avail=7_000.0,
        broker_total=7_000.0,
    )
    c_a = QueuedCompensationOrder(
        id="comp-fifo-a",
        source="spot",
        bot_id=None,
        bot_name="手動現股交易",
        symbol="SMH",
        action="BUY",
        order_type="LMT",
        leg_type="spot",
        leg_index=0,
        quantity=50,
        budget_cap_usd=5_004.0,
        original_trigger_price=100.0,
        max_chase_pct=5.0,
        slippage_limit_pct=0.0,
        tif="DAY",
        execution_mode="full_auto",
        reason="FIFO A",
        queued_session="after_hours",
        scheduled_open_tw="22:32",
        created_at="2026-12-04T01:00:00+00:00",
    )
    c_b = c_a.model_copy(
        update={
            "id": "comp-fifo-b",
            "symbol": "NVDA",
            "reason": "FIFO B",
            "created_at": "2026-12-04T01:01:00+00:00",
        }
    )
    db.save_compensation_order(c_a)
    db.save_compensation_order(c_b)

    eng.process_compensation_queue(force_simulate_open=True)
    assert db.get_compensation_order("comp-fifo-a").status == "executed"
    assert db.get_compensation_order("comp-fifo-b").status == "queued"
    assert len(broker.placed_orders) == 1
    assert broker.placed_orders[0].symbol == "SMH"


def test_r2_p2_c_p2_d_p3_2_banner_expiry_fail_cache_on_comps_and_expired_buy_title(tmp_path: Path):
    """1) R2 P2-D: Multiple deferred spot/bot BUY compensations during a failing balance API hit
       `get_account_balance()` ONLY ONCE per 10s negative cache window, while SELL / trailing stop still runs!
    2) R2 P2-C: Stale blocked requirement expires after 2 minutes; lower-price BUY for same symbol clears block;
       suppressed recovery keeps block throttle intact and flushes later!
    3) R2 P3-2: Telegram title for expired BUY compensation says `開盤買進補償收盤過期`, not 賣單!
    """
    db, broker, eng = _make_strict_live_engine(
        tmp_path,
        {"SMH": 100.0, "NVDA": 100.0, "AVGO": 100.0},
        local_cash=10_000.0,
        broker_avail=10_000.0,
        broker_total=10_000.0,
    )
    broker.balance_raises = True
    for i, sym in enumerate(("SMH", "NVDA", "AVGO")):
        db.save_compensation_order(
            QueuedCompensationOrder(
                id=f"comp-hang-{i}",
                source="spot",
                bot_id=None,
                bot_name="手動現股交易",
                symbol=sym,
                action="BUY",
                order_type="LMT",
                leg_type="spot",
                leg_index=0,
                quantity=10,
                budget_cap_usd=1_100.0,
                original_trigger_price=100.0,
                max_chase_pct=5.0,
                slippage_limit_pct=0.0,
                tif="DAY",
                execution_mode="full_auto",
                reason="hang test",
                queued_session="after_hours",
                scheduled_open_tw="22:32",
                created_at=f"2026-12-04T01:0{i}:00+00:00",
            )
        )
    # Process all 3 deferred spot BUYs while balance endpoint is failing -> MUST query broker ONLY ONCE!
    eng.process_compensation_queue(force_simulate_open=True)
    assert broker.balance_query_count == 1
    assert all(db.get_compensation_order(f"comp-hang-{i}").status == "queued" for i in range(3))

    # Trailing stop / spot SELL still executes immediately with ZERO balance queries!
    from backend.models import ManualPosition

    db.save_manual_position(
        ManualPosition(symbol="SMH", shares=10, avg_cost=90.0, total_cost_basis=900.0, updated_at=utc_now_iso())
    )
    sell_res = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="SELL", order_type="LMT", quantity=5, limit_price=100.0)
    )
    assert sell_res["submitted"] is True
    assert broker.balance_query_count == 1  # Still 1!

    # R2 P2-C: Stale blocked requirement expires after 120s TTL
    eng._blocked_buy_requirements = {"MEGA": (50_000.0, "balance_unavailable", 0.0)}
    eng._cash_block_active = True
    eng._prune_expired_blocked_requirements(ttl_sec=120.0)
    assert eng._cash_block_active is False

    # R2 P2-C: Single-order insufficient_cash tracks per-symbol without global cash_block_active; smaller BUY clears it
    broker.balance_raises = False
    broker.balance = BrokerAccountBalance(currency="USD", available_cash_usd=10_000.0, total_cash_usd=10_000.0)
    eng._live_balance_fail_until_mono = 0.0
    eng._emit_buy_cash_blocked_throttled("SMH", "test block", "insufficient_cash", required_net_usd=15_000.0)
    assert eng._cash_block_active is False
    assert "SMH" in eng._insufficient_buy_requirements
    eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=5, limit_price=100.0)
    )
    assert eng._cash_block_active is False
    assert "SMH" not in eng._insufficient_buy_requirements

    # R2 P3-2: Telegram expired BUY vs SELL titles
    buy_exp_msg = format_event_telegram_html(
        {"event": "compensation_expired", "item": {"action": "BUY", "symbol": "SMH", "resolution_note": "資金不足過期"}}
    )
    sell_exp_msg = format_event_telegram_html(
        {"event": "compensation_expired", "item": {"action": "SELL", "symbol": "SMH", "resolution_note": "未彈回目標價"}}
    )
    assert buy_exp_msg is not None and "開盤買進補償收盤過期" in buy_exp_msg
    assert sell_exp_msg is not None and "當日鎖價賣單收盤過期" in sell_exp_msg


# ---------------------------------------------------------------------------
# Phase 5 Round 3 Adversarial Hardening Tests (P1-1 through P3-2)
# ---------------------------------------------------------------------------


def test_r3_p1_1_friday_buy_weekend_and_holiday_settlement_guard(tmp_path: Path, monkeypatch):
    """R3 P1-1: Friday BUY with `settlements=[]` MUST stay protected past 48 clock hours on Sunday,
    Monday T+1, AND across 3-day NYSE holiday weekends (Memorial Day -> Tuesday T+1, Wednesday sync margin)!
    """
    from datetime import datetime, timezone
    import backend.engine.strategy_engine as se_mod

    # Part A: Regular weekend (Fri 2026-05-15 15:00 ET = 19:00 UTC -> settles Mon 2026-05-18)
    db, broker, fake_api, eng = _make_real_shioaji_engine(tmp_path / "wknd", local_cash=2_000.0, auto_sync=True)
    fake_api.balance_payload = {"currency": "USD", "acc_balance": 10_000.0}
    fake_api.settlements_payload = []
    db.record_order_fill(
        order_id="ord-fri-1",
        broker_order_id="brk-fri-1",
        symbol="SMH",
        action="BUY",
        delta_qty=80,
        cum_filled_qty=80,
        fill_price=100.0,
        notional_usd=8_000.0,
        fee_usd=0.0,
        created_at="2026-05-15T19:00:00+00:00",
    )

    # Sunday 2026-05-17 16:00 ET = 20:00 UTC (49 hours later — past old 48h clock window!)
    monkeypatch.setattr(se_mod, "_utc_now", lambda: datetime(2026, 5, 17, 20, 0, tzinfo=timezone.utc))
    recon_sun = eng.reconcile_positions()
    assert recon_sun["cash"]["auto_synced"] is False
    assert db.get_pools().broker_cash_usd == 2_000.0
    with pytest.raises(ValueError, match="本機買進成交尚未反映"):
        eng.apply_broker_cash_sync()
    with pytest.raises(ValueError, match="不足"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=80, limit_price=100.0)
        )

    # Monday 2026-05-18 10:00 ET = 14:00 UTC (T+1 settlement day, 67 hours later!)
    monkeypatch.setattr(se_mod, "_utc_now", lambda: datetime(2026, 5, 18, 14, 0, tzinfo=timezone.utc))
    recon_mon = eng.reconcile_positions()
    assert recon_mon["cash"]["auto_synced"] is False
    assert db.get_pools().broker_cash_usd == 2_000.0
    with pytest.raises(ValueError, match="本機買進成交尚未反映"):
        eng.apply_broker_cash_sync()
    g_mon = eng._evaluate_buy_cash_gate(8_000.0, force_refresh_broker=True)
    assert g_mon["allowed"] is False

    # Part B: Memorial Day holiday weekend (Fri 2026-05-22 15:00 ET -> Mon 2026-05-25 holiday -> settles Tue 2026-05-26)
    db2, broker2, fake_api2, eng2 = _make_real_shioaji_engine(tmp_path / "hol", local_cash=2_000.0, auto_sync=True)
    fake_api2.balance_payload = {"currency": "USD", "acc_balance": 10_000.0}
    fake_api2.settlements_payload = []
    db2.record_order_fill(
        order_id="ord-memday-fri",
        broker_order_id="brk-memday-fri",
        symbol="SMH",
        action="BUY",
        delta_qty=80,
        cum_filled_qty=80,
        fill_price=100.0,
        notional_usd=8_000.0,
        fee_usd=0.0,
        created_at="2026-05-22T19:00:00+00:00",
    )

    # Monday Memorial Day 2026-05-25 15:00 ET (72h) & Tuesday 2026-05-26 10:00 ET (91h, T+1) -> ALL protected!
    for ts in (
        datetime(2026, 5, 25, 19, 0, tzinfo=timezone.utc),
        datetime(2026, 5, 26, 14, 0, tzinfo=timezone.utc),
    ):
        monkeypatch.setattr(se_mod, "_utc_now", lambda t=ts: t)
        r = eng2.reconcile_positions()
        assert r["cash"]["auto_synced"] is False
        assert db2.get_pools().broker_cash_usd == 2_000.0
        with pytest.raises(ValueError, match="本機買進成交尚未反映"):
            eng2.apply_broker_cash_sync()
        g = eng2._evaluate_buy_cash_gate(8_000.0, force_refresh_broker=True)
        assert g["allowed"] is False

    # Wednesday 2026-05-27 10:00 ET (T+2 Taiwan posting margin): sync guards STILL refuse upward overwrite!
    monkeypatch.setattr(se_mod, "_utc_now", lambda: datetime(2026, 5, 27, 14, 0, tzinfo=timezone.utc))
    r_wed = eng2.reconcile_positions()
    assert r_wed["cash"]["auto_synced"] is False
    with pytest.raises(ValueError, match="本機買進成交尚未反映"):
        eng2.apply_broker_cash_sync()


def test_r3_p2_1_settled_buy_and_sell_no_false_block_and_withdrawal_triggers_mismatch(tmp_path: Path, monkeypatch):
    """R3 P2-1: Monday $3k BUY + $8k SELL settled by Wednesday open (within 48h clock window!):
    1) Settled $8k SELL MUST NOT grant stale credit making settled $3k BUY look unpaid -> $9k BUY passes!
    2) External $5k withdrawal after settlement MUST trigger `cash_mismatch` (NOT masked by settled sale!).
    """
    from datetime import datetime, timezone
    import backend.engine.strategy_engine as se_mod

    db, broker, eng = _make_strict_live_engine(
        tmp_path,
        {"SMH": 100.0, "NVDA": 100.0},
        local_cash=10_000.0,
        broker_avail=10_000.0,
        broker_total=10_000.0,
        block_mismatch=True,
    )
    # Monday 2026-05-11 15:00 ET (19:00 UTC): $3k BUY and $8k SELL filled (settled on Tue 2026-05-12)
    db.record_order_fill(
        order_id="ord-mon-buy",
        broker_order_id="brk-mon-buy",
        symbol="SMH",
        action="BUY",
        delta_qty=30,
        cum_filled_qty=30,
        fill_price=100.0,
        notional_usd=3_000.0,
        fee_usd=0.0,
        created_at="2026-05-11T19:00:00+00:00",
    )
    db.record_order_fill(
        order_id="ord-mon-sell",
        broker_order_id="brk-mon-sell",
        symbol="NVDA",
        action="SELL",
        delta_qty=80,
        cum_filled_qty=80,
        fill_price=100.0,
        notional_usd=8_000.0,
        fee_usd=0.0,
        created_at="2026-05-11T19:00:00+00:00",
    )

    # Wednesday 2026-05-13 09:30 ET (13:30 UTC — only 42.5h later!): both settled!
    monkeypatch.setattr(se_mod, "_utc_now", lambda: datetime(2026, 5, 13, 13, 30, tzinfo=timezone.utc))
    g_ok = eng._evaluate_buy_cash_gate(9_000.0, force_refresh_broker=True)
    assert g_ok["allowed"] is True
    assert g_ok["effective_free_cash_usd"] == 10_000.0

    # Also verify Tuesday 2026-05-12 10:00 ET once settled into cash: NO stale sell credit -> $9k BUY passes!
    monkeypatch.setattr(se_mod, "_utc_now", lambda: datetime(2026, 5, 12, 14, 0, tzinfo=timezone.utc))
    g_tue = eng._evaluate_buy_cash_gate(9_000.0, force_refresh_broker=True)
    assert g_tue["allowed"] is True
    assert g_tue["effective_free_cash_usd"] == 10_000.0

    # External $5,000 withdrawal at broker ($10k -> $5k) -> MUST trigger cash_mismatch on BOTH Tue & Wed!
    broker.balance = BrokerAccountBalance(currency="USD", available_cash_usd=5_000.0, total_cash_usd=5_000.0)
    for ts in (
        datetime(2026, 5, 12, 14, 0, tzinfo=timezone.utc),
        datetime(2026, 5, 13, 13, 30, tzinfo=timezone.utc),
    ):
        monkeypatch.setattr(se_mod, "_utc_now", lambda t=ts: t)
        g_wd = eng._evaluate_buy_cash_gate(100.0, force_refresh_broker=True)
        assert g_wd["allowed"] is False
        assert g_wd["block_code"] == "cash_mismatch"


def test_r3_p2_2_db_error_reading_order_fills_fails_closed_everywhere(tmp_path: Path, monkeypatch):
    """R3 P2-2: A SQLite error reading `order_fills` MUST fail closed in the buy cash gate,
    auto-sync reconciliation, manual `apply_broker_cash_sync`, AND dashboard snapshot!
    """
    import sqlite3

    db, broker, fake_api, eng = _make_real_shioaji_engine(tmp_path, local_cash=2_000.0, auto_sync=True)
    fake_api.balance_payload = {"currency": "USD", "available_balance": 10_000.0, "total_balance": 10_000.0}
    fake_api.settlements_payload = []

    def _boom(_since_iso: str):
        raise sqlite3.OperationalError("database is locked")

    monkeypatch.setattr(db, "list_recent_order_fills", _boom)

    # 1) Buy cash gate fails closed with `balance_unavailable`
    gate = eng._evaluate_buy_cash_gate(1_000.0, force_refresh_broker=True)
    assert gate["allowed"] is False
    assert gate["block_code"] == "balance_unavailable"
    assert gate["effective_free_cash_usd"] == 0.0

    # 2) Direct spot BUY is blocked with ZERO broker orders placed
    with pytest.raises(ValueError, match="無法讀取近期成交明細"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=10, limit_price=100.0)
        )
    assert len(fake_api.placed_orders) == 0

    # 3) Auto-sync in reconcile_positions refuses overwrite ($2k stays $2k)
    recon = eng.reconcile_positions()
    assert recon["cash"]["auto_synced"] is False
    assert db.get_pools().broker_cash_usd == 2_000.0

    # 4) Manual upward cash sync refuses with ValueError
    with pytest.raises(ValueError, match="無法讀取近期成交明細"):
        eng.apply_broker_cash_sync()
    assert db.get_pools().broker_cash_usd == 2_000.0

    # 5) Dashboard snapshot does not crash and conservatively shows $0.00 effective free cash
    snap = eng.get_dashboard_snapshot()
    assert snap["anti_default_guard"]["effective_free_cash_usd"] == 0.0


def test_r3_p2_3_unaffordable_deferred_comp_releases_reservation_for_affordable_buys(tmp_path: Path):
    """R3 P2-3: Cash=$5k with unaffordable deferred comp A ($6k), affordable comp B ($1k), and
    affordable bot BUY ($1.5k): A sets `cash_deferred=True` and stops reserving cash so B AND the bot
    BOTH execute immediately; once funds arrive, A still executes through the full hard gate!
    """
    db, broker, eng = _make_strict_live_engine(
        tmp_path,
        {"SMH": 100.0, "NVDA": 100.0, "AVGO": 100.0},
        local_cash=5_000.0,
        broker_avail=5_000.0,
        broker_total=5_000.0,
    )
    comp_a = QueuedCompensationOrder(
        id="comp-unaff-a",
        source="spot",
        bot_id=None,
        bot_name="手動現股交易",
        symbol="SMH",
        action="BUY",
        order_type="LMT",
        leg_type="spot",
        leg_index=0,
        quantity=60,
        budget_cap_usd=6_004.80,
        original_trigger_price=100.0,
        max_chase_pct=5.0,
        slippage_limit_pct=0.0,
        tif="DAY",
        execution_mode="full_auto",
        reason="Unaffordable $6k BUY",
        queued_session="after_hours",
        scheduled_open_tw="22:32",
        created_at="2026-12-04T01:00:00+00:00",
    )
    comp_b = comp_a.model_copy(
        update={
            "id": "comp-aff-b",
            "symbol": "NVDA",
            "quantity": 10,
            "budget_cap_usd": 1_000.80,
            "reason": "Affordable $1k BUY",
            "created_at": "2026-12-04T01:01:00+00:00",
        }
    )
    db.save_compensation_order(comp_a)
    db.save_compensation_order(comp_b)

    bot = eng.create_bot(
        CreateBotRequest(
            symbol="AVGO",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=1_500.0,
            tranche_weights=[100],
            buy_drops_pct=[0],
            immediate_first_tranche=False,
        )
    )

    # First compensation tick: A is deferred (`cash_deferred=True`), B executes IMMEDIATELY on the same tick!
    eng.process_compensation_queue(force_simulate_open=True)
    ca_after = db.get_compensation_order("comp-unaff-a")
    cb_after = db.get_compensation_order("comp-aff-b")
    assert ca_after is not None and ca_after.status == "queued" and ca_after.cash_deferred is True
    assert cb_after is not None and cb_after.status == "executed" and cb_after.cash_deferred is False

    # Bot BUY ($1,500) executes IMMEDIATELY despite A still queued (A no longer reserves $6k!)
    bot_res = eng._execute_buy(bot, bot.tranches[0], 15, 100.0, "affordable bot buy")
    assert bot_res["event"] == "order_submitted"
    assert [o.symbol for o in broker.placed_orders] == ["NVDA", "AVGO"]

    # After depositing $7,000, A auto-executes on next compensation tick and clears `cash_deferred`!
    pools = db.get_pools()
    pools.broker_cash_usd = 12_000.0
    db.save_pools(pools)
    broker.balance = BrokerAccountBalance(currency="USD", available_cash_usd=12_000.0, total_cash_usd=12_000.0)
    eng._invalidate_live_balance_cache()
    eng.process_compensation_queue(force_simulate_open=True)
    ca_final = db.get_compensation_order("comp-unaff-a")
    assert ca_final is not None and ca_final.status == "executed" and ca_final.cash_deferred is False


def test_r3_p2_4_p3_1_p3_2_unverified_fail_cache_dashboard_parity_and_expiry_recovery(tmp_path: Path):
    """1) R3 P2-4: `settlements()` timeout reports `cash.status == 'unverified'` (NOT false mismatch!) and
       engages 10s negative failure cache so 3 bots at trigger call `get_account_balance()` ONLY ONCE per tick!
    2) R3 P3-1: `get_dashboard_snapshot()` effective free cash matches `_evaluate_buy_cash_gate()` after an
       unposted BUY fill (both subtract `local_unposted_payable`, NEVER showing inflated $10,000!).
    3) R3 P3-2: `get_dashboard_snapshot()` is 100% read-only on expired blocks; `_prune_expired_blocked_requirements()`
       emits `buy_cash_recovered` when expiring the last blocked requirement!
    """
    # 1) R3 P2-4: settlements() timeout + $8k unsettled sale + 3 bots at trigger
    db, broker, fake_api, eng = _make_real_shioaji_engine(tmp_path / "p2_4", local_cash=18_000.0)
    fake_api.balance_payload = {"currency": "USD", "available_balance": 10_000.0, "total_balance": 10_000.0}
    fake_api.settlements_exc = TimeoutError("settlements RPC timeout")
    notifs: list[dict[str, Any]] = []
    eng.on_notify_events = lambda evs: notifs.extend(evs)

    # Reconcile MUST report `unverified` (NOT `mismatch`!), zero `account_mismatch`, no active deficit lock!
    recon = eng.reconcile_positions()
    assert recon["positions_verified"] is True
    assert recon["status"] == "unverified"
    assert recon["cash"]["status"] == "unverified"
    assert eng._has_active_cash_deficit_mismatch() is False

    # Create 3 full-auto bots all at trigger price
    for sym in ("SMH", "NVDA", "AVGO"):
        eng.create_bot(
            CreateBotRequest(
                symbol=sym,
                strategy_type="wide_grid",
                execution_mode="full_auto",
                anchor_mode="deep_dip",
                budget_usd=1_000.0,
                tranche_weights=[100],
                buy_drops_pct=[0],
                immediate_first_tranche=False,
            )
        )
    # Clear fail cache to simulate fresh tick, then evaluate all 3 bots -> MUST query broker ONLY ONCE!
    eng._invalidate_live_balance_cache()
    calls_before = fake_api.balance_calls
    eng.evaluate_all_bots()
    assert fake_api.balance_calls - calls_before == 1
    assert len(fake_api.placed_orders) == 0
    assert all(b.consecutive_rejects == 0 and not b.is_paused for b in db.list_bots())

    # 2) R3 P3-1: Dashboard effective_free_cash_usd MUST match gate after an unposted BUY fill!
    db2, broker2, fake_api2, eng2 = _make_real_shioaji_engine(tmp_path / "p3_1", local_cash=20_000.0)
    fake_api2.balance_payload = {"currency": "USD", "available_balance": 10_000.0, "total_balance": 10_000.0}
    fake_api2.settlements_payload = [{"currency": "USD", "amount": 10_000.0}]
    res_fill = eng2.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=90, limit_price=100.0)
    )
    bid = res_fill["order"]["broker_order_id"]
    broker2.get_order_status = lambda oid: (  # type: ignore[method-assign]
        BrokerOrderUpdate(
            broker_order_id=bid,
            symbol="SMH",
            action="BUY",
            status="filled",
            order_qty=90,
            filled_qty=90,
            avg_fill_price=100.0,
            message="filled",
        )
        if oid == bid
        else None
    )
    eng2.sync_broker_orders()
    gate_val = eng2._evaluate_buy_cash_gate(100.0, force_refresh_broker=True)["effective_free_cash_usd"]
    snap_val = eng2.get_dashboard_snapshot()["anti_default_guard"]["effective_free_cash_usd"]
    assert abs(gate_val - snap_val) < 0.01
    assert snap_val < 1_000.0  # ~$992.80, NOT $10,000!

    # 3) R3 P3-2 / R4 P3-1: Dashboard is read-only on expired blocks; engine pruning emits neutral
    # `buy_cash_block_expired` (NOT misleading `buy_cash_recovered`!)
    notifs2: list[dict[str, Any]] = []
    eng2.on_notify_events = lambda evs: notifs2.extend(evs)
    with eng2._bal_cache_lock:
        eng2._blocked_buy_requirements = {"STALE": (50_000.0, "balance_unavailable", 0.0)}
        eng2._cash_block_active = True
        eng2._cash_block_alert_notified = True
        eng2._last_cash_block_reason = "stale block"
        eng2._last_cash_recovery_alert_mono = 0.0

    snap_ro = eng2.get_dashboard_snapshot()
    assert snap_ro["anti_default_guard"]["cash_block_active"] is False
    # Internal state MUST remain untouched by dashboard read!
    assert eng2._cash_block_active is True
    assert "STALE" in eng2._blocked_buy_requirements
    assert not any(e.get("event") in ("buy_cash_recovered", "buy_cash_block_expired") for e in notifs2)

    # Engine tick pruning clears active flag & emits neutral expiry (NEVER false recovery!)
    eng2._prune_expired_blocked_requirements(ttl_sec=120.0)
    assert eng2._cash_block_active is False
    assert eng2._blocked_buy_requirements == {}
    assert any(e.get("event") == "buy_cash_block_expired" for e in notifs2)
    assert not any(e.get("event") == "buy_cash_recovered" for e in notifs2)


# ---------------------------------------------------------------------------
# Phase 5 Round 4 Adversarial Hardening Tests (P2-1 through P3-3)
# ---------------------------------------------------------------------------


def test_r4_p2_1_non_strict_mode_keeps_confirmed_low_balance_when_settlements_fail(tmp_path: Path):
    """R4 P2-1: With `strict_live_balance_check=False`, broker confirms $2,000 against $10,000 local while
    `settlements()` times out. Two bots at trigger wanting $5,000 EACH on the same tick MUST BOTH be blocked
    with ONLY ONE broker balance call per 10s window (NEVER falling back to $10k local cash on Bot B!).
    """
    db, broker, fake_api, eng = _make_real_shioaji_engine(tmp_path, local_cash=10_000.0)
    s = db.get_settings()
    s.strict_live_balance_check = False
    s.block_buy_on_cash_mismatch = False
    db.save_settings(s)

    fake_api.balance_payload = {"currency": "USD", "available_balance": 2_000.0, "total_balance": 2_000.0}
    fake_api.settlements_exc = TimeoutError("settlements RPC timeout")

    for sym in ("SMH", "NVDA"):
        eng.create_bot(
            CreateBotRequest(
                symbol=sym,
                strategy_type="wide_grid",
                execution_mode="full_auto",
                anchor_mode="deep_dip",
                budget_usd=5_000.0,
                tranche_weights=[100],
                buy_drops_pct=[0],
                immediate_first_tranche=False,
            )
        )

    eng._invalidate_live_balance_cache()
    calls_before = fake_api.balance_calls
    eng.evaluate_all_bots()
    # Both bots MUST be blocked by confirmed $2,000 balance with ONLY 1 network call!
    assert fake_api.balance_calls - calls_before == 1
    assert len(fake_api.placed_orders) == 0

    # Dashboard snapshot in non-strict mode also reflects the confirmed $2,000 (NOT $10,000)!
    snap = eng.get_dashboard_snapshot()
    assert snap["anti_default_guard"]["effective_free_cash_usd"] == 2_000.0


def test_r4_p2_2_columbus_day_veterans_day_and_lunar_new_year_sync_margin(tmp_path: Path, monkeypatch):
    """R4 P2-2:
    1) Friday BUY before Columbus Day (Fri 2026-10-09 -> settles Tue 2026-10-13, skipping Mon Oct 12 bank holiday)
       and Tuesday BUY before Veterans Day (Tue 2026-11-10 -> settles Thu 2026-11-12) stay protected in gate & sync.
    2) A BUY before a week-long Taiwan Lunar New Year closure stays protected in BOTH auto-sync and manual sync!
    """
    from datetime import datetime, timezone
    import backend.engine.strategy_engine as se_mod

    # 1) Columbus Day: Fri 2026-10-09 15:00 ET BUY ($8,000) -> settles Tue 2026-10-13
    db, broker, fake_api, eng = _make_real_shioaji_engine(tmp_path / "columbus", local_cash=2_000.0, auto_sync=True)
    fake_api.balance_payload = {"currency": "USD", "acc_balance": 10_000.0}
    fake_api.settlements_payload = []
    db.record_order_fill(
        order_id="ord-columbus-fri",
        broker_order_id="brk-columbus-fri",
        symbol="SMH",
        action="BUY",
        delta_qty=80,
        cum_filled_qty=80,
        fill_price=100.0,
        notional_usd=8_000.0,
        fee_usd=0.0,
        created_at="2026-10-09T19:00:00+00:00",
    )
    # Mon Oct 12 (Columbus Day, NYSE open!) AND Tue Oct 13 (actual T+1 settlement day!): gate & sync MUST protect!
    for ts in (
        datetime(2026, 10, 12, 14, 0, tzinfo=timezone.utc),
        datetime(2026, 10, 13, 14, 0, tzinfo=timezone.utc),
    ):
        monkeypatch.setattr(se_mod, "_utc_now", lambda t=ts: t)
        g = eng._evaluate_buy_cash_gate(8_000.0, force_refresh_broker=True)
        assert g["allowed"] is False
        r = eng.reconcile_positions()
        assert r["cash"]["auto_synced"] is False
        assert db.get_pools().broker_cash_usd == 2_000.0
        with pytest.raises(ValueError, match="本機買進成交尚未反映"):
            eng.apply_broker_cash_sync()

    # 2) Veterans Day: Tue 2026-11-10 15:00 ET BUY ($8,000) -> skips Wed Nov 11 -> settles Thu 2026-11-12
    db_v, _, fake_api_v, eng_v = _make_real_shioaji_engine(tmp_path / "veterans", local_cash=2_000.0, auto_sync=True)
    fake_api_v.balance_payload = {"currency": "USD", "acc_balance": 10_000.0}
    fake_api_v.settlements_payload = []
    db_v.record_order_fill(
        order_id="ord-vet-tue",
        broker_order_id="brk-vet-tue",
        symbol="SMH",
        action="BUY",
        delta_qty=80,
        cum_filled_qty=80,
        fill_price=100.0,
        notional_usd=8_000.0,
        fee_usd=0.0,
        created_at="2026-11-10T20:00:00+00:00",
    )
    monkeypatch.setattr(se_mod, "_utc_now", lambda: datetime(2026, 11, 12, 15, 0, tzinfo=timezone.utc))
    assert eng_v._evaluate_buy_cash_gate(8_000.0, force_refresh_broker=True)["allowed"] is False

    # 3) Taiwan Lunar New Year week-long bank closure: Fri 2026-02-13 BUY, reconciled 7 & 9 calendar days later!
    db_lny, _, fake_api_lny, eng_lny = _make_real_shioaji_engine(tmp_path / "lny", local_cash=2_000.0, auto_sync=True)
    fake_api_lny.balance_payload = {"currency": "USD", "acc_balance": 10_000.0}
    fake_api_lny.settlements_payload = []
    db_lny.record_order_fill(
        order_id="ord-lny-fri",
        broker_order_id="brk-lny-fri",
        symbol="SMH",
        action="BUY",
        delta_qty=80,
        cum_filled_qty=80,
        fill_price=100.0,
        notional_usd=8_000.0,
        fee_usd=0.0,
        created_at="2026-02-13T20:00:00+00:00",
    )
    for ts in (
        datetime(2026, 2, 20, 15, 0, tzinfo=timezone.utc),  # 7 calendar days later (NYSE open, TW closed)
        datetime(2026, 2, 22, 15, 0, tzinfo=timezone.utc),  # 9 calendar days later (end of LNY break)
    ):
        monkeypatch.setattr(se_mod, "_utc_now", lambda t=ts: t)
        r_lny = eng_lny.reconcile_positions()
        assert r_lny["cash"]["auto_synced"] is False
        assert db_lny.get_pools().broker_cash_usd == 2_000.0
        with pytest.raises(ValueError, match="本機買進成交尚未反映"):
            eng_lny.apply_broker_cash_sync()


def test_r4_p3_1_expired_block_during_api_outage_sends_neutral_expiry_never_recovery(tmp_path: Path):
    """R4 P3-1: When a block expires after 120s while the balance API is STILL down, NEVER send
    `buy_cash_recovered` and NEVER clear the block throttle (preventing block/expire ping-pong)!
    """
    db, broker, eng = _make_strict_live_engine(
        tmp_path,
        {"SMH": 100.0},
        local_cash=10_000.0,
        broker_avail=10_000.0,
        broker_total=10_000.0,
    )
    notifs: list[dict[str, Any]] = []
    eng.on_notify_events = lambda evs: notifs.extend(evs)

    # Balance API is down -> first block sends alert and sets 600s throttle
    broker.balance_raises = True
    g1 = eng._evaluate_buy_cash_gate(1_000.0, symbol="SMH", notify_on_block=True)
    assert g1["allowed"] is False and g1["block_code"] == "balance_unavailable"
    assert sum(1 for e in notifs if e.get("event") == "buy_blocked_insufficient_cash") == 1

    # Simulate 125s passing with API still down -> expires cleanly with neutral event, NO recovery!
    with eng._bal_cache_lock:
        eng._blocked_buy_requirements["SMH"] = (1_000.0, "balance_unavailable", 0.0)
    eng._prune_expired_blocked_requirements(ttl_sec=120.0)
    assert eng._cash_block_active is False
    assert not any(e.get("event") == "buy_cash_recovered" for e in notifs)
    exp_evs = [e for e in notifs if e.get("event") == "buy_cash_block_expired"]
    assert len(exp_evs) == 1
    tg_html = format_event_telegram_html(exp_evs[0])
    assert tg_html is not None and "尚未重新確認" in tg_html and "已自動恢復" not in tg_html

    # Next dip while API still down MUST remain throttled (no repeat block or repeat expiry spam!)
    g2 = eng._evaluate_buy_cash_gate(1_000.0, symbol="SMH", notify_on_block=True)
    assert g2["allowed"] is False
    assert sum(1 for e in notifs if e.get("event") == "buy_blocked_insufficient_cash") == 1
    with eng._bal_cache_lock:
        eng._blocked_buy_requirements["SMH"] = (1_000.0, "balance_unavailable", 0.0)
    eng._prune_expired_blocked_requirements(ttl_sec=120.0)
    assert sum(1 for e in notifs if e.get("event") == "buy_cash_block_expired") == 1


def test_r4_p3_2_p3_3_unposted_sell_no_false_deficit_and_flapping_settlements_dedup(tmp_path: Path, monkeypatch):
    """1) R4 P3-2: Same-day unposted $8k SELL with `settlements=[]` MUST NOT report a false cash deficit
       or trigger `_has_active_cash_deficit_mismatch()` in `reconcile_positions()`.
    2) R4 P3-3: Flapping `cash.status == 'unverified'` during a holdings mismatch preserves the previous
       cash dedup key in `backend.main` so alerts do NOT repeat every minute.
    """
    from datetime import datetime, timezone
    import backend.engine.strategy_engine as se_mod

    # 1) R4 P3-2: Monday 15:00 ET $8,000 SELL fills (local=$18k, broker still $10k, settlements=[])
    db, broker, fake_api, eng = _make_real_shioaji_engine(tmp_path, local_cash=18_000.0, auto_sync=True)
    fake_api.balance_payload = {"currency": "USD", "available_balance": 10_000.0, "total_balance": 10_000.0}
    fake_api.settlements_payload = []
    db.record_order_fill(
        order_id="ord-unposted-sell",
        broker_order_id="brk-unposted-sell",
        symbol="NVDA",
        action="SELL",
        delta_qty=80,
        cum_filled_qty=80,
        fill_price=100.0,
        notional_usd=8_000.0,
        fee_usd=0.0,
        created_at="2026-05-11T19:00:00+00:00",
    )
    monkeypatch.setattr(se_mod, "_utc_now", lambda: datetime(2026, 5, 11, 20, 0, tzinfo=timezone.utc))

    recon = eng.reconcile_positions()
    assert recon["status"] == "matched"
    assert recon["cash"]["status"] == "matched"
    assert recon["cash"]["diff_usd"] == -8_000.0
    assert recon["cash"]["adjusted_diff_usd"] == 0.0
    assert recon["cash"]["auto_synced"] is False
    assert db.get_pools().broker_cash_usd == 18_000.0  # Unsettled sell NOT wiped out!
    assert eng._has_active_cash_deficit_mismatch() is False

    # 2) R4 P3-3: Verify real `backend.main._compute_reconcile_mismatch_sig()` stays stable when
    # `cash.status` flaps between matched (`-5.0`) and `unverified` (`0.0`) during a holdings mismatch!
    import backend.main as main_mod

    acct_test = "test_r4_p3_3_acct"
    main_mod._last_mismatch_cash_sig.pop(acct_test, None)
    mismatches = [{"symbol": "SMH", "local_shares": 10, "broker_shares": 8, "diff_shares": -2}]
    sig1 = main_mod._compute_reconcile_mismatch_sig(
        acct_test, {"mismatches": mismatches, "cash": {"status": "matched", "diff_usd": -5.0, "adjusted_diff_usd": -5.0}}
    )
    # Settlements fail (`unverified`, diff=0.0) -> MUST reuse `-5.0` so dedup key does NOT change!
    sig2 = main_mod._compute_reconcile_mismatch_sig(
        acct_test, {"mismatches": mismatches, "cash": {"status": "unverified", "diff_usd": 0.0, "adjusted_diff_usd": 0.0}}
    )
    # Settlements recover (`matched`, diff=-5.0) -> STILL identical dedup key!
    sig3 = main_mod._compute_reconcile_mismatch_sig(
        acct_test, {"mismatches": mismatches, "cash": {"status": "matched", "diff_usd": -5.0, "adjusted_diff_usd": -5.0}}
    )
    main_mod._last_mismatch_cash_sig.pop(acct_test, None)
    assert sig1 == sig2 == sig3


def test_r5_p3_reconciliation_summary_and_telegram_show_adjusted_diff_usd(tmp_path: Path, monkeypatch):
    """R5 P3: With a genuine $5 drift PLUS an unposted $8,000 SELL (raw diff = -$8,005, adjusted = -$5),
    reconciliation `message`, `cash.message`, AND Telegram alert HTML MUST ALL show `-5.00` (NOT `-8,005.00`)!
    """
    from datetime import datetime, timezone
    import backend.engine.strategy_engine as se_mod
    import backend.main as main_mod

    db, broker, fake_api, eng = _make_real_shioaji_engine(tmp_path, local_cash=18_005.0, auto_sync=False)
    fake_api.balance_payload = {"currency": "USD", "available_balance": 10_000.0, "total_balance": 10_000.0}
    fake_api.settlements_payload = []
    db.record_order_fill(
        order_id="ord-r5-sell",
        broker_order_id="brk-r5-sell",
        symbol="NVDA",
        action="SELL",
        delta_qty=80,
        cum_filled_qty=80,
        fill_price=100.0,
        notional_usd=8_000.0,
        fee_usd=0.0,
        created_at="2026-05-11T19:00:00+00:00",
    )
    monkeypatch.setattr(se_mod, "_utc_now", lambda: datetime(2026, 5, 11, 20, 0, tzinfo=timezone.utc))

    recon = eng.reconcile_positions()
    assert recon["status"] == "mismatch"
    assert recon["cash"]["status"] == "mismatch"
    assert recon["cash"]["diff_usd"] == -8_005.0
    assert recon["cash"]["adjusted_diff_usd"] == -5.0
    assert "-5.00" in recon["message"]
    assert "-8,005.00" not in recon["message"]
    assert "-5.00" in recon["cash"]["message"]
    assert "-8,005.00" not in recon["cash"]["message"]

    tg_html = main_mod._format_reconcile_mismatch_telegram_html("shioaji_live", "永豐實盤", recon)
    assert "-5.00" in tg_html
    assert "-8,005.00" not in tg_html


def test_p1_f_recovered_low_balance_clears_global_block_and_demotes_large_order(tmp_path: Path):
    """P1-F: After BalanceUnavailable ($5k demand), recovering with $2k effective free cash MUST
    clear global `cash_block_active=False` and demote SMH $5k into non-blocking `cash_insufficient_orders`.
    """
    db, broker, fake_api, eng = _make_real_shioaji_engine(tmp_path, local_cash=10_000.0, auto_sync=False)
    fake_api.balance_exc = RuntimeError("timeout")
    g_outage = eng._evaluate_buy_cash_gate(5_000.0, symbol="SMH", notify_on_block=True)
    assert g_outage["allowed"] is False and g_outage["block_code"] == "balance_unavailable"
    snap1 = eng.get_dashboard_snapshot()
    assert snap1["anti_default_guard"]["cash_block_active"] is True
    assert snap1["anti_default_guard"]["effective_free_cash_usd"] == 0.0

    # Broker recovers with $2k available ($10k total); $5k buy still cannot afford, yet $2k is live & spendable!
    fake_api.balance_exc = None
    fake_api.balance_payload = {"currency": "USD", "available_balance": 2_000.0, "total_balance": 10_000.0}
    fake_api.settlements_payload = []
    eng._invalidate_live_balance_cache()
    eng._check_cash_block_recovery_after_pool_change()

    snap2 = eng.get_dashboard_snapshot()
    assert snap2["anti_default_guard"]["cash_block_active"] is False
    assert snap2["anti_default_guard"]["effective_free_cash_usd"] == 2_000.0
    insuff = snap2["anti_default_guard"]["cash_insufficient_orders"]
    assert len(insuff) == 1 and insuff[0]["symbol"] == "SMH"
    g_small = eng._evaluate_buy_cash_gate(500.0, symbol="QQQ")
    assert g_small["allowed"] is True


def test_h03_direct_retry_demotes_global_block_without_recovery_helper(tmp_path: Path):
    """H-03: Direct BUY evaluation hitting InsufficientCash after broker balance recovers to $2k
    MUST clear prior global cash_block_active=True without waiting for _check_cash_block_recovery_after_pool_change.
    """
    db, broker, fake_api, eng = _make_real_shioaji_engine(tmp_path, local_cash=10_000.0, auto_sync=False)
    fake_api.balance_exc = RuntimeError("timeout")
    g_outage = eng._evaluate_buy_cash_gate(5_000.0, symbol="SMH", notify_on_block=True)
    assert g_outage["allowed"] is False and g_outage["block_code"] == "balance_unavailable"
    assert eng.get_dashboard_snapshot()["anti_default_guard"]["cash_block_active"] is True

    fake_api.balance_exc = None
    fake_api.balance_payload = {"currency": "USD", "available_balance": 2_000.0, "total_balance": 10_000.0}
    fake_api.settlements_payload = []
    eng._invalidate_live_balance_cache()

    g_retry = eng._evaluate_buy_cash_gate(5_000.0, symbol="SMH", notify_on_block=True)
    assert g_retry["allowed"] is False and g_retry["block_code"] == "insufficient_cash"
    snap = eng.get_dashboard_snapshot()
    assert snap["anti_default_guard"]["cash_block_active"] is False
    assert snap["anti_default_guard"]["effective_free_cash_usd"] == 2_000.0
    insuff = snap["anti_default_guard"]["cash_insufficient_orders"]
    assert len(insuff) == 1 and insuff[0]["symbol"] == "SMH"
    assert eng._evaluate_buy_cash_gate(500.0, symbol="QQQ")["allowed"] is True
