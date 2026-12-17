"""Comprehensive tests for Self-Made Custom Thematic ETFs (US Bipartisan Consensus Themes)."""

from __future__ import annotations

import threading
import time
import uuid
from pathlib import Path
from typing import Any

import pytest
from fastapi.testclient import TestClient

from backend import main as main_mod
from backend.tests.live_identity import SyntheticBrokerAdapter
from backend.brokers.base import (
    BrokerAccountBalance,
    BrokerConnectionStatus,
    BrokerOrderRequest,
    BrokerOrderResult,
    BrokerOrderUpdate,
    BrokerPosition,
)
from backend.brokers.paper import MarketDataProvider, PaperBroker
from backend.database import Database
from backend.engine.account_manager import AccountManager
from backend.engine.etf_themes import BIPARTISAN_ETF_THEMES
from backend.engine.strategy_engine import (
    StrategyEngine,
    run_with_mutation_context,
)
from backend.models import (
    CreateCustomETFRequest,
    CustomETFConstituentInput,
    KBar,
    OrderRecord,
    Quote,
    TradeCustomETFRequest,
    UpdateCustomETFRequest,
)
from backend.notifier import format_event_telegram_html


class FakeLiveAsyncBroker(SyntheticBrokerAdapter):
    """Deterministic non-paper async broker for testing Custom ETF live fills, unknown outcomes, and reconciliation."""

    broker_type = "shioaji_live"

    def __init__(
        self,
        quotes: dict[str, float],
        *,
        default_timestamp: str = "2026-12-03T20:00:00+00:00",
        timestamps: dict[str, str] | None = None,
        stale_map: dict[str, bool] | None = None,
    ) -> None:
        self._quotes = dict(quotes)
        self.default_timestamp = default_timestamp
        self._timestamps: dict[str, str] = dict(timestamps or {})
        self._stale: dict[str, bool] = dict(stale_map or {})
        self.healthy = True
        self.submitted_orders: list[tuple[str, BrokerOrderRequest]] = []
        self.statuses: dict[str, BrokerOrderUpdate] = {}
        self.positions: dict[str, BrokerPosition] = {}
        self.cash_balance = 50_000.0
        self.on_place: Any = None
        self.cancelled_ids: list[str] = []

    def connect(self) -> BrokerConnectionStatus:
        return self.get_status()

    def disconnect(self) -> None:
        self.healthy = False

    def get_status(self) -> BrokerConnectionStatus:
        return BrokerConnectionStatus(
            broker_type="shioaji_live",
            connected=self.healthy,
            account_id="H-LIVE-TEST",
            mode_label="永豐實盤測試",
            shioaji_installed=True,
            supports_us_subbrokerage=True,
            degraded=not self.healthy,
            message="OK" if self.healthy else "DISCONNECTED",
        )

    def is_healthy(self) -> bool:
        return self.healthy

    def get_quote(self, symbol: str) -> Quote:
        sym = symbol.upper().strip()
        p = self._quotes.get(sym, 0.0)
        return Quote(
            symbol=sym,
            price=p,
            prev_close=p,
            change_pct=0.0,
            high_52w=p * 1.1 if p > 0 else 0.0,
            low_52w=p * 0.9 if p > 0 else 0.0,
            drawdown_pct=0.0,
            timestamp=self._timestamps.get(sym, self.default_timestamp),
            source="shioaji_us" if p > 0 else "fallback",
            is_override=False,
            is_stale=bool(self._stale.get(sym, False)),
        )

    def get_kbars(self, symbol: str, days: int = 120) -> list[KBar]:
        return []

    def place_order(self, req: BrokerOrderRequest) -> BrokerOrderResult:
        if self.on_place is not None:
            res = self.on_place(req)
            if res is not None:
                return res
        bid = f"SJ-{len(self.submitted_orders) + 1:04d}"
        self.submitted_orders.append((bid, req))
        self.statuses[bid] = BrokerOrderUpdate(
            account_identity=self.order_account_identity(),
            broker_order_id=bid,
            symbol=req.symbol,
            action=req.action,
            status="submitted",
            order_qty=req.quantity,
            filled_qty=0,
            avg_fill_price=None,
            limit_price=req.limit_price,
            message="Accepted by exchange",
        )
        return BrokerOrderResult(
            broker_order_id=bid,
            status="submitted",
            fill_price=None,
            notional_usd=0.0,
            fee_usd=0.0,
            message="Accepted by exchange",
        )

    def cancel_order(self, broker_order_id: str) -> tuple[bool, str]:
        self.cancelled_ids.append(broker_order_id)
        if broker_order_id in self.statuses:
            cancelled = self.statuses[broker_order_id]
            cancelled.status, cancelled.cancel_quantity = "cancelled", cancelled.order_qty - cancelled.filled_qty
        return True, "Cancelled"

    def get_order_status(self, broker_order_id: str) -> BrokerOrderUpdate | None:
        return self.statuses.get(broker_order_id)

    def list_positions(self) -> list[BrokerPosition]:
        return list(self.positions.values())

    def get_account_balance(self) -> BrokerAccountBalance:
        return BrokerAccountBalance(
            currency="USD",
            available_cash_usd=self.cash_balance,
            total_cash_usd=self.cash_balance,
            message="OK",
        )


def _make_paper_engine(tmp_path: Path, cash: float = 50_000.0) -> StrategyEngine:
    db = Database(db_path=tmp_path / "grid_trader.db", fixed_mode="paper")
    pools = db.get_pools()
    pools.broker_cash_usd = cash
    db.save_pools(pools)
    md = MarketDataProvider(enable_live_yahoo=False, allow_overrides=True)
    return StrategyEngine(db, md)


def _make_live_engine(
    tmp_path: Path, quotes: dict[str, float], cash: float = 50_000.0
) -> tuple[StrategyEngine, FakeLiveAsyncBroker]:
    db = Database(db_path=tmp_path / "grid_trader.db", fixed_mode="shioaji_live")
    pools = db.get_pools()
    pools.broker_cash_usd = cash
    db.save_pools(pools)
    md = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    eng = StrategyEngine(db, md, auto_connect=False)
    broker = FakeLiveAsyncBroker(quotes)
    broker.cash_balance = cash
    broker.attach(eng)
    # Bypass RTH clock check so tests run deterministically 24/7
    eng._must_queue_for_rth = lambda session=None: False  # type: ignore[method-assign]
    return eng, broker


def _chips_create_req(ticker: str = "USCHIPS") -> CreateCustomETFRequest:
    return CreateCustomETFRequest(
        ticker=ticker,
        name="美國晶片自主核心 ETF",
        theme_id="bipartisan_chips",
        slippage_limit_pct=0.5,
        constituents=[
            CustomETFConstituentInput(symbol="NVDA", name_zh="輝達", target_weight_pct=30.0),
            CustomETFConstituentInput(symbol="AVGO", name_zh="博通", target_weight_pct=25.0),
            CustomETFConstituentInput(symbol="TSM", name_zh="台積電 ADR", target_weight_pct=25.0),
            CustomETFConstituentInput(symbol="TXN", name_zh="德州儀器", target_weight_pct=20.0),
        ],
    )


def test_bipartisan_themes_catalog_validity(tmp_path: Path) -> None:
    assert len(BIPARTISAN_ETF_THEMES) >= 6
    for th in BIPARTISAN_ETF_THEMES:
        assert len(th["constituents"]) >= 5
        total_w = sum(c["target_weight_pct"] for c in th["constituents"])
        assert abs(total_w - 100.0) <= 0.01
        syms = [c["symbol"] for c in th["constituents"]]
        assert len(syms) == len(set(syms))

    eng = _make_paper_engine(tmp_path)
    enriched = eng.get_bipartisan_etf_themes()
    assert len(enriched) == len(BIPARTISAN_ETF_THEMES)
    for item in enriched:
        assert item["id"]
        assert item["suggested_ticker"]
        assert "day_change_pct" in item
        for c in item["constituents"]:
            assert c["current_price"] > 0


def test_custom_etf_create_buy_sell_rebalance_paper_accounting(tmp_path: Path) -> None:
    eng = _make_paper_engine(tmp_path, cash=30_000.0)
    # Pin deterministic prices
    eng.market_data.set_override("NVDA", 120.0)
    eng.market_data.set_override("AVGO", 180.0)
    eng.market_data.set_override("TSM", 180.0)
    eng.market_data.set_override("TXN", 200.0)

    etf = eng.create_custom_etf(_chips_create_req(), idempotency_key="create-etf-0001")
    assert etf["ticker"] == "USCHIPS"
    assert etf["virtual_nav"] == 100.0

    # Duplicate idempotency key replays same ETF
    etf_replay = eng.create_custom_etf(_chips_create_req(), idempotency_key="create-etf-0001")
    assert etf_replay["id"] == etf["id"]

    # Duplicate ticker with new key fails
    with pytest.raises(ValueError, match="已存在代號"):
        eng.create_custom_etf(_chips_create_req(), idempotency_key="create-etf-0002")

    # BUY $10,000 basket
    buy_req = TradeCustomETFRequest(action="BUY", budget_usd=10_000.0, tif="DAY")
    preview = eng.preview_custom_etf_trade(etf["id"], buy_req)
    assert preview["sufficient_funds"] is True
    assert preview["executable_legs_count"] == 4
    assert preview["total_buy_net_usd"] <= 10_000.01

    res = eng.trade_custom_etf(etf["id"], buy_req, idempotency_key="buy-etf-0001")
    assert res["filled_count"] == 4
    assert res["unknown"] is False
    # Exact cash conservation check
    spent = round(30_000.0 - res["broker_cash_usd"], 2)
    leg_net_sum = round(
        sum(
            float(lg["order"]["notional_usd"]) + float(lg["order"]["fee_usd"])
            for lg in res["legs"]
        ),
        2,
    )
    assert abs(spent - leg_net_sum) <= 0.05

    # Dashboard snapshot includes custom_etfs & adds MV to total_holdings_value_usd
    snap = eng.get_dashboard_snapshot()
    assert snap["summary"]["custom_etfs_count"] == 1
    assert snap["summary"]["custom_etfs_market_value_usd"] > 9_000.0
    assert snap["summary"]["total_holdings_value_usd"] >= snap["summary"]["custom_etfs_market_value_usd"]
    assert len(snap["custom_etfs"]) == 1

    # Cannot remove held constituent during update
    with pytest.raises(ValueError, match="尚持有"):
        eng.update_custom_etf(
            etf["id"],
            UpdateCustomETFRequest(
                constituents=[
                    CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
                    CustomETFConstituentInput(symbol="TSM", target_weight_pct=50.0),
                ]
            ),
        )

    # Simulate NVDA doubling to trigger drift -> REBALANCE sells NVDA first, buys others!
    eng.market_data.set_override("NVDA", 240.0)
    reb_req = TradeCustomETFRequest(action="REBALANCE", tif="DAY")
    reb_prev = eng.preview_custom_etf_trade(etf["id"], reb_req)
    sell_legs = [lg for lg in reb_prev["legs"] if lg["action"] == "SELL" and lg["planned_shares"] > 0]
    buy_legs = [lg for lg in reb_prev["legs"] if lg["action"] == "BUY" and lg["planned_shares"] > 0]
    assert any(lg["symbol"] == "NVDA" for lg in sell_legs)
    assert len(buy_legs) >= 1
    # Verify SELL legs come BEFORE BUY legs in execution order
    first_buy_idx = next(i for i, lg in enumerate(reb_prev["legs"]) if lg["action"] == "BUY")
    last_sell_idx = max(i for i, lg in enumerate(reb_prev["legs"]) if lg["action"] == "SELL")
    assert last_sell_idx < first_buy_idx

    reb_res = eng.trade_custom_etf(etf["id"], reb_req, idempotency_key="reb-etf-0001")
    assert reb_res["filled_count"] >= 2
    assert reb_res["etf"]["realized_pnl_usd"] > 0  # NVDA doubled before rebalance sell!

    # SELL 100% liquidates everything and logs CashflowEntry rows
    cash_before_sell = eng.db.get_pools().broker_cash_usd
    sell_res = eng.trade_custom_etf(
        etf["id"],
        TradeCustomETFRequest(action="SELL", sell_ratio_pct=100.0, tif="DAY"),
        idempotency_key="sell-etf-0001",
    )
    assert sell_res["filled_count"] == 4
    assert all(c["shares"] == 0 for c in sell_res["etf"]["constituents"])
    assert eng.db.get_pools().broker_cash_usd > cash_before_sell
    ledger = eng.db.list_ledger()
    assert any("USCHIPS" in e.bot_name for e in ledger)


def test_buy_budget_trimming_across_sinopac_50k_fee_cap(tmp_path: Path) -> None:
    eng = _make_paper_engine(tmp_path, cash=100_000.0)
    eng.market_data.set_override("NVDA", 100.0)
    eng.market_data.set_override("AVGO", 100.0)
    etf = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="CAPTEST",
            name="手續費門檻測試",
            slippage_limit_pct=0.0,
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="cap-create-0001",
    )
    # Seed $49,500 already traded this month so leg 2 crosses the $50k SinoPac promo cap!
    now = "2026-12-03T12:00:00+00:00"
    eng.db.save_order(
        OrderRecord(
            id="ord-vol-seed",
            broker_order_id="SEED-1",
            broker_type="paper",
            symbol="SMH",
            action="BUY",
            order_type="LMT",
            tif="DAY",
            quantity=200,
            filled_quantity=200,
            limit_price=247.5,
            fill_price=247.5,
            notional_usd=49_500.0,
            fee_usd=49.5,
            status="filled",
            created_at=now,
            updated_at=now,
        )
    )
    budget = 2_000.0
    prev = eng.preview_custom_etf_trade(
        etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=budget)
    )
    assert prev["total_buy_net_usd"] <= budget + 0.01
    assert prev["total_fees_usd"] > 0


def test_live_async_fills_rebalance_cash_guard_reconcile_and_manual_resolve_reverse(
    tmp_path: Path,
) -> None:
    quotes = {"NVDA": 120.0, "AVGO": 180.0, "TSM": 180.0, "TXN": 200.0}
    eng, broker = _make_live_engine(tmp_path, quotes, cash=12_000.0)
    etf = eng.create_custom_etf(_chips_create_req(), idempotency_key="live-create-001")

    # 1) Live BUY submits async LMT orders (does NOT credit shares immediately, DOES reserve cash!)
    res = eng.trade_custom_etf(
        etf["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=10_000.0, tif="DAY"),
        idempotency_key="live-buy-001",
    )
    assert res["filled_count"] == 0
    assert res["submitted_count"] == 4
    assert eng._get_free_broker_cash_usd() < 3_000.0
    assert all(c["shares"] == 0 for c in res["etf"]["constituents"])

    # Cannot delete ETF while open orders exist (cancel fails if order stays pending or needs_review)
    first_oid = res["legs"][0]["order"]["id"]
    first_bid = res["legs"][0]["order"]["broker_order_id"]

    # 2) Simulate partial fill then full fill across all 4 orders via broker sync
    for lg in res["legs"]:
        bid = lg["order"]["broker_order_id"]
        qty = lg["quantity"]
        sym = lg["symbol"]
        px = quotes[sym]
        # Partial fill first for NVDA
        if sym == "NVDA" and qty >= 2:
            broker.statuses[bid].status = "partially_filled"
            broker.statuses[bid].filled_qty = 1
            broker.statuses[bid].avg_fill_price = px
            eng.sync_broker_orders()
            mid_etf = eng.db.get_custom_etf(etf["id"])
            assert mid_etf is not None
            nvda_c = next(c for c in mid_etf.constituents if c.symbol == "NVDA")
            assert nvda_c.shares == 1
        # Complete fill
        broker.statuses[bid].status = "filled"
        broker.statuses[bid].filled_qty = qty
        broker.statuses[bid].avg_fill_price = px
        broker.positions[sym] = BrokerPosition(symbol=sym, quantity=qty, avg_price=px)

    eng.sync_broker_orders()
    filled_etf = eng.db.get_custom_etf(etf["id"])
    assert filled_etf is not None
    assert all(c.shares > 0 for c in filled_etf.constituents)

    # 3) Position & Cash reconciliation counts Custom ETF shares (ZERO false mismatch!)
    broker.cash_balance = eng.db.get_pools().broker_cash_usd
    recon = eng.reconcile_positions()
    assert recon["mismatches"] == []
    assert recon["status"] == "matched"

    # 4) Live REBALANCE MUST NOT count unsettled SELL proceeds toward BUY buying power!
    pools = eng.db.get_pools()
    pools.broker_cash_usd = 50.0  # Almost zero free cash!
    eng.db.save_pools(pools)
    broker._quotes["NVDA"] = 300.0  # Huge overweight -> wants to SELL NVDA and BUY others
    reb_prev = eng.preview_custom_etf_trade(
        etf["id"], TradeCustomETFRequest(action="REBALANCE", tif="DAY")
    )
    assert reb_prev["sufficient_funds"] is False
    with pytest.raises(ValueError, match="自由美元"):
        eng.trade_custom_etf(
            etf["id"],
            TradeCustomETFRequest(action="REBALANCE", tif="DAY"),
            idempotency_key="live-reb-nofunds",
        )

    # 5) Manual resolve (mark_filled) + reverse_manual_fill on an unknown Custom ETF order!
    pools = eng.db.get_pools()
    pools.broker_cash_usd = 10_000.0
    eng.db.save_pools(pools)
    broker._quotes["NVDA"] = 120.0
    nvda_before = next(c.shares for c in eng.db.get_custom_etf(etf["id"]).constituents if c.symbol == "NVDA")
    unk_ord = OrderRecord(
        id="ord-etf-unk",
        broker_order_id="",
        broker_type="shioaji_live",
        bot_id=etf["id"],
        bot_name="自組ETF USCHIPS",
        leg_type="custom_etf",
        leg_index=0,
        symbol="NVDA",
        action="BUY",
        order_type="LMT",
        tif="DAY",
        quantity=3,
        limit_price=120.0,
        notional_usd=360.0,
        fee_usd=0.36,
        status="unknown",
        note="timeout",
        created_at="2026-12-03T12:00:00+00:00",
        updated_at="2026-12-03T12:00:00+00:00",
    )
    eng.db.save_order(unk_ord)
    marked = eng.resolve_review_order(
        "ord-etf-unk",
        action="mark_filled",
        fill_price=120.0,
        filled_quantity=3,
        fee_usd=1.0,
        idempotency_key="resolve-etf-001",
    )
    nvda_after = next(c.shares for c in eng.db.get_custom_etf(etf["id"]).constituents if c.symbol == "NVDA")
    assert nvda_after == nvda_before + 3
    assert eng.db.get_pools().broker_cash_usd == pytest.approx(10_000.0 - 361.0, abs=0.05)

    # Reverse the manual fill -> restores exact shares & cash, returns order to needs_review!
    eng.reverse_manual_fill("ord-etf-unk", note="mistake", expected_revision=marked["order"]["review_revision"])
    nvda_rev = next(c.shares for c in eng.db.get_custom_etf(etf["id"]).constituents if c.symbol == "NVDA")
    assert nvda_rev == nvda_before
    assert eng.db.get_pools().broker_cash_usd == pytest.approx(10_000.0, abs=0.05)

    # 6) Safe Delete: refuses needs_review order first, then refuses held shares unless transfer_shares_to_manual=True
    with pytest.raises(ValueError, match="待核對委託"):
        eng.delete_custom_etf(etf["id"], transfer_shares_to_manual=True)
    eng.resolve_review_order("ord-etf-unk", action="mark_cancelled", note="confirmed never filled")
    with pytest.raises(ValueError, match="尚持有成分股"):
        eng.delete_custom_etf(etf["id"], transfer_shares_to_manual=False)
    ok = eng.delete_custom_etf(etf["id"], transfer_shares_to_manual=True)
    assert ok is True
    assert eng.db.get_custom_etf(etf["id"]) is None
    nvda_manual = eng.db.get_manual_position("NVDA")
    assert nvda_manual is not None
    assert nvda_manual.shares == nvda_before


def test_live_tentative_price_correction_and_fallback_quote_guard(tmp_path: Path) -> None:
    quotes = {"NVDA": 100.0, "AVGO": 100.0}
    eng, broker = _make_live_engine(tmp_path, quotes, cash=10_000.0)
    etf = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="TENTETF",
            name="暫估均價校正測試",
            slippage_limit_pct=0.0,
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="tent-create-001",
    )

    # Non-paper MUST refuse fallback/untradable quotes
    broker._quotes["AVGO"] = 0.0
    with pytest.raises(ValueError, match="即時報價"):
        eng.trade_custom_etf(
            etf["id"],
            TradeCustomETFRequest(action="BUY", budget_usd=2_000.0),
            idempotency_key="tent-bad-q-001",
        )

    broker._quotes["AVGO"] = 100.0
    res = eng.trade_custom_etf(
        etf["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=2_000.0),
        idempotency_key="tent-buy-001",
    )
    nvda_leg = next(lg for lg in res["legs"] if lg["symbol"] == "NVDA")
    bid = nvda_leg["order"]["broker_order_id"]
    qty = nvda_leg["quantity"]

    # Fill with tentative price $100.00 first
    broker.statuses[bid].status = "filled"
    broker.statuses[bid].filled_qty = qty
    broker.statuses[bid].avg_fill_price = 100.0
    broker.statuses[bid].price_is_tentative = True
    eng.sync_broker_orders()
    cash_after_tent = eng.db.get_pools().broker_cash_usd

    # Exact exchange deal arrives at $98.00 -> cash & cost basis MUST adjust cleanly by +$2/share (+fee diff)!
    broker.statuses[bid].avg_fill_price = 98.0
    broker.statuses[bid].price_is_tentative = False
    evs = eng.sync_broker_orders()
    assert any(e.get("event") == "order_price_corrected" for e in evs)
    cash_after_exact = eng.db.get_pools().broker_cash_usd
    assert cash_after_exact > cash_after_tent + (qty * 1.9)
    updated_etf = eng.db.get_custom_etf(etf["id"])
    assert updated_etf is not None
    nvda_c = next(c for c in updated_etf.constituents if c.symbol == "NVDA")
    assert nvda_c.avg_cost == pytest.approx(98.0, abs=0.05)


def test_mid_basket_unknown_kill_timeout_and_idempotent_replay(tmp_path: Path) -> None:
    quotes = {"NVDA": 100.0, "AVGO": 100.0, "TSM": 100.0, "TXN": 100.0}
    eng, broker = _make_live_engine(tmp_path, quotes, cash=20_000.0)
    etf = eng.create_custom_etf(_chips_create_req(), idempotency_key="abort-create-001")

    # Case A: Leg 2 returns unknown -> stops legs 3 & 4 immediately, replay returns exact 2 legs with ZERO duplicates!
    call_num = 0

    def _fail_leg2(req: BrokerOrderRequest) -> BrokerOrderResult | None:
        nonlocal call_num
        call_num += 1
        if call_num == 2:
            return BrokerOrderResult(
                broker_order_id="",
                status="unknown",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message="socket timeout",
            )
        return None

    broker.on_place = _fail_leg2
    res = eng.trade_custom_etf(
        etf["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=4_000.0),
        idempotency_key="idem-unk-001",
    )
    assert res["submitted_count"] == 1
    assert res["unknown_count"] == 1
    assert res["skipped_count"] == 2
    assert res["planned_count"] == 4
    assert res["unknown"] is True
    assert res["aborted_reason"] == "unknown_order"
    assert len(res["legs"]) == 4
    assert call_num == 2

    # Replay same idempotency key -> does NOT call broker again and still preserves all 4 planned legs!
    replay = eng.trade_custom_etf(
        etf["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=4_000.0),
        idempotency_key="idem-unk-001",
    )
    assert replay["idempotent_replay"] is True
    assert replay["unknown"] is True
    assert replay["skipped_count"] == 2
    assert len(replay["legs"]) == 4
    assert call_num == 2

    # Cross-ETF reuse of same idempotency key is rejected!
    etf2 = eng.create_custom_etf(_chips_create_req("USCHIPS2"), idempotency_key="abort-create-002")
    with pytest.raises(ValueError, match="此下單請求識別碼已被其他自組 ETF 或委託使用"):
        eng.trade_custom_etf(
            etf2["id"],
            TradeCustomETFRequest(action="BUY", budget_usd=4_000.0),
            idempotency_key="idem-unk-001",
        )

    # Case B: Mid-basket kill switch after leg 1 stops legs 2-4!
    broker.on_place = None
    kill_calls = 0

    def _kill_after_leg1(req: BrokerOrderRequest) -> BrokerOrderResult | None:
        nonlocal kill_calls
        kill_calls += 1
        if kill_calls == 1:
            eng.set_emergency_kill_latch(True)
        return None

    broker.on_place = _kill_after_leg1
    res_kill = eng.trade_custom_etf(
        etf2["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=4_000.0),
        idempotency_key="idem-kill-001",
    )
    assert kill_calls == 1
    assert res_kill["submitted_count"] == 1
    assert res_kill["aborted_reason"] == "kill_switch"
    assert res_kill["legs"][-1]["status"] == "skipped_kill_switch"
    eng.set_emergency_kill_latch(False)

    # Case C: Mid-basket HTTP timeout cancel_evt after leg 1 stops legs 2-4!
    cancel_evt = threading.Event()
    timeout_calls = 0

    def _timeout_after_leg1(req: BrokerOrderRequest) -> BrokerOrderResult | None:
        nonlocal timeout_calls
        timeout_calls += 1
        if timeout_calls == 1:
            cancel_evt.set()
        return None

    broker.on_place = _timeout_after_leg1
    etf3 = eng.create_custom_etf(_chips_create_req("USCHIPS3"), idempotency_key="abort-create-003")
    res_to = run_with_mutation_context(
        cancel_evt,
        time.monotonic() + 30.0,
        threading.Event(),
        eng.trade_custom_etf,
        etf3["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=4_000.0),
        "idem-to-001",
    )
    assert timeout_calls == 1
    assert res_to["aborted_reason"] == "timeout"
    assert res_to["legs"][-1]["status"] == "skipped_timeout"


def test_http_endpoints_multi_account_isolation_and_telegram_format(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    mgr = AccountManager(db_path=tmp_path / "grid_trader.db", enable_live_yahoo=False)
    monkeypatch.setattr(main_mod, "account_manager", mgr)
    monkeypatch.setattr(main_mod, "db", mgr.get_active_account().db)
    monkeypatch.setattr(main_mod, "engine", mgr.get_active_account().engine)
    monkeypatch.setattr(main_mod, "market_data", mgr.get_active_account().market_data)
    main_mod._cache_global_settings(mgr.config_db.get_settings())

    client = TestClient(main_mod.app)

    # 1) Themes endpoint
    r_th = client.get("/api/custom-etfs/themes", headers={"X-Account-Id": "paper"})
    assert r_th.status_code == 200
    themes = r_th.json()
    assert len(themes) >= 6

    # 2) Missing X-Idempotency-Key -> HTTP 428
    payload = _chips_create_req().model_dump()
    r_428 = client.post("/api/custom-etfs", json=payload, headers={"X-Account-Id": "paper"})
    assert r_428.status_code == 428

    # 3) Create on paper -> isolated from shioaji_live!
    r_create = client.post(
        "/api/custom-etfs",
        json=payload,
        headers={"X-Account-Id": "paper", "X-Idempotency-Key": f"etf-{uuid.uuid4().hex[:10]}"},
    )
    assert r_create.status_code == 200
    etf = r_create.json()

    r_paper_list = client.get("/api/custom-etfs", headers={"X-Account-Id": "paper"})
    assert len(r_paper_list.json()) == 1
    r_live_list = client.get("/api/custom-etfs", headers={"X-Account-Id": "shioaji_live"})
    assert len(r_live_list.json()) == 0

    # 4) Trade BUY on paper via HTTP
    r_trade = client.post(
        f"/api/custom-etfs/{etf['id']}/trade",
        json={"action": "BUY", "budget_usd": 5000.0, "tif": "DAY"},
        headers={"X-Account-Id": "paper", "X-Idempotency-Key": f"trd-{uuid.uuid4().hex[:10]}"},
    )
    assert r_trade.status_code == 200
    tr_data = r_trade.json()
    assert tr_data["filled_count"] >= 3

    # 5) Telegram formatting for custom_etf_traded
    tr_data["account_id"] = "paper"
    tr_data["account_label"] = "紙上模擬"
    html_msg = format_event_telegram_html(tr_data)
    assert html_msg is not None
    assert "USCHIPS" in html_msg
    assert "買進" in html_msg
    assert "紙上模擬" in html_msg

    # 6) Non-paper account holding Custom ETF shares keeps background monitoring active (fail-CLOSED)
    live_acct = mgr.get_account("shioaji_live")
    assert live_acct.db.has_active_trading_state() is False
    live_etf = live_acct.engine.create_custom_etf(
        _chips_create_req("LIVEDEF"), idempotency_key="live-mon-001"
    )
    raw_etf = live_acct.db.get_custom_etf(live_etf["id"])
    assert raw_etf is not None
    raw_etf.constituents[0].shares = 5
    live_acct.db.save_custom_etf(raw_etf)
    assert live_acct.db.has_active_trading_state() is True
    assert mgr.is_account_monitored("shioaji_live") is True


def test_r1_p0_1_tiny_weight_rejected_and_model_assignment_validated(tmp_path: Path) -> None:
    """P0-1: Tiny weights like 0.004 must be rejected BEFORE saving; validate_assignment blocks 0.0 corruption."""
    eng = _make_paper_engine(tmp_path, cash=20_000.0)
    etf = eng.create_custom_etf(_chips_create_req(), idempotency_key="p01-create-001")
    with pytest.raises(Exception):
        UpdateCustomETFRequest(
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=99.996),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=0.004),
            ]
        )
    # Direct assignment on loaded CustomETF model must also validate!
    raw = eng.db.get_custom_etf(etf["id"])
    assert raw is not None
    with pytest.raises(Exception):
        raw.constituents[0].target_weight_pct = 0.0


def test_r1_p1_1_corrupt_etf_row_isolated_during_order_sync_and_alerts(tmp_path: Path) -> None:
    """P1-1 & P2-7: One corrupt ETF row NEVER blocks settling unrelated spot/bot orders AND NEVER books corrupt ETF fill to spot!"""
    quotes = {"NVDA": 120.0, "AVGO": 180.0, "SMH": 250.0}
    eng, broker = _make_live_engine(tmp_path, quotes, cash=30_000.0)
    etf = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="BADROW",
            name="損毀測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="p11-create-001",
    )
    res = eng.trade_custom_etf(
        etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=2_000.0), idempotency_key="p11-buy-001"
    )
    nvda_bid = res["legs"][0]["order"]["broker_order_id"]
    nvda_qty = res["legs"][0]["quantity"]

    # Also submit an unrelated SMH spot order AFTER the ETF order
    from backend.models import SpotOrderRequest

    spot_res = eng.place_spot_order(
        SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", limit_price=250.0, quantity=4),
        idempotency_key="p11-spot-001",
    )
    smh_bid = spot_res["order"]["broker_order_id"]

    # Corrupt the custom_etf row on disk!
    with eng.db._tx() as conn:
        conn.execute("UPDATE custom_etfs SET data = ? WHERE id = ?", ("{CORRUPT_JSON", etf["id"]))

    # Both orders fill at broker
    broker.statuses[nvda_bid].status = "filled"
    broker.statuses[nvda_bid].filled_qty = nvda_qty
    broker.statuses[nvda_bid].avg_fill_price = 120.0
    broker.statuses[smh_bid].status = "filled"
    broker.statuses[smh_bid].filled_qty = 4
    broker.statuses[smh_bid].avg_fill_price = 250.0

    # sync_broker_orders MUST NOT raise, MUST settle SMH spot order, MUST leave corrupt ETF order unsettled (NOT booked to spot!)
    evs = eng.sync_broker_orders()
    assert any(e.get("event") == "corrupt_custom_etf_row_detected" for e in evs)
    smh_pos = eng.db.get_manual_position("SMH")
    assert smh_pos is not None and smh_pos.shares == 4
    assert eng.db.get_manual_position("NVDA") is None
    nvda_ord = eng.db.get_order_by_id(res["legs"][0]["order"]["id"])
    assert nvda_ord is not None and nvda_ord.status == "submitted"

    # P2-7: Corrupt row's ticker CANNOT be reused and dashboard warns clearly!
    with pytest.raises(ValueError, match="已存在代號"):
        eng.create_custom_etf(
            CreateCustomETFRequest(
                ticker="BADROW",
                name="重複代號測試",
                constituents=[
                    CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                    CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
                ],
            ),
            idempotency_key="p11-dup-001",
        )
    snap = eng.get_dashboard_snapshot()
    assert snap["reconciliation"]["corrupt_custom_etfs_count"] == 1
    assert "BADROW" in snap["reconciliation"]["corrupt_custom_etfs_warning"]


def test_r1_p1_2_aborted_basket_reports_all_unattempted_legs_and_replay_preserves_abort(
    tmp_path: Path,
) -> None:
    """P1-2 & P3-1 & P3-2 & P3-6: Mid-basket abort lists EVERY unattempted leg, persists plan for replay,
    avoids key prefix collision, blocks spot key reuse, and handles partial-filled cancelled legs!"""
    quotes = {"NVDA": 100.0, "AVGO": 100.0, "TSM": 100.0, "TXN": 100.0}
    eng, broker = _make_live_engine(tmp_path, quotes, cash=20_000.0)
    etf = eng.create_custom_etf(_chips_create_req(), idempotency_key="p12-create-001")

    calls = 0

    def _kill_after_one(req: BrokerOrderRequest) -> BrokerOrderResult | None:
        nonlocal calls
        calls += 1
        if calls == 1:
            eng.set_emergency_kill_latch(True)
        return None

    broker.on_place = _kill_after_one
    res = eng.trade_custom_etf(
        etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=4_000.0), idempotency_key="basket01:b"
    )
    assert res["planned_count"] == 4
    assert res["submitted_count"] == 1
    assert res["skipped_count"] == 3
    assert len(res["legs"]) == 4
    assert res["aborted_reason"] == "kill_switch"
    assert "中止" in res["message"]
    assert "3" in res["message"]

    # Telegram alert mentions abort & skipped count!
    tg = format_event_telegram_html(res)
    assert tg is not None and "中止" in tg and "未送/略過 3" in tg

    # Replay with SAME key preserves planned_count=4 & skipped_count=3 & abort message!
    eng.set_emergency_kill_latch(False)
    replay = eng.trade_custom_etf(
        etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=4_000.0), idempotency_key="basket01:b"
    )
    assert replay["idempotent_replay"] is True
    assert replay["planned_count"] == 4
    assert replay["skipped_count"] == 3
    assert replay["aborted_reason"] == "kill_switch"
    assert len(replay["legs"]) == 4

    # P3-1: Prefix-similar key `basket01` MUST NOT collide with `basket01:b`!
    broker.on_place = None
    res_other = eng.trade_custom_etf(
        etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=4_000.0), idempotency_key="basket01"
    )
    assert res_other.get("idempotent_replay") is not True
    assert res_other["submitted_count"] == 4

    # P3-2: Spot order MUST reject key already used by Custom ETF trade!
    from backend.models import SpotOrderRequest

    with pytest.raises(ValueError, match="此下單請求識別碼已被其他操作或自組 ETF 使用，請重新發起下單"):
        eng.place_spot_order(
            SpotOrderRequest(symbol="NVDA", action="BUY", order_type="LMT", limit_price=100.0, quantity=1),
            idempotency_key="basket01",
        )

    # P3-6: Partial fill then cancel on a basket leg is reported accurately on replay (NOT 0-fill cancelled!)
    ord0_id = res["legs"][0]["order"]["id"]
    ord0 = eng.db.get_order_by_id(ord0_id)
    assert ord0 is not None
    ord0.status = "cancelled"
    ord0.filled_quantity = 2
    eng.db.save_order(ord0)
    replay_pc = eng.trade_custom_etf(
        etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=4_000.0), idempotency_key="basket01:b"
    )
    assert replay_pc["partial_cancelled_count"] == 1
    assert replay_pc["legs"][0]["status"] == "partially_filled_cancelled"


def test_r1_p2_2_p2_3_p2_4_p2_5_p2_8_p2_9_nav_pnl_tentative_budget_and_lock(
    tmp_path: Path,
) -> None:
    """Covers P2-2 (tentative delete/remove block), P2-3 (realized PnL archived on delete),
    P2-4 (NAV rebasing on weight edit), P2-5 (no placeholder base_prices on live),
    P2-8 (large budget on $2 stocks), P2-9 (quotes prefetched outside _mutation_lock)."""
    # P2-4 & P2-3 & P2-8 on Paper
    eng = _make_paper_engine(tmp_path, cash=600_000.0)
    eng.market_data.set_override("NVDA", 100.0)
    eng.market_data.set_override("AVGO", 100.0)
    etf = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="NAVTEST",
            name="淨值與已實現損益測試",
            slippage_limit_pct=0.0,
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="p24-create-001",
    )
    # NVDA rises to 140 (+40%), AVGO stays 100 -> NAV = 120.0
    eng.market_data.set_override("NVDA", 140.0)
    before_edit = eng.list_custom_etfs()[0]
    assert before_edit["virtual_nav"] == pytest.approx(120.0, abs=0.01)

    # P2-4: Edit weights to 90/10 -> NAV MUST stay 120.0 (ZERO jump to 136!), nav_return_pct stays +20.0%!
    after_edit = eng.update_custom_etf(
        etf["id"],
        UpdateCustomETFRequest(
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=90.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=10.0),
            ]
        ),
    )
    assert after_edit is not None
    assert after_edit["virtual_nav"] == pytest.approx(120.0, abs=0.01)
    assert after_edit["nav_return_pct"] == pytest.approx(20.0, abs=0.01)

    # P2-3: Buy, profit, sell 100%, delete ETF -> dashboard total_realized_pnl_usd MUST preserve profit!
    eng.market_data.set_override("NVDA", 100.0)
    eng.trade_custom_etf(
        etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=10_000.0), idempotency_key="p23-buy"
    )
    eng.market_data.set_override("NVDA", 120.0)
    eng.trade_custom_etf(
        etf["id"], TradeCustomETFRequest(action="SELL", sell_ratio_pct=100.0), idempotency_key="p23-sell"
    )
    pnl_before_del = eng.get_dashboard_snapshot()["summary"]["total_realized_pnl_usd"]
    assert pnl_before_del > 1_000.0
    assert eng.delete_custom_etf(etf["id"]) is True
    pnl_after_del = eng.get_dashboard_snapshot()["summary"]["total_realized_pnl_usd"]
    assert pnl_after_del == pytest.approx(pnl_before_del, abs=0.01)

    # P2-8: $200,000 budget on $2 stocks converges cleanly within budget (NOT refused as insufficient funds!)
    eng.market_data.set_override("NVDA", 2.0)
    eng.market_data.set_override("AVGO", 2.0)
    etf_cheap = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="CHEAP",
            name="低價大預算測試",
            slippage_limit_pct=0.0,
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="p28-create",
    )
    prev_big = eng.preview_custom_etf_trade(
        etf_cheap["id"], TradeCustomETFRequest(action="BUY", budget_usd=200_000.0)
    )
    assert prev_big["sufficient_funds"] is True
    assert prev_big["total_buy_net_usd"] <= 200_000.01
    assert prev_big["total_buy_net_usd"] >= 198_000.0

    # P2-5 & P2-2 & P2-9 on Live async broker
    eng_l, broker_l = _make_live_engine(tmp_path / "live2", {"NVDA": 0.0, "AVGO": 0.0}, cash=20_000.0)
    # Create while live quotes unavailable -> base_prices MUST stay empty (NO $100 placeholder!)
    etf_l = eng_l.create_custom_etf(
        CreateCustomETFRequest(
            ticker="LIVENOQ",
            name="實盤無報價建倉測試",
            slippage_limit_pct=0.0,
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="p25-create",
    )
    assert etf_l["base_prices"] == {}
    assert etf_l["virtual_nav"] == 100.0
    # When real quotes arrive ($305), NAV does NOT jump to 305 (+205%)!
    broker_l._quotes["NVDA"] = 305.0
    broker_l._quotes["AVGO"] = 200.0
    listed_l = eng_l.list_custom_etfs()[0]
    assert listed_l["virtual_nav"] == 100.0

    # P2-9: Verify trade_custom_etf prefetches quotes BEFORE acquiring _engine_lock!
    lock_held_during_prefetch: list[bool] = []
    orig_prefetch = broker_l.prefetch_quotes

    def _spy_prefetch(syms: list[str]) -> None:
        # Try acquiring lock from another thread; if already held by caller thread, acquire(False) fails!
        acquired = [False]

        def _probe() -> None:
            if eng_l._engine_lock.acquire(blocking=False):
                acquired[0] = True
                eng_l._engine_lock.release()

        t = threading.Thread(target=_probe)
        t.start()
        t.join()
        lock_held_during_prefetch.append(not acquired[0])
        orig_prefetch(syms)

    broker_l.prefetch_quotes = _spy_prefetch  # type: ignore[method-assign]
    tr_l = eng_l.trade_custom_etf(
        etf_l["id"], TradeCustomETFRequest(action="BUY", budget_usd=2_000.0), idempotency_key="p29-buy"
    )
    assert lock_held_during_prefetch and lock_held_during_prefetch[0] is False

    # P2-2: Tentative fill price blocks delete_custom_etf AND constituent removal until confirmed!
    bid0 = tr_l["legs"][0]["order"]["broker_order_id"]
    qty0 = tr_l["legs"][0]["quantity"]
    bid1 = tr_l["legs"][1]["order"]["broker_order_id"]
    broker_l.statuses[bid0].status = "filled"
    broker_l.statuses[bid0].filled_qty = qty0
    broker_l.statuses[bid0].avg_fill_price = 305.0
    broker_l.statuses[bid0].price_is_tentative = True
    cancelled = broker_l.statuses[bid1]
    cancelled.status, cancelled.cancel_quantity = "cancelled", cancelled.order_qty - cancelled.filled_qty
    eng_l.sync_broker_orders()
    with pytest.raises(ValueError, match="成交均價"):
        eng_l.delete_custom_etf(etf_l["id"], transfer_shares_to_manual=True)


def test_r2_closed_market_nav_weight_edit_lazy_seed_rebase_and_tentative_rollover(
    tmp_path: Path,
) -> None:
    """Covers R2-1 (stale closed-market NAV stays 150, missing feed holds base_nav),
    R2-2 (closed-market weight edit preserves 150 NAV; placeholder feed refuses weight edit),
    R2-3 (lazy seeding missing base_price does full rebase keeping NAV=200),
    R2-4 (prior-day tentative order no longer listed by broker auto-finalizes & unblocks delete),
    R2 P3-1 (proportional scale keeps 1-share constituent), R2 P3-2 (BUY price correction after 100% sell),
    R2 P3-3 (replay preserves cash-skip status instead of renaming to `interrupted`)."""
    # --- R2-1 & R2-2: Closed-market stale quotes preserve NAV=150 & allow safe weight edits ---
    quotes = {"NVDA": 100.0, "AVGO": 100.0}
    eng, broker = _make_live_engine(tmp_path / "r2_nav", quotes, cash=50_000.0)
    stale_flags: dict[str, bool] = {"NVDA": False, "AVGO": False}

    def _get_quote_with_stale(symbol: str) -> Quote:
        sym = symbol.upper().strip()
        p = broker._quotes.get(sym, 0.0)
        return Quote(
            symbol=sym,
            price=p,
            prev_close=p,
            change_pct=0.0,
            high_52w=p * 1.1 if p > 0 else 0.0,
            low_52w=p * 0.9 if p > 0 else 0.0,
            drawdown_pct=0.0,
            timestamp="2026-12-03T12:00:00+00:00",
            source="shioaji_us" if p > 0 else "fallback",
            is_override=False,
            is_stale=stale_flags.get(sym, False),
        )

    broker.get_quote = _get_quote_with_stale  # type: ignore[method-assign]
    etf = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="R2NAV",
            name="休市淨值與權重編輯測試",
            slippage_limit_pct=0.0,
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r2-nav-create",
    )
    # NVDA doubles to 200, AVGO flat at 100 -> NAV = 150.0
    broker._quotes["NVDA"] = 200.0
    assert eng.list_custom_etfs()[0]["virtual_nav"] == pytest.approx(150.0, abs=0.01)

    # Market closes: BOTH quotes go stale -> NAV MUST stay 150.0 (NOT drop to 100.0!)
    stale_flags["NVDA"] = True
    stale_flags["AVGO"] = True
    closed_etf = eng.list_custom_etfs()[0]
    assert closed_etf["virtual_nav"] == pytest.approx(150.0, abs=0.01)
    assert closed_etf["nav_return_pct"] == pytest.approx(50.0, abs=0.01)

    # R2-1: If AVGO drops completely to placeholder (price=0), hold saved base_nav (100.0), NEVER distort to 200!
    broker._quotes["AVGO"] = 0.0
    assert eng.list_custom_etfs()[0]["virtual_nav"] == pytest.approx(100.0, abs=0.01)
    # R2-2: Editing weights when a constituent has NO real quote MUST be refused (never wipe history!)
    with pytest.raises(ValueError, match="報價"):
        eng.update_custom_etf(
            etf["id"],
            UpdateCustomETFRequest(
                constituents=[
                    CustomETFConstituentInput(symbol="NVDA", target_weight_pct=70.0),
                    CustomETFConstituentInput(symbol="AVGO", target_weight_pct=30.0),
                ]
            ),
        )

    # Restore AVGO stale real close ($100) -> closed-market weight edit succeeds & preserves NAV=150 (+50%)!
    broker._quotes["AVGO"] = 100.0
    edited = eng.update_custom_etf(
        etf["id"],
        UpdateCustomETFRequest(
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=70.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=30.0),
            ]
        ),
    )
    assert edited is not None
    assert edited["virtual_nav"] == pytest.approx(150.0, abs=0.01)
    assert edited["nav_return_pct"] == pytest.approx(50.0, abs=0.01)
    assert edited["base_nav"] == pytest.approx(150.0, abs=0.01)
    assert edited["base_prices"]["NVDA"] == 200.0
    assert edited["base_prices"]["AVGO"] == 100.0

    # --- R2-3: Lazy seeding missing base_price does a FULL rebase (ZERO jump from 200 -> 150!) ---
    eng3, broker3 = _make_live_engine(tmp_path / "r2_seed", {"NVDA": 100.0, "AVGO": 0.0}, cash=20_000.0)
    etf3 = eng3.create_custom_etf(
        CreateCustomETFRequest(
            ticker="R2SEED",
            name="補齊基準價不跳動測試",
            slippage_limit_pct=0.0,
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r2-seed-create",
    )
    assert etf3["base_prices"] == {"NVDA": 100.0}
    # NVDA (50%) doubles while unanchored AVGO (50%) is counted neutral 1.0x -> NAV = 150.0 (+50%);
    # then AVGO quote recovers at $150 and user trades -> FULL chain-linked rebase preserves 150.0 with ZERO jump!
    broker3._quotes["NVDA"] = 200.0
    assert eng3.list_custom_etfs()[0]["virtual_nav"] == pytest.approx(150.0, abs=0.01)
    assert eng3.list_custom_etfs()[0]["nav_verified"] is False
    broker3._quotes["AVGO"] = 150.0
    tr3 = eng3.trade_custom_etf(
        etf3["id"], TradeCustomETFRequest(action="BUY", budget_usd=2_000.0), idempotency_key="r2-seed-buy"
    )
    assert tr3["etf"]["virtual_nav"] == pytest.approx(150.0, abs=0.01)
    assert tr3["etf"]["nav_return_pct"] == pytest.approx(50.0, abs=0.01)
    assert tr3["etf"]["base_nav"] == pytest.approx(150.0, abs=0.01)
    assert tr3["etf"]["nav_verified"] is True
    assert tr3["etf"]["base_prices"] == {"NVDA": 200.0, "AVGO": 150.0}

    # --- R2-4: Missing details keep the prior-day price tentative and deletion blocked. ---
    eng4, broker4 = _make_live_engine(tmp_path / "r2_tent", {"NVDA": 100.0, "AVGO": 100.0}, cash=20_000.0)
    etf4 = eng4.create_custom_etf(
        CreateCustomETFRequest(
            ticker="R2TENT",
            name="跨日暫估結案測試",
            slippage_limit_pct=0.0,
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r2-tent-create",
    )
    old_tent = OrderRecord(
        id="ord-old-tent",
        broker_order_id="SJ-OLD-99",
        broker_type="shioaji_live",
        bot_id=etf4["id"],
        bot_name="自組ETF R2TENT",
        leg_type="custom_etf",
        leg_index=0,
        symbol="NVDA",
        action="BUY",
        order_type="LMT",
        tif="DAY",
        quantity=5,
        filled_quantity=5,
        limit_price=100.0,
        fill_price=100.0,
        notional_usd=500.0,
        fee_usd=0.40,
        booked_fee_usd=0.40,
        status="filled",
        tentative_fill_price=True,
        submitted_et_date="2025-01-10",
        effective_et_date="2025-01-10",
        note="old tentative",
        created_at="2025-01-10T15:00:00+00:00",
        updated_at="2025-01-10T15:00:00+00:00",
    )
    eng4.db.save_order(old_tent)
    evs4 = eng4.sync_broker_orders()
    assert any(e.get("event") == "order_needs_review" for e in evs4)
    refreshed_old = eng4.db.get_order_by_id("ord-old-tent")
    assert refreshed_old is not None and refreshed_old.tentative_fill_price
    with pytest.raises(ValueError, match="待確認最終成交均價"):
        eng4.delete_custom_etf(etf4["id"])

    # --- R2 P3-2: BUY tentative price correction after shares were already sold updates realized PnL! ---
    eng5, broker5 = _make_live_engine(tmp_path / "r2_buycorr", {"NVDA": 100.0, "AVGO": 100.0}, cash=20_000.0)
    etf5 = eng5.create_custom_etf(
        CreateCustomETFRequest(
            ticker="R2BCORR",
            name="清倉後買進均價校正",
            slippage_limit_pct=0.0,
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r2-bc-create",
    )
    tr5 = eng5.trade_custom_etf(
        etf5["id"], TradeCustomETFRequest(action="BUY", budget_usd=1_000.0), idempotency_key="r2-bc-buy"
    )
    bid_nvda = tr5["legs"][0]["order"]["broker_order_id"]
    qty_nvda = tr5["legs"][0]["quantity"]
    bid_avgo = tr5["legs"][1]["order"]["broker_order_id"]
    broker5.statuses[bid_nvda].status = "filled"
    broker5.statuses[bid_nvda].filled_qty = qty_nvda
    broker5.statuses[bid_nvda].avg_fill_price = 100.0
    broker5.statuses[bid_nvda].price_is_tentative = True
    cancelled = broker5.statuses[bid_avgo]
    cancelled.status, cancelled.cancel_quantity = "cancelled", cancelled.order_qty - cancelled.filled_qty
    eng5.sync_broker_orders()
    # Now sell all NVDA shares BEFORE BUY price finalizes!
    tr5_sell = eng5.trade_custom_etf(
        etf5["id"], TradeCustomETFRequest(action="SELL", sell_ratio_pct=100.0), idempotency_key="r2-bc-sell"
    )
    bid_s = tr5_sell["legs"][0]["order"]["broker_order_id"]
    broker5.statuses[bid_s].status = "filled"
    broker5.statuses[bid_s].filled_qty = qty_nvda
    broker5.statuses[bid_s].avg_fill_price = 100.0
    eng5.sync_broker_orders()
    pnl_before = eng5.db.get_custom_etf(etf5["id"]).realized_pnl_usd
    # Final BUY price arrives $10 cheaper ($90) -> realized PnL MUST rise by ~$10/share!
    broker5.statuses[bid_nvda].avg_fill_price = 90.0
    broker5.statuses[bid_nvda].price_is_tentative = False
    eng5.sync_broker_orders()
    pnl_after = eng5.db.get_custom_etf(etf5["id"]).realized_pnl_usd
    assert pnl_after > pnl_before + (qty_nvda * 9.5)

    # --- R2 P3-1: Proportional scale-down preserves 1-share constituent ---
    eng6 = _make_paper_engine(tmp_path / "r2_scale", cash=500_000.0)
    eng6.market_data.set_override("NVDA", 2.0)
    eng6.market_data.set_override("AVGO", 1500.0)
    etf6 = eng6.create_custom_etf(
        CreateCustomETFRequest(
            ticker="R2SCALE",
            name="比例縮放保1股測試",
            slippage_limit_pct=0.0,
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=99.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=1.0),
            ],
        ),
        idempotency_key="r2-scale-create",
    )
    prev6 = eng6.preview_custom_etf_trade(
        etf6["id"], TradeCustomETFRequest(action="BUY", budget_usd=200_000.0)
    )
    avgo_leg = next(lg for lg in prev6["legs"] if lg["symbol"] == "AVGO")
    assert avgo_leg["planned_shares"] == 1
    assert prev6["total_buy_net_usd"] <= 200_000.01

    # --- R2 P3-3: Completed basket with insufficient-cash skip keeps aborted_reason="" on replay ---
    eng7, broker7 = _make_live_engine(tmp_path / "r2_cashskip", {"NVDA": 100.0, "AVGO": 100.0}, cash=2_000.0)
    etf7 = eng7.create_custom_etf(
        CreateCustomETFRequest(
            ticker="R2SKIP",
            name="現金略過重送保原狀態測試",
            slippage_limit_pct=0.0,
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r2-skip-create",
    )

    def _drain_cash_on_leg1(req: BrokerOrderRequest) -> BrokerOrderResult | None:
        if req.symbol == "NVDA":
            p = eng7.db.get_pools()
            p.broker_cash_usd = 50.0
            eng7.db.save_pools(p)
        return None

    broker7.on_place = _drain_cash_on_leg1
    tr7 = eng7.trade_custom_etf(
        etf7["id"], TradeCustomETFRequest(action="BUY", budget_usd=1_000.0), idempotency_key="r2-skip-buy"
    )
    assert tr7["aborted_reason"] == ""
    assert tr7["skipped_count"] == 1
    assert tr7["legs"][1]["status"] == "skipped_insufficient_cash"
    rep7 = eng7.trade_custom_etf(
        etf7["id"], TradeCustomETFRequest(action="BUY", budget_usd=1_000.0), idempotency_key="r2-skip-buy"
    )
    assert rep7["idempotent_replay"] is True
    assert rep7["aborted_reason"] == ""
    assert rep7["legs"][1]["status"] == "skipped_insufficient_cash"


# ---------------------------------------------------------------------------
# Phase 6: Custom ETF Synthetic K-Line Chart Tests
# ---------------------------------------------------------------------------


def _make_daily_bars(start_date_str: str, closes: list[float], *, vol: int = 1_000_000) -> list[KBar]:
    from datetime import date, timedelta

    cur = date.fromisoformat(start_date_str)
    out: list[KBar] = []
    for i, c in enumerate(closes):
        while cur.weekday() >= 5:
            cur += timedelta(days=1)
        o = closes[i - 1] if i > 0 else c
        h = round(max(o, c) * 1.02, 2)
        l = round(min(o, c) * 0.98, 2)
        out.append(KBar(time=cur.isoformat(), open=round(o, 2), high=h, low=l, close=round(c, 2), volume=vol))
        cur += timedelta(days=1)
    return out


def _frozen_session(session: str = "after_hours", et_date_str: str = "2026-06-01"):
    from datetime import date, timedelta

    from backend.engine.market_hours import MarketSessionInfo

    is_rth = session in ("rth", "rth_open_buffer")
    # After the close, the next execution window is always on a later date
    next_exec_date = date.fromisoformat(et_date_str) + timedelta(days=1 if session == "after_hours" else 0)
    return MarketSessionInfo(
        session=session,  # type: ignore[arg-type]
        label_zh="測試時段",
        is_rth=is_rth,
        is_open_buffer=(session == "rth_open_buffer"),
        can_execute_rth_now=(session == "rth"),
        is_preopen_digest_window=False,
        rth_hours_tw="21:30–04:00",
        next_rth_exec_tw="21:32",
        next_rth_exec_iso=f"{next_exec_date.isoformat()}T13:32:00+00:00",
        seconds_until_rth_exec=0,
        et_time_str="17:00 ET" if not is_rth else "10:30 ET",
        tw_time_str="05:00 TW" if not is_rth else "22:30 TW",
        et_date_str=et_date_str,
        is_dst=True,
        open_buffer_minutes=2,
    )


def test_custom_etf_kbars_weighted_math_nav_anchor_cost_line_and_ma60_warmup(tmp_path: Path) -> None:
    """Verify exact weighted buy-and-hold return (+60% when 60%-weight stock doubles & 40% is flat),
    strict OHLC invariants, live NAV anchoring, cost_basis_nav after buying, and full MA60 warmup on 30d view!
    """
    eng = _make_paper_engine(tmp_path, cash=50_000.0)
    # P3-1: Freeze session clock so test is 100% deterministic at any wall-clock time of day!
    eng.get_market_session = lambda: _frozen_session("after_hours", "2026-06-01")  # type: ignore[method-assign]
    # 100 trading days: NVDA ramps linearly 100 -> 200 (+100%), AVGO stays flat at 100
    nvda_closes = [round(100.0 + (100.0 * i / 99.0), 2) for i in range(100)]
    avgo_closes = [100.0 for _ in range(100)]
    nvda_bars = _make_daily_bars("2026-01-05", nvda_closes, vol=2_000_000)
    avgo_bars = _make_daily_bars("2026-01-05", avgo_closes, vol=1_000_000)

    # Seed real Yahoo kbar cache so data_source == 'yahoo'
    import time as _t

    eng.market_data._kbar_cache["NVDA"] = (_t.time(), nvda_bars)
    eng.market_data._kbar_cache["AVGO"] = (_t.time(), avgo_bars)
    eng.market_data.set_override("NVDA", 100.0)
    eng.market_data.set_override("AVGO", 100.0)

    etf = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="KTEST",
            name="合成K線精算測試",
            slippage_limit_pct=0.0,
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=60.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=40.0),
            ],
        ),
        idempotency_key="ktest-create-1",
    )
    # Buy $10,000 at NAV 100 (NVDA=100, AVGO=100), then NVDA doubles to 200 -> live NAV = 160.0!
    eng.trade_custom_etf(
        etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=10_000.0), idempotency_key="ktest-buy-1"
    )
    eng.market_data.set_override("NVDA", 200.0)
    eng.market_data.set_override("AVGO", 100.0)

    # Full 100-day request: exact +60% return, ends at live virtual_nav == 160.0, cost_basis_nav ~= 100.0!
    res100 = eng.get_custom_etf_kbars(etf["id"], days=100)
    assert res100 is not None
    assert res100["data_source"] == "yahoo"
    assert res100["nav_anchored"] is True
    assert len(res100["bars"]) == 100
    assert res100["bars"][-1]["close"] == pytest.approx(160.0, abs=0.05)
    assert res100["stats"]["period_return_pct"] == pytest.approx(60.0, abs=0.2)
    assert res100["cost_basis_nav"] is not None
    assert res100["cost_basis_nav"] == pytest.approx(100.0, abs=0.5)

    # Strict OHLC & ascending unique timestamp invariants on every candle
    prev_t = ""
    for b in res100["bars"]:
        assert b["time"] > prev_t
        prev_t = b["time"]
        assert b["low"] <= min(b["open"], b["close"]) + 1e-9
        assert b["high"] >= max(b["open"], b["close"]) - 1e-9
        assert b["volume"] > 0

    # 30-day (1M) view MUST still have full 30 points of MA5, MA20, AND MA60 from day 1 (warmup!)
    res30 = eng.get_custom_etf_kbars(etf["id"], days=30)
    assert res30 is not None
    assert len(res30["bars"]) == 30
    assert len(res30["ma5"]) == 30
    assert len(res30["ma20"]) == 30
    assert len(res30["ma60"]) == 30
    assert res30["ma60"][0]["time"] == res30["bars"][0]["time"]


def test_custom_etf_kbars_ipo_overlap_alignment_and_gap_forward_fill(tmp_path: Path) -> None:
    """Recent IPO/spinoff constituent MUST align on common overlap start date (zero cliff jump!) and
    intermediate missing trading days MUST forward-fill cleanly with informative warnings!
    """
    import time as _t

    eng = _make_paper_engine(tmp_path, cash=10_000.0)
    # P3-1: Freeze session clock outside RTH so exact 30-bar overlap count is deterministic 24/7!
    eng.get_market_session = lambda: _frozen_session("after_hours", "2026-06-01")  # type: ignore[method-assign]
    long_bars = _make_daily_bars("2026-01-05", [100.0] * 60)
    # Younger stock starts 30 trading days later AND has 1 missing intermediate bar (index 5 removed)
    short_start = long_bars[30].time
    short_bars = _make_daily_bars(short_start, [50.0] * 30)
    del short_bars[5]

    eng.market_data._kbar_cache["ETN"] = (_t.time(), long_bars)
    eng.market_data._kbar_cache["GEV"] = (_t.time(), short_bars)
    eng.market_data.set_override("ETN", 100.0)
    eng.market_data.set_override("GEV", 50.0)

    etf = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="IPOTEST",
            name="新上市成分對齊測試",
            constituents=[
                CustomETFConstituentInput(symbol="ETN", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="GEV", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="ipo-create-1",
    )

    res = eng.get_custom_etf_kbars(etf["id"], days=60)
    assert res is not None
    assert res["bars"][0]["time"] == short_start
    assert len(res["bars"]) == 30  # Gap on short_bars[5] was forward-filled cleanly!
    # Flat prices -> zero artificial cliff jump (all closes == 100.0!)
    assert all(abs(b["close"] - 100.0) < 0.05 for b in res["bars"])
    assert any("GEV" in w for w in res["warnings"])


def test_custom_etf_kbars_live_mode_never_fabricates_and_partial_constituent_renormalizes(
    tmp_path: Path,
) -> None:
    """1) In live Shioaji mode with Yahoo unavailable, return `unavailable` & `bars=[]` (NEVER fake candles!).
    2) When 1 of 3 constituents lacks history, renormalize remaining 2 real Yahoo constituents without
       blending simulated bars, and report `missing_symbols` + `coverage_weight_pct`!
    """
    import time as _t
    from datetime import datetime, timezone
    from backend.brokers.shioaji_us import ShioajiUSBroker

    db = Database(tmp_path / "live_kbars.db", fixed_mode="shioaji_live")
    s_live = db.get_settings()
    s_live.broker_type = "shioaji_live"
    s_live.shioaji_simulation = False
    db.save_settings(s_live)
    md = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    eng = StrategyEngine(db, md)
    eng.broker = ShioajiUSBroker(s_live, md)

    # Seed quotes so create_custom_etf succeeds
    now_iso = datetime.now(timezone.utc).isoformat()
    for sym in ("NVDA", "AVGO", "TSM"):
        md._quote_cache[sym] = (
            _t.time(),
            Quote(symbol=sym, price=100.0, prev_close=100.0, change_pct=0.0, high_52w=110.0, low_52w=90.0, drawdown_pct=-9.0, timestamp=now_iso, source="yahoo"),
        )
    etf = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="LIVEK",
            name="實盤誠實歷史K線測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=30.0),
                CustomETFConstituentInput(symbol="TSM", target_weight_pct=20.0),
            ],
        ),
        idempotency_key="livek-create-1",
    )

    # 1) Zero Yahoo kbars cached in live mode -> MUST return unavailable (NEVER synthetic random-walk!)
    res_empty = eng.get_custom_etf_kbars(etf["id"], days=60)
    assert res_empty is not None
    assert res_empty["data_source"] == "unavailable"
    assert res_empty["bars"] == []
    assert set(res_empty["missing_symbols"]) == {"NVDA", "AVGO", "TSM"}

    # 2) Only NVDA (50%) and AVGO (30%) have real Yahoo bars; TSM (20%) missing -> renormalize 80% cleanly!
    md._kbar_cache["NVDA"] = (_t.time(), _make_daily_bars("2026-03-02", [100.0] * 30))
    md._kbar_cache["AVGO"] = (_t.time(), _make_daily_bars("2026-03-02", [100.0] * 30))
    res_part = eng.get_custom_etf_kbars(etf["id"], days=30)
    assert res_part is not None
    assert res_part["data_source"] == "yahoo"
    assert res_part["included_symbols"] == ["NVDA", "AVGO"]
    assert res_part["missing_symbols"] == ["TSM"]
    assert res_part["coverage_weight_pct"] == 80.0
    assert len(res_part["bars"]) == 30
    assert any("TSM" in w for w in res_part["warnings"])


def test_custom_etf_theme_kbars_preview_and_http_endpoints(tmp_path: Path, monkeypatch) -> None:
    """Verify preset bipartisan theme K-line preview (base 100 at display start), offline paper simulated
    fallback, and FastAPI endpoints (`/api/custom-etfs/themes/{id}/kbars` & `/api/custom-etfs/{id}/kbars`)!
    """
    from fastapi.testclient import TestClient
    import backend.main as main_mod

    eng = _make_paper_engine(tmp_path, cash=10_000.0)
    # Offline paper theme preview -> deterministic `simulated` bars starting at 100.00!
    theme_res = eng.get_bipartisan_theme_kbars("bipartisan_chips", days=30)
    assert theme_res is not None
    assert theme_res["theme_id"] == "bipartisan_chips"
    assert theme_res["data_source"] == "simulated"
    assert len(theme_res["bars"]) == 30
    assert theme_res["bars"][0]["open"] == pytest.approx(100.0, abs=0.05)
    assert theme_res["stats"] is not None
    assert theme_res["stats"]["max_drawdown_pct"] <= 0.0
    assert eng.get_bipartisan_theme_kbars("nonexistent_theme", days=30) is None

    # Exercise the same offline ledger through HTTP, independent of the machine's market-data settings.
    monkeypatch.setattr(main_mod, "_resolve_account", lambda request: (eng.db, eng, eng.market_data))
    client = TestClient(main_mod.app)
    r404_theme = client.get("/api/custom-etfs/themes/does-not-exist/kbars?days=30")
    assert r404_theme.status_code == 404
    r404_etf = client.get("/api/custom-etfs/etf-does-not-exist/kbars?days=30")
    assert r404_etf.status_code == 404
    r200_theme = client.get("/api/custom-etfs/themes/bipartisan_chips/kbars?days=30")
    assert r200_theme.status_code == 200
    body = r200_theme.json()
    assert body["ticker"] == "USCHIPS"
    assert len(body["bars"]) == 30

    # P1-1: `/api/market/kbars/{symbol}` MUST return authoritative `data_source`!
    r_sym = client.get("/api/market/kbars/NVDA?days=30")
    assert r_sym.status_code == 200
    sym_body = r_sym.json()
    assert sym_body["data_source"] in ("yahoo", "simulated", "broker", "unavailable")


def test_phase6_r1_p1_1_p2_1_p2_2_p2_3_p2_4_exact_nav_stitching_and_live_honesty(
    tmp_path: Path, monkeypatch
) -> None:
    """Phase 6 R1 regressions:
    1) P1-1: Live `ShioajiUSBroker.get_kbars()` returns [] when Yahoo is unavailable (NEVER synthetic!).
    2) P2-1: Created ETF uses exact `base_prices` shares -> creation day = 100.00, today = 90.00,
       IDENTICAL OHLC across 1M (30d) & 3M (90d)! Theme preview weights at display start (100.00)!
    3) P2-2 / P2-3 / P3-3: RTH live stitch opens at `last.close` (never stale `prev_close`), ignores stale
       yesterday timestamps, ignores pre/after-hours prints, and Paper override during RTH is applied ONCE!
    4) P2-4: `nav_held=True` (snapshot fallback) NEVER rescales historical candles and hides `cost_basis_nav`!
    """
    import time as _t
    from datetime import datetime, timezone
    import backend.engine.strategy_engine as se_mod
    from backend.brokers.shioaji_us import ShioajiUSBroker

    # 1) P1-1: Live Shioaji get_kbars() never fabricates synthetic bars
    db_l = Database(tmp_path / "p11_live.db", fixed_mode="shioaji_live")
    s_l = db_l.get_settings()
    s_l.broker_type = "shioaji_live"
    s_l.shioaji_simulation = False
    db_l.save_settings(s_l)
    md_l = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    shioaji_b = ShioajiUSBroker(s_l, md_l)
    assert shioaji_b.get_kbars("NVDA", days=30) == []

    # 2) P2-1: Opus exact trace — 50/50 ETF: A=50 (window start), 100 (creation day), 80 (now); B=100 always
    eng = _make_paper_engine(tmp_path / "p21", cash=50_000.0)
    eng.get_market_session = lambda: _frozen_session("after_hours", "2026-06-01")  # type: ignore[method-assign]
    # 90 bars: days 0..49 -> A=50; day 50 -> A=100 (creation); days 51..89 -> A=80
    a_closes = [50.0] * 50 + [100.0] + [80.0] * 39
    b_closes = [100.0] * 90
    a_bars = _make_daily_bars("2026-01-05", a_closes)
    b_bars = _make_daily_bars("2026-01-05", b_closes)
    creation_date = a_bars[50].time
    eng.market_data._kbar_cache["NVDA"] = (_t.time(), a_bars)
    eng.market_data._kbar_cache["AVGO"] = (_t.time(), b_bars)
    eng.market_data.set_override("NVDA", 100.0)
    eng.market_data.set_override("AVGO", 100.0)
    etf = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="EXACTNAV",
            name="精確NAV一致測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="p21-create",
    )
    eng.market_data.set_override("NVDA", 80.0)
    eng.market_data.set_override("AVGO", 100.0)

    r90 = eng.get_custom_etf_kbars(etf["id"], days=90)
    r30 = eng.get_custom_etf_kbars(etf["id"], days=30)
    assert r90 is not None and r30 is not None
    bar_create = next(b for b in r90["bars"] if b["time"] == creation_date)
    assert bar_create["close"] == pytest.approx(100.0, abs=0.02)
    assert r90["bars"][-1]["close"] == pytest.approx(90.0, abs=0.02)
    # Identical dates MUST have identical OHLC between 1M (30d) and 3M (90d)!
    map90 = {b["time"]: b for b in r90["bars"]}
    for b30 in r30["bars"]:
        assert b30["open"] == map90[b30["time"]]["open"]
        assert b30["close"] == map90[b30["time"]]["close"]

    # 3) P2-2 / P2-3 / P3-3: RTH stitching uses `last.close` as open, rejects stale-date quotes,
    # ignores after-hours/pre-market prints, and never double-applies Paper overrides!
    last_bar_date = a_bars[-1].time
    # Set RTH on the NEXT trading day after last_bar_date (2026-05-20 10:36 ET = 14:36 UTC)
    next_et = "2026-05-20"
    monkeypatch.setattr(se_mod, "_utc_now", lambda: datetime(2026, 5, 20, 14, 36, tzinfo=timezone.utc))
    eng.get_market_session = lambda: _frozen_session("rth", next_et)  # type: ignore[method-assign]
    # Paper override during RTH: NVDA moves 80 -> 90; yesterday's bar MUST remain 80, today's bar opens at 90 (NAV=0.5*80+0.5*100=90) and closes at 95!
    eng.market_data.set_override("NVDA", 90.0)
    r_rth_ov = eng.get_custom_etf_kbars(etf["id"], days=30)
    assert r_rth_ov is not None
    assert r_rth_ov["bars"][-1]["time"] == next_et
    assert r_rth_ov["bars"][-2]["time"] == last_bar_date
    assert r_rth_ov["bars"][-2]["close"] == pytest.approx(90.0, abs=0.02)  # Yesterday untouched!
    assert r_rth_ov["bars"][-1]["open"] == pytest.approx(90.0, abs=0.02)   # Today opens at yesterday's close!
    assert r_rth_ov["bars"][-1]["close"] == pytest.approx(95.0, abs=0.02)  # +5.56% move, NOT 0%!

    # Live RTH stitch check via _build_synthetic_etf_kbars directly: stale prev_close=50 MUST NOT leak into open!
    q_rth_today = Quote(
        symbol="NVDA", price=111.0, prev_close=100.0, change_pct=11.0,
        high_52w=120.0, low_52w=80.0, drawdown_pct=-7.5,
        timestamp=f"{next_et}T14:35:00+00:00", source="shioaji_us", is_stale=False,
    )
    q_rth_old_ts = Quote(
        symbol="NVDA", price=77.0, prev_close=100.0, change_pct=-23.0,
        high_52w=120.0, low_52w=80.0, drawdown_pct=-35.0,
        timestamp="2026-05-19T19:59:00+00:00", source="yahoo", is_stale=False,
    )
    bars_110 = _make_daily_bars("2026-04-01", [100.0] * 10 + [110.0])
    out_rth = eng._build_synthetic_etf_kbars(
        constituent_specs=[("NVDA", 100.0)],
        bars_by_sym={"NVDA": bars_110},
        live_quotes_by_sym={"NVDA": q_rth_today},
        days=30,
        base_prices={"NVDA": 100.0},
        base_nav=100.0,
        cost_basis_nav=None,
        data_source="yahoo",
    )
    assert out_rth["bars"][-1]["time"] == next_et
    assert out_rth["bars"][-1]["open"] == 110.0  # Opened at last.close=110, NOT stale prev_close=100!
    assert out_rth["bars"][-1]["close"] == 111.0

    # Stale yesterday timestamp during RTH MUST NOT append today's bar!
    out_old_ts = eng._build_synthetic_etf_kbars(
        constituent_specs=[("NVDA", 100.0)],
        bars_by_sym={"NVDA": bars_110},
        live_quotes_by_sym={"NVDA": q_rth_old_ts},
        days=30,
        base_prices={"NVDA": 100.0},
        base_nav=100.0,
        cost_basis_nav=None,
        data_source="yahoo",
    )
    assert out_old_ts["bars"][-1]["time"] == bars_110[-1].time

    # After-hours MUST NOT overwrite official close!
    eng.get_market_session = lambda: _frozen_session("after_hours", bars_110[-1].time)  # type: ignore[method-assign]
    q_ah = Quote(
        symbol="NVDA", price=125.0, prev_close=110.0, change_pct=13.6,
        high_52w=130.0, low_52w=80.0, drawdown_pct=-3.8,
        timestamp=f"{bars_110[-1].time}T22:00:00+00:00", source="shioaji_us", is_stale=False,
    )
    out_ah = eng._build_synthetic_etf_kbars(
        constituent_specs=[("NVDA", 100.0)],
        bars_by_sym={"NVDA": bars_110},
        live_quotes_by_sym={"NVDA": q_ah},
        days=30,
        base_prices={"NVDA": 100.0},
        base_nav=100.0,
        cost_basis_nav=None,
        data_source="yahoo",
    )
    assert out_ah["bars"][-1]["close"] == 110.0

    # 4) P2-4: `nav_held=True` hides cost_basis_nav, sets nav_anchored=False, and NEVER rescales candles to 100!
    out_held = eng._build_synthetic_etf_kbars(
        constituent_specs=[("NVDA", 100.0)],
        bars_by_sym={"NVDA": _make_daily_bars("2026-04-01", [100.0, 130.0])},
        live_quotes_by_sym={},
        days=30,
        base_prices={"NVDA": 100.0},
        base_nav=100.0,
        cost_basis_nav=105.0,
        data_source="yahoo",
        nav_held=True,
    )
    assert out_held["bars"][-1]["close"] == 130.0  # NOT rescaled to 100.0!
    assert out_held["nav_anchored"] is False
    assert out_held["cost_basis_nav"] is None
    assert any("即時報價暫時中斷" in w for w in out_held["warnings"])


def test_phase6_r1_p2_5_p2_6_p3_5_p3_6_cache_sync_timeout_404_and_2y_52w(tmp_path: Path, monkeypatch) -> None:
    """Phase 6 R1 MarketData & timeout regressions:
    1) P2-5: K-bar Yahoo fetch updates BOTH `_quote_cache` AND `_last_live_quotes`!
    2) P3-5: 404 bad ticker populates `_kbar_fail_until` so repeat call makes 0 Yahoo requests!
    3) P3-6: 2Y Yahoo payload computes `high_52w` strictly from trailing 1 year (ignoring 2Y-old $999 peak)
       while retaining >252 bars in `_kbar_cache` for 1Y MA60 warmup!
    4) P2-6: Slow future timeout falls back to `<24h` cached real Yahoo bars instead of discarding!
    """
    import time as _t
    import httpx
    from datetime import datetime, timezone

    md = MarketDataProvider(cache_ttl_sec=45, enable_live_yahoo=True, allow_overrides=False)

    # Build synthetic 2Y Yahoo JSON payload: 350 bars, bar 0 (400+ days ago) had $999 peak, last 1Y is $100..$150
    now_ts = int(datetime.now(timezone.utc).timestamp())
    day_sec = 86400
    ts_list = [now_ts - (500 - i) * day_sec for i in range(360)]
    o_list = [999.0 if i == 0 else 120.0 for i in range(360)]
    h_list = [999.0 if i == 0 else 150.0 for i in range(360)]
    l_list = [999.0 if i == 0 else 100.0 for i in range(360)]
    c_list = [999.0 if i == 0 else 140.0 for i in range(360)]
    v_list = [1_000_000] * 360

    yahoo_calls = {"ok": 0, "bad": 0}

    class _Resp:
        def __init__(self, code: int, body: dict):
            self.status_code = code
            self._body = body

        def json(self):
            return self._body

    def _fake_httpx_get(url, params=None, headers=None, timeout=None):
        if "BAD404" in url:
            yahoo_calls["bad"] += 1
            return _Resp(404, {})
        yahoo_calls["ok"] += 1
        assert params is not None and params.get("range") == "2y"
        return _Resp(
            200,
            {
                "chart": {
                    "result": [
                        {
                            "meta": {"regularMarketPrice": 140.0, "chartPreviousClose": 139.0},
                            "timestamp": ts_list,
                            "indicators": {
                                "quote": [
                                    {
                                        "open": o_list,
                                        "high": h_list,
                                        "low": l_list,
                                        "close": c_list,
                                        "volume": v_list,
                                    }
                                ]
                            },
                        }
                    ]
                }
            },
        )

    monkeypatch.setattr(httpx, "get", _fake_httpx_get)

    # P2-5 & P3-6: Fetch via `get_kbars_with_source` -> populates BOTH caches, retains >300 bars, 52W high == 150 (NOT 999!)
    bars, src = md.get_kbars_with_source("NVDA", days=315, allow_synthetic_fallback=False)
    assert src == "yahoo"
    assert len(bars) >= 310
    assert "NVDA" in md._quote_cache
    assert "NVDA" in md._last_live_quotes
    assert md._last_live_quotes["NVDA"][1].high_52w == 150.0  # 2-year-old $999 peak excluded!

    # P3-5: 404 symbol hits Yahoo ONCE, then negative cache blocks repeat calls!
    b_bad1, s_bad1 = md.get_kbars_with_source("BAD404", days=30, allow_synthetic_fallback=False)
    b_bad2, s_bad2 = md.get_kbars_with_source("BAD404", days=30, allow_synthetic_fallback=False)
    assert b_bad1 == [] and s_bad1 == "unavailable"
    assert b_bad2 == [] and s_bad2 == "unavailable"
    assert yahoo_calls["bad"] == 1

    # P2-6: Zero-network cache helper returns `<24h` cached bars even without network!
    cached_b, cached_s = md.get_cached_kbars_no_network("NVDA", days=30, apply_override=False)
    assert cached_s == "yahoo" and len(cached_b) == 30


def test_phase6_r2_splits_timeout_pass2_premarket_and_shared_stitching(
    tmp_path: Path, monkeypatch
) -> None:
    """Phase 6 Round 2 regressions:
    1) R2-P2-1 & P3-4: Timed-out Pass 1 returns `<24h` cached Yahoo bars; Paper Pass 2 with Yahoo
       failing (500) makes ZERO extra Yahoo calls and produces uniform `simulated` bars!
    2) R2-P2-3: 10:1 stock split after creation adjusts BOTH `_compute_etf_virtual_nav_detailed` AND
       `get_custom_etf_kbars` so creation day = 100.00 and +20% post-split on 50% weight = 110.00 (+10%)!
    3) R2 P3-2: Pre-market 09:25 ET quote and >15m stale RTH quote are rejected at 09:31 / 10:00 ET!
    4) R2 P3-3: `get_symbol_kbars_with_source` shares session-safe live RTH & Paper override stitching!
    """
    import time as _t
    import httpx
    from datetime import datetime, timezone
    import backend.engine.strategy_engine as se_mod

    # 1a) R2-P2-1 / P3-4: Actual future timeout in Pass 1 recovers `<24h` cached real Yahoo bars!
    eng_to = _make_paper_engine(tmp_path / "r2_timeout", cash=10_000.0)
    cached_nvda = _make_daily_bars("2026-03-02", [100.0] * 30)
    eng_to.market_data._kbar_cache["NVDA"] = (_t.time() - 500.0, cached_nvda)  # <24h real cache!

    def _slow_kbars(*_a, **_kw):
        _t.sleep(0.25)
        return [], "unavailable"

    monkeypatch.setattr(eng_to.broker, "get_kbars_with_source", _slow_kbars)
    b_map, s_map, overall = eng_to._fetch_etf_constituent_kbars(["NVDA"], 30, timeout_sec=0.05)
    assert overall == "yahoo"
    assert s_map["NVDA"] == "yahoo"
    assert len(b_map["NVDA"]) == 30

    # 1b) R2-P2-1 / P3-4: Paper Pass 2 with `enable_live_yahoo=True` & Yahoo returning 500 makes ZERO Pass-2 Yahoo calls!
    db_p2 = Database(tmp_path / "r2_pass2.db", fixed_mode="paper")
    md_p2 = MarketDataProvider(cache_ttl_sec=45, enable_live_yahoo=True, allow_overrides=True)
    eng_p2 = StrategyEngine(db_p2, md_p2)
    yahoo_500_calls = {"n": 0}

    class _Resp500:
        status_code = 500

        def json(self):
            return {}

    def _fake_500(*_a, **_kw):
        yahoo_500_calls["n"] += 1
        return _Resp500()

    monkeypatch.setattr(httpx, "get", _fake_500)
    b_map2, s_map2, overall2 = eng_p2._fetch_etf_constituent_kbars(["NVDA", "AVGO"], 30)
    assert overall2 == "simulated"
    assert s_map2 == {"NVDA": "simulated", "AVGO": "simulated"}
    assert len(b_map2["NVDA"]) == 30 and len(b_map2["AVGO"]) == 30
    calls_after_fetch = yahoo_500_calls["n"]
    # Calling Pass 2 simulated generator directly MUST make ZERO Yahoo calls!
    eng_p2.market_data.get_simulated_kbars_direct("NVDA", 30, apply_override=False)
    assert yahoo_500_calls["n"] == calls_after_fetch

    # 2) R2-P2-3: 10:1 Stock Split after creation adjusts BOTH virtual_nav AND chart weights/returns!
    eng_sp = _make_paper_engine(tmp_path / "r2_split", cash=50_000.0)
    eng_sp.get_market_session = lambda: _frozen_session("after_hours", "2026-01-15")  # type: ignore[method-assign]
    eng_sp.market_data.set_override("NVDA", 1000.0)
    eng_sp.market_data.set_override("AVGO", 100.0)
    etf_sp = eng_sp.create_custom_etf(
        CreateCustomETFRequest(
            ticker="SPLTEST",
            name="拆股調整測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="split-create-1",
    )
    assert etf_sp["base_prices_date"] == "2026-01-15"

    # Simulate 10:1 split on 2026-02-02: Yahoo restates NVDA history to $100 (creation) -> $120 (+20%); AVGO flat $100
    eng_sp.get_market_session = lambda: _frozen_session("after_hours", "2026-03-05")  # type: ignore[method-assign]
    nvda_split_bars = _make_daily_bars("2026-01-15", [100.0] * 15 + [120.0] * 15)
    avgo_flat_bars = _make_daily_bars("2026-01-15", [100.0] * 30)
    eng_sp.market_data._kbar_cache["NVDA"] = (_t.time(), nvda_split_bars)
    eng_sp.market_data._kbar_cache["AVGO"] = (_t.time(), avgo_flat_bars)
    eng_sp.market_data._split_cache["NVDA"] = (_t.time(), [("2026-02-02", 10.0)])
    eng_sp.market_data.set_override("NVDA", 120.0)
    eng_sp.market_data.set_override("AVGO", 100.0)

    k_sp = eng_sp.get_custom_etf_kbars(etf_sp["id"], days=30)
    assert k_sp is not None
    assert k_sp["virtual_nav"] == pytest.approx(110.0, abs=0.05)       # Exact +10%, NOT 56!
    assert k_sp["bars"][0]["close"] == pytest.approx(100.0, abs=0.05)  # Creation day = 100, NOT 55!
    assert k_sp["bars"][-1]["close"] == pytest.approx(110.0, abs=0.05)
    assert k_sp["stats"]["period_return_pct"] == pytest.approx(10.0, abs=0.1)
    assert k_sp["uses_base_prices"] is True

    # 3) R2 P3-2: Pre-market 09:25 ET quote & >15m stale RTH quote are rejected!
    # 2026-05-20 is EDT (UTC-4): 09:25 ET = 13:25 UTC, 09:31 ET = 13:31 UTC, 10:00 ET = 14:00 UTC
    rth_sess = _frozen_session("rth", "2026-05-20")
    base_bars = _make_daily_bars("2026-04-01", [100.0] * 10 + [110.0])
    q_premarket = Quote(
        symbol="NVDA", price=110.0, prev_close=100.0, change_pct=0.0,
        high_52w=120.0, low_52w=80.0, drawdown_pct=-8.0,
        timestamp="2026-05-20T13:25:00+00:00", source="yahoo", is_stale=False,
    )
    stitched_pm = eng_sp.stitch_live_quote_into_kbars(
        base_bars, q_premarket, rth_sess, now_utc=datetime(2026, 5, 20, 13, 31, tzinfo=timezone.utc)
    )
    assert stitched_pm[-1].time == base_bars[-1].time  # Pre-market 09:25 ET rejected at 09:31 ET!

    q_old_rth = Quote(
        symbol="NVDA", price=112.0, prev_close=110.0, change_pct=1.8,
        high_52w=120.0, low_52w=80.0, drawdown_pct=-6.0,
        timestamp="2026-05-20T13:31:00+00:00", source="shioaji_us", is_stale=False,
    )
    stitched_stale = eng_sp.stitch_live_quote_into_kbars(
        base_bars, q_old_rth, rth_sess, now_utc=datetime(2026, 5, 20, 14, 0, tzinfo=timezone.utc)  # 29m old > 15m!
    )
    assert stitched_stale[-1].time == base_bars[-1].time  # Stale >15m quote rejected!

    # 4) R2 P3-3: Single-symbol `get_symbol_kbars_with_source` stitches Paper RTH override onto TODAY without mutating yesterday!
    eng_sp.get_market_session = lambda: _frozen_session("rth", "2026-05-20")  # type: ignore[method-assign]
    eng_sp.market_data._kbar_cache["NVDA"] = (_t.time(), base_bars)
    eng_sp.market_data.set_override("NVDA", 118.0)
    _q, sym_bars, sym_src = eng_sp.get_symbol_kbars_with_source("NVDA", days=30)
    assert sym_src == "yahoo"
    assert sym_bars[-2].time == base_bars[-1].time
    assert sym_bars[-2].close == 110.0  # Yesterday untouched!
    assert sym_bars[-1].time == "2026-05-20"
    assert sym_bars[-1].open == 110.0
    assert sym_bars[-1].close == 118.0


def test_phase6_r3_p2_persistent_splits_restart_rebase_guard_legacy_migration_and_aged_split(
    tmp_path: Path, monkeypatch
) -> None:
    """Phase 6 Round 3 P2 regressions (Opus 5.5 explicit test cases):
    1) R3-P2-1 Trace A: Restart with empty split cache while Yahoo is down -> live NAV is held as unverified
       (`nav_verified=False`, NOT 56!) and weight edit (`update_custom_etf`) is BLOCKED (`ValueError`)!
       Once Yahoo recovers, split persists in SQLite and weight edit succeeds with exact `base_nav=110.0`!
    2) R3-P2-1 Trace B: Split aged >2y out of Yahoo's latest `events.splits` response -> SQLite merge-only
       store retains the older split so NAV & K-line stay at 110.0 forever (NEVER dropping to 56)!
    3) R3-P2-2: Legacy ETF row in SQLite with empty `base_prices_date` -> startup migration backfills
       `base_prices_date` BEFORE any trade fill or rename overwrites `updated_at`; subsequent fill & rename
       after a split NEVER cancels the split adjustment!
    """
    import json as _json
    import httpx
    from datetime import datetime, timezone

    db_file = tmp_path / "r3_splits.db"
    quotes_t0 = {"NVDA": 1000.0, "AVGO": 100.0}
    # Use a real persistent file DB on shioaji_live so we can restart against the exact same SQLite files!
    db1 = Database(db_file, fixed_mode="shioaji_live")
    s1 = db1.get_settings()
    s1.broker_type = "shioaji_live"
    s1.shioaji_simulation = False
    db1.save_settings(s1)
    md1 = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    eng1 = StrategyEngine(db1, md1)
    broker1 = FakeLiveAsyncBroker(quotes_t0, default_timestamp="2026-01-15T20:00:00+00:00")
    eng1.broker = broker1
    eng1.get_market_session = lambda: _frozen_session("after_hours", "2026-01-15")  # type: ignore[method-assign]

    etf_a = eng1.create_custom_etf(
        CreateCustomETFRequest(
            ticker="SPLITLIVE",
            name="拆股持久化與防呆測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r3-live-create-a",
    )
    etf_b = eng1.create_custom_etf(
        CreateCustomETFRequest(
            ticker="AGED2Y",
            name="兩年舊拆股保留測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r3-live-create-b",
    )
    assert etf_a["base_prices_date"] == "2026-01-15"

    # ---------- Case 1 (Trace A): Restart on 2026-03-05 while Yahoo is DOWN (500) ----------
    # NVDA split 10:1 on 2026-02-02 and now trades at 120 (+20% post-split); AVGO = 100 -> true NAV = 110!
    class _Resp:
        def __init__(self, code: int, body: dict):
            self.status_code = code
            self._body = body

        def json(self):
            return self._body

    monkeypatch.setattr(httpx, "get", lambda *_a, **_kw: _Resp(500, {}))

    db2 = Database(db_file, fixed_mode="shioaji_live")
    md2 = MarketDataProvider(enable_live_yahoo=True, allow_overrides=False)
    eng2 = StrategyEngine(db2, md2)
    eng2.broker = FakeLiveAsyncBroker(
        {"NVDA": 120.0, "AVGO": 100.0}, default_timestamp="2026-03-05T20:00:00+00:00"
    )
    eng2.get_market_session = lambda: _frozen_session("after_hours", "2026-03-05")  # type: ignore[method-assign]

    # Unverified split -> NAV MUST be held at 100.0 (NOT corrupted 56.0!) and flagged nav_verified=False!
    enriched_down = eng2.list_custom_etfs()
    row_a_down = next(e for e in enriched_down if e["id"] == etf_a["id"])
    assert row_a_down["nav_verified"] is False
    assert row_a_down["virtual_nav"] == pytest.approx(100.0, abs=0.01)
    assert "拆合股" in row_a_down["nav_unverified_reason"]

    # Editing weights while Yahoo split sync is unverified MUST be BLOCKED (never saves base_nav=56)!
    with pytest.raises(ValueError, match="拆合股驗證"):
        eng2.update_custom_etf(
            etf_a["id"],
            UpdateCustomETFRequest(
                constituents=[
                    CustomETFConstituentInput(symbol="NVDA", target_weight_pct=60.0),
                    CustomETFConstituentInput(symbol="AVGO", target_weight_pct=40.0),
                ]
            ),
        )
    persisted_a = db2.get_custom_etf(etf_a["id"])
    assert persisted_a is not None
    assert persisted_a.base_nav == pytest.approx(100.0, abs=0.01)
    assert persisted_a.base_prices_date == "2026-01-15"

    # Now Yahoo recovers on 2026-03-05 with NVDA's 10:1 split on 2026-02-02!
    md2._kbar_fail_until.clear()
    split_ts = int(datetime(2026, 2, 2, 15, 0, tzinfo=timezone.utc).timestamp())
    bar_ts_1 = int(datetime(2026, 1, 15, 16, 0, tzinfo=timezone.utc).timestamp())
    bar_ts_2 = int(datetime(2026, 3, 5, 16, 0, tzinfo=timezone.utc).timestamp())

    def _yahoo_with_split(url, params=None, headers=None, timeout=None):
        is_nvda = "/NVDA" in url
        c_list = [100.0, 120.0] if is_nvda else [100.0, 100.0]
        ev = (
            {"splits": {str(split_ts): {"date": split_ts, "numerator": 10, "denominator": 1}}}
            if is_nvda
            else {}
        )
        return _Resp(
            200,
            {
                "chart": {
                    "result": [
                        {
                            "meta": {
                                "regularMarketPrice": c_list[-1],
                                "chartPreviousClose": c_list[0],
                                "regularMarketTime": bar_ts_2,
                            },
                            "timestamp": [bar_ts_1, bar_ts_2],
                            "indicators": {
                                "quote": [
                                    {
                                        "open": c_list,
                                        "high": c_list,
                                        "low": c_list,
                                        "close": c_list,
                                        "volume": [1_000_000, 1_000_000],
                                    }
                                ]
                            },
                            "events": ev,
                        }
                    ]
                }
            },
        )

    monkeypatch.setattr(httpx, "get", _yahoo_with_split)
    updated_a = eng2.update_custom_etf(
        etf_a["id"],
        UpdateCustomETFRequest(
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=60.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=40.0),
            ]
        ),
    )
    assert updated_a is not None
    assert updated_a["nav_verified"] is True
    assert updated_a["base_nav"] == pytest.approx(110.0, abs=0.05)  # Exact +10%, NOT 56!
    assert updated_a["base_prices_date"] == "2026-03-05"

    # ---------- Case 2 (Trace B): >2 years later (2028-04-05), Yahoo `range=2y` drops 2026-02-02 split! ----------
    bar_2028_1 = int(datetime(2028, 4, 4, 16, 0, tzinfo=timezone.utc).timestamp())
    bar_2028_2 = int(datetime(2028, 4, 5, 16, 0, tzinfo=timezone.utc).timestamp())

    def _yahoo_2028_no_old_split(url, params=None, headers=None, timeout=None):
        is_nvda = "/NVDA" in url
        c_list = [120.0, 120.0] if is_nvda else [100.0, 100.0]
        return _Resp(
            200,
            {
                "chart": {
                    "result": [
                        {
                            "meta": {
                                "regularMarketPrice": c_list[-1],
                                "chartPreviousClose": c_list[0],
                                "regularMarketTime": bar_2028_2,
                            },
                            "timestamp": [bar_2028_1, bar_2028_2],
                            "indicators": {
                                "quote": [
                                    {
                                        "open": c_list,
                                        "high": c_list,
                                        "low": c_list,
                                        "close": c_list,
                                        "volume": [1_000_000, 1_000_000],
                                    }
                                ]
                            },
                            "events": {},  # 2026-02-02 split aged out of `range=2y`!
                        }
                    ]
                }
            },
        )

    monkeypatch.setattr(httpx, "get", _yahoo_2028_no_old_split)
    db3 = Database(db_file, fixed_mode="shioaji_live")
    md3 = MarketDataProvider(enable_live_yahoo=True, allow_overrides=False)
    eng3 = StrategyEngine(db3, md3)
    broker3 = FakeLiveAsyncBroker(
        {"NVDA": 120.0, "AVGO": 100.0}, default_timestamp="2028-04-05T20:00:00+00:00"
    )
    broker3.get_kbars_with_source = lambda sym, days=120, **kw: md3.get_kbars_with_source(  # type: ignore[method-assign]
        sym, days=days, allow_synthetic_fallback=False, apply_override=False
    )
    eng3.broker = broker3
    eng3.get_market_session = lambda: _frozen_session("after_hours", "2028-04-05")  # type: ignore[method-assign]

    # Fetch 2028 K-bars (which hits Yahoo with empty `events={}`) -> persisted 2026-02-02 split MUST survive!
    k_b = eng3.get_custom_etf_kbars(etf_b["id"], days=30)
    assert k_b is not None
    assert k_b["nav_verified"] is True
    assert k_b["virtual_nav"] == pytest.approx(110.0, abs=0.05)  # NEVER drops to 56!
    assert k_b["bars"][-1]["close"] == pytest.approx(110.0, abs=0.05)

    # ---------- Case 3 (R3-P2-2): Older legacy ETF without `base_prices_date` receives fill & rename after split! ----------
    leg_db_path = tmp_path / "r3_legacy.db"
    db_leg_init = Database(leg_db_path, fixed_mode="shioaji_live")
    s_leg = db_leg_init.get_settings()
    s_leg.broker_type = "shioaji_live"
    s_leg.shioaji_simulation = False
    db_leg_init.save_settings(s_leg)
    legacy_payload = {
        "id": "etf-legacy-001",
        "ticker": "LEGETF",
        "name": "舊版無基準日ETF",
        "theme_id": "custom",
        "theme_label": "自訂",
        "bipartisan_thesis": "",
        "broker_mode": "shioaji_live",
        "slippage_limit_pct": 0.5,
        "constituents": [
            {"symbol": "NVDA", "name_zh": "輝達", "role": "", "target_weight_pct": 50.0, "shares": 0},
            {"symbol": "AVGO", "name_zh": "博通", "role": "", "target_weight_pct": 50.0, "shares": 0},
        ],
        "base_nav": 100.0,
        "base_prices": {"NVDA": 1000.0, "AVGO": 100.0},
        # Legacy row has NO `base_prices_date`!
        "created_at": "2026-12-01T16:00:00+00:00",
        "updated_at": "2026-12-01T16:00:00+00:00",
    }
    with db_leg_init._tx() as conn:
        conn.execute(
            "INSERT INTO custom_etfs(id, ticker, data, created_at, updated_at) VALUES (?, ?, ?, ?, ?)",
            (
                "etf-legacy-001",
                "LEGETF",
                _json.dumps(legacy_payload),
                "2026-12-01T16:00:00+00:00",
                "2026-12-01T16:00:00+00:00",
            ),
        )

    # Reopen DB -> migration MUST persist `base_prices_date == "2026-12-01"` BEFORE any write!
    db_leg = Database(leg_db_path, fixed_mode="shioaji_live")
    migrated_etf = db_leg.get_custom_etf("etf-legacy-001")
    assert migrated_etf is not None
    assert migrated_etf.base_prices_date == "2026-12-01"
    assert migrated_etf.base_prices_date_inferred is True

    # Persist 10:1 NVDA split on 2027-02-01 (synced on 2027-02-15)
    db_leg.merge_stock_splits("NVDA", [("2027-02-01", 10.0)], "2027-02-15")
    db_leg.merge_stock_splits("AVGO", [], "2027-02-15")
    md_leg = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    eng_leg = StrategyEngine(db_leg, md_leg)
    broker_leg = FakeLiveAsyncBroker(
        {"NVDA": 120.0, "AVGO": 100.0}, default_timestamp="2027-02-10T16:00:00+00:00"
    )
    broker_leg.attach(eng_leg)
    pools_leg = db_leg.get_pools()
    pools_leg.broker_cash_usd = 50_000.0
    db_leg.save_pools(pools_leg)
    eng_leg.get_market_session = lambda: _frozen_session("rth", "2027-02-10")  # type: ignore[method-assign]

    # Execute a trade fill AND a rename on 2027-02-10 (moving `updated_at` past the 2027-02-01 split!)
    tr_leg = eng_leg.trade_custom_etf(
        "etf-legacy-001",
        TradeCustomETFRequest(action="BUY", budget_usd=2_000.0),
        idempotency_key="r3-leg-buy-1",
    )
    for leg in tr_leg["legs"]:
        if leg.get("order") and leg["order"].get("broker_order_id"):
            bid = leg["order"]["broker_order_id"]
            broker_leg.statuses[bid].status = "filled"
            broker_leg.statuses[bid].filled_qty = leg["quantity"]
            broker_leg.statuses[bid].avg_fill_price = broker_leg._quotes[leg["symbol"]]
    eng_leg.sync_broker_orders()
    renamed_leg = eng_leg.update_custom_etf(
        "etf-legacy-001", UpdateCustomETFRequest(name="舊版ETF改名後")
    )
    assert renamed_leg is not None
    assert renamed_leg["base_prices_date"] == "2026-12-01"  # Preserved across fill & rename!
    assert renamed_leg["nav_verified"] is True
    assert renamed_leg["virtual_nav"] == pytest.approx(110.0, abs=0.05)  # NEVER drops to 56!


def test_phase6_r3_p3_preopen_exdate_held_split_costline_and_single_stock_no_double_yahoo(
    tmp_path: Path, monkeypatch
) -> None:
    """Phase 6 Round 3 P3 regressions:
    1) R3-P3-1: ETF created at 01:00 ET (14:00 TW) on split ex-date records previous trading day (`2026-01-30`),
       so the `2026-02-02` ex-date 10:1 split IS applied!
    2) R3-P3-2: Held constituent whose shares predate a split hides `cost_basis_nav` (`None`) with a clear warning
       instead of plotting a distorted 196 cost line!
    3) R3-P3-3: Paper single-stock `get_symbol_kbars_with_source` during a Yahoo outage makes ONLY ONE Yahoo
       fetch attempt (2 hosts max, NEVER a 2nd attempt from `_synthetic_kbars` or `get_quote`)!
    """
    import time as _t
    import httpx
    from datetime import datetime, timezone
    from backend.engine.market_hours import get_us_market_session

    # 1) R3-P3-1: Create ETF at 14:00 TW = 01:00 ET on ex-date Mon 2026-02-02 (06:00 UTC)
    eng = _make_paper_engine(tmp_path / "r3_p3", cash=50_000.0)
    exdate_0100_et = get_us_market_session(datetime(2026, 2, 2, 6, 0, tzinfo=timezone.utc))
    assert exdate_0100_et.et_date_str == "2026-02-02"
    assert exdate_0100_et.effective_et_date_str == "2026-01-30"
    eng.get_market_session = lambda: exdate_0100_et  # type: ignore[method-assign]
    eng.market_data.set_override("NVDA", 1000.0)
    eng.market_data.set_override("AVGO", 100.0)
    etf = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="EXDATE1",
            name="除權日盤前建立測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r3-exdate-1",
    )
    assert etf["base_prices_date"] == "2026-01-30"

    # Simulate holding 5 NVDA @ 1000 + 50 AVGO @ 100 (cost $10,000) before the split
    raw_etf = eng.db.get_custom_etf(etf["id"])
    assert raw_etf is not None
    for c in raw_etf.constituents:
        if c.symbol == "NVDA":
            c.shares = 5
            c.avg_cost = 1000.0
            c.total_cost_basis = 5000.0
        else:
            c.shares = 50
            c.avg_cost = 100.0
            c.total_cost_basis = 5000.0
    eng.db.save_custom_etf(raw_etf)

    # After 09:30 ET on ex-date 2026-02-02: NVDA splits 10:1 and trades at 120 (+20%)
    eng.get_market_session = lambda: _frozen_session("after_hours", "2026-02-02")  # type: ignore[method-assign]
    eng.db.merge_stock_splits("NVDA", [("2026-02-02", 10.0)], "2026-02-02")
    eng.db.merge_stock_splits("AVGO", [], "2026-02-02")
    eng.market_data.set_split_store(eng.db)
    eng.market_data._kbar_cache["NVDA"] = (_t.time(), _make_daily_bars("2026-01-15", [100.0] * 12 + [120.0]))
    eng.market_data._kbar_cache["AVGO"] = (_t.time(), _make_daily_bars("2026-01-15", [100.0] * 13))
    eng.market_data.set_override("NVDA", 120.0)
    eng.market_data.set_override("AVGO", 100.0)

    k_res = eng.get_custom_etf_kbars(etf["id"], days=30)
    assert k_res is not None
    # R3-P3-1: Ex-date split WAS applied -> NAV == 110.0!
    assert k_res["virtual_nav"] == pytest.approx(110.0, abs=0.05)
    # R3-P3-2: Unreconciled held post-split shares MUST hide distorted cost_basis_nav (None, NOT 196!) with warning!
    assert k_res["cost_basis_nav"] is None
    assert any("拆合股" in w and "持倉成本" in w for w in k_res["warnings"])

    # 3) R3-P3-3: Paper single-stock chart contacts Yahoo ONLY ONCE (1 failover pair = 2 host tries, NOT 4!)
    db_s = Database(tmp_path / "r3_single_yahoo.db", fixed_mode="paper")
    md_s = MarketDataProvider(cache_ttl_sec=45, enable_live_yahoo=True, allow_overrides=True)
    eng_s = StrategyEngine(db_s, md_s)
    fetch_calls = {"n": 0}

    def _fail_fetch(sym: str, **_kw):
        fetch_calls["n"] += 1
        md_s._kbar_fail_until[sym.upper()] = _t.monotonic() + 30.0
        return None

    monkeypatch.setattr(md_s, "_fetch_yahoo_quote", _fail_fetch)
    _q, s_bars, s_src = eng_s.get_symbol_kbars_with_source("NVDA", days=30)
    assert s_src == "simulated"
    assert len(s_bars) == 30
    assert fetch_calls["n"] == 1  # Strictly ONE Yahoo attempt during outage (never 2!)


def test_phase6_r4_p2_delisted_404_removal_stale_quote_rebase_and_late_split(
    tmp_path: Path, monkeypatch
) -> None:
    """Phase 6 Round 4 P2 regressions (all 3 explicit Opus 5.5 test scenarios):
    1) R4-P2-1a: Removing a constituent whose Yahoo market date has stopped advancing (acquired/halted on
       2027-03-10, checked on 2027-03-11 -> HTTP 200 advances sync check date -> NAV verified & removal succeeds!).
    2) R4-P2-1b: Removing a Yahoo 404 constituent requires explicit `allow_unverified_removal=True`, then
       succeeds cleanly using its last known price without locking the ETF!
    3) R4-P2-2 Trace A: Rebase AND creation with a pre-split stale quote (`timestamp=2026-01-30`) after 09:30 ET
       on ex-date `2026-02-02` when the 10:1 split is already known -> NAV stays 100.0 (NOT 550!), per-symbol
       base date records `2026-01-30` for NVDA & `2026-02-02` for AVGO, and once NVDA trades post-split at 120
       the 10:1 split IS applied (`NAV == 112.0`)!
    4) R4-P2-2 Trace B: Split that appears ONLY in the 2nd Yahoo response of the day -> 1st response has no
       split (live vs Yahoo price divergence blocks rebase!), then 2nd response has the 10:1 split ->
       `update_custom_etf` force-refetches splits and saves exact `base_nav == 110.0`!
    """
    import httpx
    from datetime import datetime, timezone

    class _Resp:
        def __init__(self, code: int, body: dict):
            self.status_code = code
            self._body = body

        def json(self):
            return self._body

    def _make_yahoo_payload(price: float, bar_ts: list[int], closes: list[float], rmt_ts: int, splits: dict | None = None):
        return _Resp(
            200,
            {
                "chart": {
                    "result": [
                        {
                            "meta": {
                                "regularMarketPrice": price,
                                "chartPreviousClose": closes[0],
                                "regularMarketTime": rmt_ts,
                            },
                            "timestamp": bar_ts,
                            "indicators": {
                                "quote": [
                                    {
                                        "open": closes,
                                        "high": closes,
                                        "low": closes,
                                        "close": closes,
                                        "volume": [1_000_000] * len(closes),
                                    }
                                ]
                            },
                            "events": {"splits": splits} if splits else {},
                        }
                    ]
                }
            },
        )

    # ---------- Case 1 & 2 (R4-P2-1): Acquired/halted ticker (stopped 2027-03-10) + 404 ticker removal ----------
    db1 = Database(tmp_path / "r4_delist.db", fixed_mode="shioaji_live")
    s1 = db1.get_settings()
    s1.broker_type = "shioaji_live"
    s1.shioaji_simulation = False
    db1.save_settings(s1)
    md1 = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    eng1 = StrategyEngine(db1, md1)
    broker1 = FakeLiveAsyncBroker(
        {"NVDA": 100.0, "AVGO": 100.0, "ACQD": 50.0, "GONE404": 40.0},
        default_timestamp="2027-03-10T20:00:00+00:00",
    )
    eng1.broker = broker1
    eng1.get_market_session = lambda: _frozen_session("after_hours", "2027-03-10")  # type: ignore[method-assign]

    etf_del = eng1.create_custom_etf(
        CreateCustomETFRequest(
            ticker="DELTEST",
            name="下市與404移除測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=40.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=30.0),
                CustomETFConstituentInput(symbol="ACQD", target_weight_pct=20.0),
                CustomETFConstituentInput(symbol="GONE404", target_weight_pct=10.0),
            ],
        ),
        idempotency_key="r4-delist-create",
    )

    # Advance to next trading day 2027-03-11:
    # - ACQD stopped trading on 2027-03-10 (Yahoo returns 200 with 2027-03-10 bar & rmt!)
    # - GONE404 returns HTTP 404!
    ts_mar10 = int(datetime(2027, 3, 10, 20, 0, tzinfo=timezone.utc).timestamp())
    ts_mar11 = int(datetime(2027, 3, 11, 20, 0, tzinfo=timezone.utc).timestamp())

    def _yahoo_delist(url, params=None, headers=None, timeout=None):
        if "/GONE404" in url:
            return _Resp(404, {})
        if "/ACQD" in url:
            return _make_yahoo_payload(50.0, [ts_mar10], [50.0], ts_mar10)
        return _make_yahoo_payload(100.0, [ts_mar10, ts_mar11], [100.0, 100.0], ts_mar11)

    monkeypatch.setattr(httpx, "get", _yahoo_delist)
    md1.enable_live_yahoo = True
    broker1.default_timestamp = "2027-03-11T20:00:00+00:00"
    broker1._timestamps["ACQD"] = "2027-03-10T20:00:00+00:00"
    broker1._timestamps["GONE404"] = "2027-03-10T20:00:00+00:00"
    eng1.get_market_session = lambda: _frozen_session("after_hours", "2027-03-11")  # type: ignore[method-assign]

    # First verify ACQD (HTTP 200 with frozen 2027-03-10 market date) syncs cleanly to check date 2027-03-11!
    md1.ensure_splits_synced_bounded(["NVDA", "AVGO", "ACQD", "GONE404"], "2027-03-11", force_refetch=True)
    _, acqd_ok = md1.get_split_factor_checked("ACQD", "2027-03-10", required_et_date="2027-03-11")
    assert acqd_ok is True
    assert md1.is_symbol_not_found("GONE404") is True

    # Removing BOTH ACQD and GONE404 without allow_unverified_removal=True MUST reject GONE404 with clear 404 hint!
    with pytest.raises(ValueError, match="404"):
        eng1.update_custom_etf(
            etf_del["id"],
            UpdateCustomETFRequest(
                constituents=[
                    CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                    CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
                ],
                allow_unverified_removal=False,
            ),
        )

    # With explicit allow_unverified_removal=True -> removes BOTH ACQD & GONE404 cleanly!
    res_rm = eng1.update_custom_etf(
        etf_del["id"],
        UpdateCustomETFRequest(
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
            allow_unverified_removal=True,
        ),
    )
    assert res_rm is not None
    assert [c["symbol"] for c in res_rm["constituents"]] == ["NVDA", "AVGO"]
    assert res_rm["nav_verified"] is True
    assert res_rm["base_nav"] == pytest.approx(100.0, abs=0.05)

    # ---------- Case 3 (R4-P2-2 Trace A): Rebase & creation with stale Friday pre-split quote on ex-date ----------
    db2 = Database(tmp_path / "r4_stale_exdate.db", fixed_mode="shioaji_live")
    s2 = db2.get_settings()
    s2.broker_type = "shioaji_live"
    s2.shioaji_simulation = False
    db2.save_settings(s2)
    md2 = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    eng2 = StrategyEngine(db2, md2)
    broker2 = FakeLiveAsyncBroker(
        {"NVDA": 1000.0, "AVGO": 100.0},
        default_timestamp="2026-01-15T20:00:00+00:00",
    )
    eng2.broker = broker2
    eng2.get_market_session = lambda: _frozen_session("after_hours", "2026-01-15")  # type: ignore[method-assign]

    etf_st = eng2.create_custom_etf(
        CreateCustomETFRequest(
            ticker="STALEEX",
            name="舊報價除權日重設測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r4-stale-create",
    )

    # At 09:35 ET on Mon 2026-02-02 (10:1 ex-date): Yahoo ALREADY knows 10:1 split and trades at 120,
    # but NVDA on Shioaji hasn't traded yet -> returns Friday's stale pre-split 1000 (timestamp=2026-01-30)!
    ts_jan15 = int(datetime(2026, 1, 15, 20, 0, tzinfo=timezone.utc).timestamp())
    ts_feb02_open = int(datetime(2026, 2, 2, 14, 35, tzinfo=timezone.utc).timestamp())
    ts_split = int(datetime(2026, 2, 2, 14, 30, tzinfo=timezone.utc).timestamp())

    def _yahoo_known_split(url, params=None, headers=None, timeout=None):
        if "/NVDA" in url:
            return _make_yahoo_payload(
                120.0,
                [ts_jan15, ts_feb02_open],
                [100.0, 120.0],
                ts_feb02_open,
                splits={str(ts_split): {"date": ts_split, "numerator": 10, "denominator": 1}},
            )
        return _make_yahoo_payload(100.0, [ts_jan15, ts_feb02_open], [100.0, 100.0], ts_feb02_open)

    monkeypatch.setattr(httpx, "get", _yahoo_known_split)
    md2.enable_live_yahoo = True
    eng2.get_market_session = lambda: _frozen_session("rth", "2026-02-02")  # type: ignore[method-assign]
    broker2._quotes["NVDA"] = 1000.0
    broker2._timestamps["NVDA"] = "2026-01-30T21:00:00+00:00"  # Friday 16:00 ET stale pre-split!
    broker2._stale["NVDA"] = True
    broker2._quotes["AVGO"] = 100.0
    broker2._timestamps["AVGO"] = "2026-02-02T14:35:00+00:00"  # Monday 09:35 ET live!
    broker2._stale["AVGO"] = False

    # Sync Yahoo -> split is known!
    md2.ensure_splits_synced_bounded(["NVDA", "AVGO"], "2026-02-02", force_refetch=True)
    list_pre = eng2.list_custom_etfs()
    row_st = next(e for e in list_pre if e["id"] == etf_st["id"])
    assert row_st["nav_verified"] is True
    assert row_st["virtual_nav"] == pytest.approx(100.0, abs=0.05)  # NOT 550.0!

    # Edit weights 60/40 while NVDA quote is still Friday's stale 1000 -> saves base_nav=100 & per-symbol dates!
    reb_st = eng2.update_custom_etf(
        etf_st["id"],
        UpdateCustomETFRequest(
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=60.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=40.0),
            ]
        ),
    )
    assert reb_st is not None
    assert reb_st["base_nav"] == pytest.approx(100.0, abs=0.05)  # NOT 550.0!
    assert reb_st["base_prices_dates"]["NVDA"] == "2026-01-30"
    assert reb_st["base_prices_dates"]["AVGO"] == "2026-02-02"

    # Also test creating a brand-new ETF at 09:35 ET with Friday's stale NVDA quote!
    etf_new_st = eng2.create_custom_etf(
        CreateCustomETFRequest(
            ticker="NEWSTALE",
            name="開盤後舊報價建倉測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r4-new-stale-create",
    )
    assert etf_new_st["base_prices_dates"]["NVDA"] == "2026-01-30"
    assert etf_new_st["base_prices_dates"]["AVGO"] == "2026-02-02"

    # 5 minutes later (09:40 ET), NVDA trades post-split at 120 -> 10:1 split IS applied to BOTH ETFs!
    broker2._quotes["NVDA"] = 120.0
    broker2._timestamps["NVDA"] = "2026-02-02T14:40:00+00:00"
    broker2._stale["NVDA"] = False
    after_rows = {e["id"]: e for e in eng2.list_custom_etfs()}
    # 60% NVDA (+20%) + 40% AVGO (0%) = 112.0!
    assert after_rows[etf_st["id"]]["virtual_nav"] == pytest.approx(112.0, abs=0.05)
    # 50% NVDA (+20%) + 50% AVGO (0%) = 110.0!
    assert after_rows[etf_new_st["id"]]["virtual_nav"] == pytest.approx(110.0, abs=0.05)

    # ---------- Case 4 (R4-P2-2 Trace B): Split appears ONLY in 2nd Yahoo response of the day! ----------
    db3 = Database(tmp_path / "r4_late_split.db", fixed_mode="shioaji_live")
    s3 = db3.get_settings()
    s3.broker_type = "shioaji_live"
    s3.shioaji_simulation = False
    db3.save_settings(s3)
    md3 = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    eng3 = StrategyEngine(db3, md3)
    broker3 = FakeLiveAsyncBroker(
        {"NVDA": 1000.0, "AVGO": 100.0},
        default_timestamp="2026-01-15T20:00:00+00:00",
    )
    eng3.broker = broker3
    eng3.get_market_session = lambda: _frozen_session("after_hours", "2026-01-15")  # type: ignore[method-assign]

    etf_late = eng3.create_custom_etf(
        CreateCustomETFRequest(
            ticker="LATESPL",
            name="Yahoo延遲發布拆股測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r4-late-create",
    )

    eng3.get_market_session = lambda: _frozen_session("rth", "2026-02-02")  # type: ignore[method-assign]
    broker3._quotes["NVDA"] = 120.0  # Shioaji already post-split!
    broker3._timestamps["NVDA"] = "2026-02-02T14:35:00+00:00"
    broker3._quotes["AVGO"] = 100.0
    broker3._timestamps["AVGO"] = "2026-02-02T14:35:00+00:00"

    yahoo_phase = {"nvda_calls": 0, "publish_split": False}

    def _yahoo_late_split(url, params=None, headers=None, timeout=None):
        if "/NVDA" in url:
            yahoo_phase["nvda_calls"] += 1
            if not yahoo_phase["publish_split"]:
                # 1st response of day: has today's market time, NO split event yet (still quoting 1000 pre-split)!
                return _make_yahoo_payload(1000.0, [ts_jan15, ts_feb02_open], [1000.0, 1000.0], ts_feb02_open)
            # 2nd response of day: Yahoo publishes the 10:1 split and post-split $120 price!
            return _make_yahoo_payload(
                120.0,
                [ts_jan15, ts_feb02_open],
                [100.0, 120.0],
                ts_feb02_open,
                splits={str(ts_split): {"date": ts_split, "numerator": 10, "denominator": 1}},
            )
        return _make_yahoo_payload(100.0, [ts_jan15, ts_feb02_open], [100.0, 100.0], ts_feb02_open)

    monkeypatch.setattr(httpx, "get", _yahoo_late_split)
    md3.enable_live_yahoo = True
    # 1st check marks synced_et_date == "2026-02-02" WITHOUT the split!
    md3.ensure_splits_synced_bounded(["NVDA", "AVGO"], "2026-02-02", force_refetch=False)
    assert yahoo_phase["nvda_calls"] == 1

    # Attempt rebase while Yahoo STILL hasn't published split -> live $120 vs Yahoo $1000 MUST BLOCK rebase!
    with pytest.raises(ValueError, match="差距達"):
        eng3.update_custom_etf(
            etf_late["id"],
            UpdateCustomETFRequest(
                constituents=[
                    CustomETFConstituentInput(symbol="NVDA", target_weight_pct=60.0),
                    CustomETFConstituentInput(symbol="AVGO", target_weight_pct=40.0),
                ]
            ),
        )
    assert db3.get_custom_etf(etf_late["id"]).base_nav == pytest.approx(100.0, abs=0.01)

    # Now Yahoo publishes the split in the next response -> rebase ALWAYS force-refetches even though
    # synced_et_date is ALREADY "2026-02-02", discovers the 10:1 split, and saves exact base_nav == 110.0!
    yahoo_phase["publish_split"] = True
    ok_late = eng3.update_custom_etf(
        etf_late["id"],
        UpdateCustomETFRequest(
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=60.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=40.0),
            ]
        ),
    )
    assert ok_late is not None
    assert ok_late["base_nav"] == pytest.approx(110.0, abs=0.05)


def test_phase6_r4_p3_rollover_throttle_cached_single_stock_date_correction_and_lazy_db_write(
    tmp_path: Path, monkeypatch
) -> None:
    """Phase 6 Round 4 P3 regressions:
    1) R4-P3-1: Rollover split refetches are throttled to <= 1 per symbol per 60s when sync date lags.
    2) R4-P3-2: Paper single-stock chart with 20m-old cached Yahoo bars + Yahoo outage makes strictly ONE
       Yahoo call (skips `broker.get_quote` network hit because `_kbar_fail_until` is active!).
    3) R4-P3-3: Yahoo correcting a split date (2026-02-02 -> 2026-02-03, same 10:1 ratio) replaces the old
       row instead of double-counting factor to 100x!
    4) R4-P3-4: Unchanged repeated Yahoo fetches on the same day trigger ZERO redundant SQLite writes!
    """
    import time as _t
    import httpx
    from datetime import datetime, timezone

    db = Database(tmp_path / "r4_p3.db", fixed_mode="paper")
    md = MarketDataProvider(cache_ttl_sec=45, enable_live_yahoo=True, allow_overrides=True, split_store=db)
    eng = StrategyEngine(db, md)

    # 1) R4-P3-1: Rollover refetch throttle (<= 1 per 60s even when synced_d < eff_today)
    md._kbar_cache["HALT1"] = (_t.time(), _make_daily_bars("2026-03-01", [100.0] * 10))
    md._split_sync_dates["HALT1"] = "2026-03-01"
    md._split_last_check_mono["HALT1"] = _t.monotonic()  # Checked just now!
    rollover_calls = {"n": 0}

    def _spy_fetch(sym: str, *, check_et_date: str = ""):
        rollover_calls["n"] += 1
        return None

    monkeypatch.setattr(md, "_fetch_yahoo_quote", _spy_fetch)
    bars_h, src_h = md.get_kbars_with_source(
        "HALT1", days=10, allow_synthetic_fallback=False, check_et_date="2026-03-05"
    )
    assert src_h == "yahoo" and len(bars_h) == 10
    assert rollover_calls["n"] == 0  # Throttled within 60s!

    # 2) R4-P3-2: Paper single-stock chart with 20m-old cached Yahoo bars + Yahoo outage hits Yahoo ONCE!
    md._kbar_cache["OLDY"] = (_t.time() - 1200.0, _make_daily_bars("2026-03-01", [100.0] * 30))
    outage_calls = {"n": 0}

    def _fail_yahoo(sym: str, *, check_et_date: str = ""):
        outage_calls["n"] += 1
        md._kbar_fail_until[sym.upper()] = _t.monotonic() + 30.0
        return None

    monkeypatch.setattr(md, "_fetch_yahoo_quote", _fail_yahoo)
    _q, b_old, src_old = eng.get_symbol_kbars_with_source("OLDY", days=30)
    assert src_old == "yahoo"
    assert len(b_old) == 30
    assert outage_calls["n"] == 1  # Strictly ONE Yahoo attempt (never 2nd call from broker.get_quote!)

    # 3) R4-P3-3: Yahoo corrects split date 2026-02-02 -> 2026-02-03 (same 10:1 ratio) -> replaces, NEVER 100x!
    db.merge_stock_splits("CORR", [("2026-02-02", 10.0)], "2026-02-02")
    md._merge_splits_in_memory("CORR", [("2026-02-02", 10.0)], "2026-02-02")
    db.merge_stock_splits("CORR", [("2026-02-03", 10.0)], "2026-02-03")
    md._merge_splits_in_memory("CORR", [("2026-02-03", 10.0)], "2026-02-03")

    db_splits, _ = db.get_stock_splits("CORR")
    assert db_splits == [("2026-02-03", 10.0)]
    fac, _ = md.get_split_factor_checked("CORR", "2026-01-15", required_et_date="2026-02-05", require_verified=False)
    assert fac == pytest.approx(10.0, abs=1e-6)  # Exact 10.0, NOT 100.0!

    # 4) R4-P3-4: Repeated Yahoo fetches on same day with unchanged splits/sync date write SQLite ONLY ONCE!
    monkeypatch.undo()
    db_writes = {"n": 0}
    orig_merge = db.merge_stock_splits

    def _counting_merge(symbol: str, splits: list[tuple[str, float]], synced_et_date: str) -> None:
        db_writes["n"] += 1
        orig_merge(symbol, splits, synced_et_date)

    monkeypatch.setattr(db, "merge_stock_splits", _counting_merge)

    class _Resp200:
        status_code = 200

        def json(self):
            ts_now = int(datetime(2026, 4, 1, 16, 0, tzinfo=timezone.utc).timestamp())
            return {
                "chart": {
                    "result": [
                        {
                            "meta": {"regularMarketPrice": 150.0, "chartPreviousClose": 148.0, "regularMarketTime": ts_now},
                            "timestamp": [ts_now],
                            "indicators": {
                                "quote": [{"open": [149.0], "high": [151.0], "low": [148.0], "close": [150.0], "volume": [500_000]}]
                            },
                            "events": {},
                        }
                    ]
                }
            }

    monkeypatch.setattr(httpx, "get", lambda *_a, **_kw: _Resp200())
    q1 = md._fetch_yahoo_quote("NVDA", check_et_date="2026-04-01")
    q2 = md._fetch_yahoo_quote("NVDA", check_et_date="2026-04-01")
    q3 = md._fetch_yahoo_quote("NVDA", check_et_date="2026-04-01")
    assert q1 is not None and q2 is not None and q3 is not None
    assert db_writes["n"] == 1  # Persisted ONCE, 0 redundant DB writes on 2nd & 3rd fetches!


def test_phase6_r5_404_restart_placeholder_paper_slider_premarket_exdate_and_p3(
    tmp_path: Path, monkeypatch
) -> None:
    """Phase 6 Round 5 regressions (all 3 explicit Opus 5.5 test scenarios + both P3s):
    1) R5-P2-1: Remove a 404 ticker (`GONE404`, base $40, 10% weight) AFTER a server restart when ONLY the
       static placeholder quote (`source='snapshot'`, price $100) is available -> confirmation message shows
       `原基準價 $40.00`, and confirmed removal saves exact `base_nav == 100.0` (NEVER distorted `115.0`!).
    2) R5-P2-2: Create a Paper ETF with a simulated slider price (NVDA slider $100 while real Yahoo bar is $180),
       clear the slider, then edit weights -> `base_prices_sources["NVDA"] == "override"` skips Check 2 so
       weight edit SUCCEEDS! Also verifies legacy Paper ETFs with empty `base_prices_sources` are NOT locked!
    3) R5-P2-3: Create a live ETF from an 08:00 ET pre-market post-split quote ($100, `2026-02-02T13:00:00Z`)
       on NVDA's 10:1 ex-date -> `base_prices_dates["NVDA"] == "2026-02-02"`, so after 09:30 ET NAV stays
       `100.0` (NOT `550.0`!). Also verifies `create_custom_etf` blocks on unexplained live-vs-Yahoo divergence!
    4) R5-P3-1: Halted stock on Yahoo returning restated post-split $100 with Friday's trade timestamp +
       Monday's 10:1 split in `events.splits` -> `Quote.split_adjusted_through_date == "2026-02-02"` -> NAV
       stays `100.0` (NEVER `55.0`!).
    5) R5-P3-2: Lazy-reading outdated splits from SQLite (`get_split_factor_checked`) does NOT reset
       `_split_last_check_mono`!
    """
    import time as _t
    import httpx
    from datetime import datetime, timezone
    from backend.engine.market_hours import get_us_market_session

    class _Resp:
        def __init__(self, code: int, body: dict):
            self.status_code = code
            self._body = body

        def json(self):
            return self._body

    def _yahoo_payload(price: float, bar_ts: list[int], closes: list[float], rmt_ts: int, splits: dict | None = None):
        return _Resp(
            200,
            {
                "chart": {
                    "result": [
                        {
                            "meta": {
                                "regularMarketPrice": price,
                                "chartPreviousClose": closes[0],
                                "regularMarketTime": rmt_ts,
                            },
                            "timestamp": bar_ts,
                            "indicators": {
                                "quote": [
                                    {
                                        "open": closes,
                                        "high": closes,
                                        "low": closes,
                                        "close": closes,
                                        "volume": [1_000_000] * len(closes),
                                    }
                                ]
                            },
                            "events": {"splits": splits} if splits else {},
                        }
                    ]
                }
            },
        )

    # ---------- 1) R5-P2-1: Remove 404 ticker AFTER restart when ONLY placeholder `source='snapshot'` ($100) exists ----------
    db_file = tmp_path / "r5_404_restart.db"
    db_a = Database(db_file, fixed_mode="shioaji_live")
    sa = db_a.get_settings()
    sa.broker_type = "shioaji_live"
    sa.shioaji_simulation = False
    db_a.save_settings(sa)
    md_a = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    eng_a = StrategyEngine(db_a, md_a)
    eng_a.broker = FakeLiveAsyncBroker(
        {"NVDA": 100.0, "AVGO": 100.0, "GONE404": 40.0},
        default_timestamp="2027-03-10T20:00:00+00:00",
    )
    eng_a.get_market_session = lambda: _frozen_session("after_hours", "2027-03-10")  # type: ignore[method-assign]
    etf_404 = eng_a.create_custom_etf(
        CreateCustomETFRequest(
            ticker="GONEETF",
            name="重啟後404佔位價防呆測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=45.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=45.0),
                CustomETFConstituentInput(symbol="GONE404", target_weight_pct=10.0),
            ],
        ),
        idempotency_key="r5-404-create",
    )

    # Simulate restart on 2027-03-11: Yahoo returns 404 for GONE404, and broker returns static snapshot $100!
    ts_m10 = int(datetime(2027, 3, 10, 20, 0, tzinfo=timezone.utc).timestamp())
    ts_m11 = int(datetime(2027, 3, 11, 20, 0, tzinfo=timezone.utc).timestamp())
    monkeypatch.setattr(
        httpx,
        "get",
        lambda url, **_kw: _Resp(404, {}) if "/GONE404" in url else _yahoo_payload(100.0, [ts_m10, ts_m11], [100.0, 100.0], ts_m11),
    )
    db_b = Database(db_file, fixed_mode="shioaji_live")
    md_b = MarketDataProvider(enable_live_yahoo=True, allow_overrides=False)
    eng_b = StrategyEngine(db_b, md_b)
    broker_b = FakeLiveAsyncBroker(
        {"NVDA": 100.0, "AVGO": 100.0},
        default_timestamp="2027-03-11T20:00:00+00:00",
    )
    orig_get_quote = broker_b.get_quote

    def _quote_with_snapshot_placeholder(sym: str) -> Quote:
        if sym.upper() == "GONE404":
            # Exact MarketDataProvider._fallback_quote() behavior after restart: source="snapshot", price=100.0!
            return md_b._fallback_quote("GONE404")
        return orig_get_quote(sym)

    broker_b.get_quote = _quote_with_snapshot_placeholder  # type: ignore[method-assign]
    eng_b.broker = broker_b
    eng_b.get_market_session = lambda: _frozen_session("after_hours", "2027-03-11")  # type: ignore[method-assign]

    # Unconfirmed removal MUST mention `404` AND display the exact settlement price `$40.00` (NOT `$100.00`!)
    with pytest.raises(ValueError, match=r"原基準價 \$40\.00.*404|404.*原基準價 \$40\.00"):
        eng_b.update_custom_etf(
            etf_404["id"],
            UpdateCustomETFRequest(
                constituents=[
                    CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                    CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
                ],
                allow_unverified_removal=False,
            ),
        )

    # Confirmed removal MUST ignore `$100` snapshot placeholder and keep exact `base_nav == 100.0` (NOT `115.0`!)
    rm_res = eng_b.update_custom_etf(
        etf_404["id"],
        UpdateCustomETFRequest(
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
            allow_unverified_removal=True,
        ),
    )
    assert rm_res is not None
    assert rm_res["base_nav"] == pytest.approx(100.0, abs=0.05)  # Exact 100.0, NEVER 115.0!

    # ---------- 2) R5-P2-2: Paper ETF created with slider override, then slider cleared, then weight edited ----------
    db_p = Database(tmp_path / "r5_paper_slider.db", fixed_mode="paper")
    md_p = MarketDataProvider(enable_live_yahoo=True, allow_overrides=True)
    eng_p = StrategyEngine(db_p, md_p)
    eng_p.get_market_session = lambda: _frozen_session("after_hours", "2026-04-10")  # type: ignore[method-assign]
    ts_apr10 = int(datetime(2026, 4, 10, 20, 0, tzinfo=timezone.utc).timestamp())
    monkeypatch.setattr(
        httpx,
        "get",
        lambda url, **_kw: _yahoo_payload(180.0, [ts_apr10], [180.0], ts_apr10)
        if "/NVDA" in url
        else _yahoo_payload(100.0, [ts_apr10], [100.0], ts_apr10),
    )
    # Set Paper slider to $100 (while real Yahoo NVDA bar is $180!), create ETF, then clear slider!
    md_p.set_override("NVDA", 100.0)
    etf_sl = eng_p.create_custom_etf(
        CreateCustomETFRequest(
            ticker="SLDR",
            name="模擬盤滑桿建立測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r5-slider-create",
    )
    assert etf_sl["base_prices_sources"]["NVDA"] == "override"
    md_p.clear_override("NVDA")  # Clear slider back to real $180!

    # Editing weights MUST SUCCEED cleanly (NEVER blocked by Check 2 real-bar mismatch!)
    upd_sl = eng_p.update_custom_etf(
        etf_sl["id"],
        UpdateCustomETFRequest(
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=60.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=40.0),
            ]
        ),
    )
    assert upd_sl is not None
    assert upd_sl["base_nav"] == pytest.approx(140.0, abs=0.1)  # 0.5*(180/100) + 0.5*(100/100) = 1.40!

    # Legacy Paper ETF with empty `base_prices_sources` must ALSO allow weight edit (warn, don't block)!
    raw_sl = db_p.get_custom_etf(etf_sl["id"])
    assert raw_sl is not None
    raw_sl.base_prices["NVDA"] = 100.0
    raw_sl.base_prices_sources = {}
    db_p.save_custom_etf(raw_sl)
    upd_leg_p = eng_p.update_custom_etf(
        etf_sl["id"],
        UpdateCustomETFRequest(
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ]
        ),
    )
    assert upd_leg_p is not None

    # ---------- 3) R5-P2-3: 08:00 ET pre-market post-split trade on ex-date + live-vs-Yahoo check on create ----------
    db_pm = Database(tmp_path / "r5_premarket_ex.db", fixed_mode="shioaji_live")
    spm = db_pm.get_settings()
    spm.broker_type = "shioaji_live"
    spm.shioaji_simulation = False
    db_pm.save_settings(spm)
    md_pm = MarketDataProvider(enable_live_yahoo=True, allow_overrides=False)
    eng_pm = StrategyEngine(db_pm, md_pm)
    # 2026-02-02 08:00 ET (EST = UTC-5) -> 13:00 UTC
    sess_0800 = get_us_market_session(datetime(2026, 2, 2, 13, 0, tzinfo=timezone.utc))
    assert sess_0800.session == "pre_market"
    assert sess_0800.et_date_str == "2026-02-02"
    eng_pm.get_market_session = lambda: sess_0800  # type: ignore[method-assign]

    ts_fri = int(datetime(2026, 1, 30, 21, 0, tzinfo=timezone.utc).timestamp())
    ts_mon_split = int(datetime(2026, 2, 2, 14, 30, tzinfo=timezone.utc).timestamp())
    ts_mon_rth = int(datetime(2026, 2, 2, 15, 0, tzinfo=timezone.utc).timestamp())

    # First test creation divergence guard: Shioaji quotes post-split $100 at 08:00 ET while Yahoo still says $1000 with NO split!
    monkeypatch.setattr(
        httpx,
        "get",
        lambda url, **_kw: _yahoo_payload(1000.0, [ts_fri], [1000.0], ts_fri)
        if "/NVDA" in url
        else _yahoo_payload(100.0, [ts_fri], [100.0], ts_fri),
    )
    broker_pm = FakeLiveAsyncBroker(
        {"NVDA": 100.0, "AVGO": 100.0},
        timestamps={
            "NVDA": "2026-02-02T13:00:00+00:00",  # Real 08:00 ET pre-market post-split trade!
            "AVGO": "2026-01-30T21:00:00+00:00",  # Prior Friday close
        },
    )
    eng_pm.broker = broker_pm
    with pytest.raises(ValueError, match="差距達"):
        eng_pm.create_custom_etf(
            CreateCustomETFRequest(
                ticker="PMDIV",
                name="盤前價差攔截測試",
                constituents=[
                    CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                    CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
                ],
            ),
            idempotency_key="r5-pm-div",
        )

    # Now Yahoo ALSO has the 2026-02-02 10:1 split (restated $100) -> creation SUCCEEDS and dates NVDA as 2026-02-02!
    monkeypatch.setattr(
        httpx,
        "get",
        lambda url, **_kw: _yahoo_payload(
            100.0,
            [ts_fri],
            [100.0],
            ts_fri,
            splits={str(ts_mon_split): {"date": ts_mon_split, "numerator": 10, "denominator": 1}},
        )
        if "/NVDA" in url
        else _yahoo_payload(100.0, [ts_fri], [100.0], ts_fri),
    )
    md_pm.ensure_splits_synced_bounded(["NVDA", "AVGO"], "2026-02-02", force_refetch=True)
    etf_pm = eng_pm.create_custom_etf(
        CreateCustomETFRequest(
            ticker="PMOK",
            name="盤前除權日不雙倍拆股測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r5-pm-ok",
    )
    assert etf_pm["base_prices_dates"]["NVDA"] == "2026-02-02"
    assert etf_pm["base_prices_dates"]["AVGO"] == "2026-01-30"

    # After 09:30 ET on 2026-02-02, NVDA trades at $100 -> split MUST NOT be applied twice (NAV == 100, NOT 550!)
    eng_pm.get_market_session = lambda: _frozen_session("rth", "2026-02-02")  # type: ignore[method-assign]
    broker_pm._timestamps["NVDA"] = "2026-02-02T15:00:00+00:00"
    broker_pm._timestamps["AVGO"] = "2026-02-02T15:00:00+00:00"
    row_pm = eng_pm.list_custom_etfs()[0]
    assert row_pm["nav_verified"] is True
    assert row_pm["virtual_nav"] == pytest.approx(100.0, abs=0.05)  # Exact 100.0, NOT 550.0!

    # ---------- 4) R5-P3-1: Halted stock on Yahoo with Friday timestamp + restated $100 + Monday split ----------
    # Create an ETF on 2026-01-15 (NVDA=1000, AVGO=100), then evaluate using Yahoo's restated quote (timestamp=Friday, split=Monday)!
    db_y = Database(tmp_path / "r5_yahoo_halted.db", fixed_mode="paper")
    md_y = MarketDataProvider(enable_live_yahoo=True, allow_overrides=True)
    eng_y = StrategyEngine(db_y, md_y)
    eng_y.get_market_session = lambda: _frozen_session("after_hours", "2026-01-15")  # type: ignore[method-assign]
    md_y.set_override("NVDA", 1000.0)
    md_y.set_override("AVGO", 100.0)
    etf_y = eng_y.create_custom_etf(
        CreateCustomETFRequest(
            ticker="YHALT",
            name="Yahoo還原價時間戳測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r5-yhalt-create",
    )
    md_y.clear_all_overrides()
    eng_y.get_market_session = lambda: _frozen_session("rth", "2026-02-02")  # type: ignore[method-assign]
    # Yahoo returns restated $100 with Friday's `regularMarketTime` AND Monday's 10:1 split in `events.splits`!
    q_nvda_y = md_y._fetch_yahoo_quote("NVDA", check_et_date="2026-02-02")
    q_avgo_y = md_y._fetch_yahoo_quote("AVGO", check_et_date="2026-02-02")
    assert q_nvda_y is not None and q_avgo_y is not None
    assert q_nvda_y.split_adjusted_through_date == "2026-02-02"
    row_y = eng_y._enrich_custom_etf(
        db_y.get_custom_etf(etf_y["id"]),  # type: ignore[arg-type]
        quotes_map={"NVDA": q_nvda_y, "AVGO": q_avgo_y},
    )
    assert row_y["nav_verified"] is True
    assert row_y["virtual_nav"] == pytest.approx(100.0, abs=0.05)  # Exact 100.0, NOT 55.0!

    # ---------- 5) R5-P3-2: Reading splits from SQLite must NOT reset `_split_last_check_mono`! ----------
    db_t = Database(tmp_path / "r5_timer.db", fixed_mode="paper")
    db_t.merge_stock_splits("TIMER1", [], "2026-03-01")
    md_t = MarketDataProvider(enable_live_yahoo=True, allow_overrides=False, split_store=db_t)
    assert "TIMER1" not in md_t._split_last_check_mono
    md_t.get_split_factor_checked("TIMER1", "2026-02-01", required_et_date="2026-03-05")
    assert "TIMER1" not in md_t._split_last_check_mono  # DB lazy-read did NOT reset Yahoo check timer!


def test_phase6_r6_premarket_existing_etf_and_post_restart_create_check(
    tmp_path: Path, monkeypatch
) -> None:
    """Phase 6 Round 6 regressions (all 3 explicit Opus 5.5 test scenarios):
    1) R6-P2-1a: Existing ETF created weeks earlier (2026-01-15), ordinary Tuesday (2026-02-03) at 08:00 ET
       with pre-market quote (`NVDA=$160`, true NAV `130.0`, Yahoo synced Monday at `$158`) -> NAV stays
       VERIFIED at `130.0` (never drops to 100!) and weight edit SUCCEEDS saving `base_nav == 130.0`!
    2) R6-P2-1b: Same existing ETF at 08:00 ET on 10:1 ex-date (2026-02-02) BEFORE Yahoo publishes the split
       (Shioaji pre-market `$100` vs Yahoo Friday `$1000`) -> NAV is marked UNVERIFIED (holds 100, NOT 55!)
       and weight edit is BLOCKED!
    3) R6-P3-1: Creating an ETF after a server restart at 09:35 ET when SQLite ALREADY has today's sync date
       saved from 09:31 ET but RAM has NO Yahoo price -> `create_custom_etf` force-refetches Yahoo and
       BLOCKS creation when Shioaji vs Yahoo diverge >= 1.35x!
    """
    import httpx
    from datetime import datetime, timezone
    from backend.engine.market_hours import get_us_market_session

    class _Resp:
        def __init__(self, code: int, body: dict):
            self.status_code = code
            self._body = body

        def json(self):
            return self._body

    def _yahoo_payload(price: float, bar_ts: list[int], closes: list[float], rmt_ts: int):
        return _Resp(
            200,
            {
                "chart": {
                    "result": [
                        {
                            "meta": {
                                "regularMarketPrice": price,
                                "chartPreviousClose": closes[0],
                                "regularMarketTime": rmt_ts,
                            },
                            "timestamp": bar_ts,
                            "indicators": {
                                "quote": [
                                    {
                                        "open": closes,
                                        "high": closes,
                                        "low": closes,
                                        "close": closes,
                                        "volume": [1_000_000] * len(closes),
                                    }
                                ]
                            },
                            "events": {},
                        }
                    ]
                }
            },
        )

    # ---------- 1) R6-P2-1a: Ordinary Tuesday 08:00 ET on existing ETF -> verified NAV 130 & weight edit OK ----------
    db1 = Database(tmp_path / "r6_premarket_ok.db", fixed_mode="shioaji_live")
    s1 = db1.get_settings()
    s1.broker_type = "shioaji_live"
    s1.shioaji_simulation = False
    db1.save_settings(s1)
    md1 = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    eng1 = StrategyEngine(db1, md1)
    broker1 = FakeLiveAsyncBroker(
        {"NVDA": 100.0, "AVGO": 100.0},
        default_timestamp="2026-01-15T20:00:00+00:00",
    )
    eng1.broker = broker1
    eng1.get_market_session = lambda: _frozen_session("after_hours", "2026-01-15")  # type: ignore[method-assign]
    etf_old = eng1.create_custom_etf(
        CreateCustomETFRequest(
            ticker="OLDTUE",
            name="既有ETF盤前正常交易日測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r6-old-create",
    )

    # Tuesday 2026-02-03 08:00 ET (13:00 UTC): Yahoo synced Monday 2026-02-02 (NVDA $158, AVGO $100)
    ts_jan15 = int(datetime(2026, 1, 15, 20, 0, tzinfo=timezone.utc).timestamp())
    ts_mon = int(datetime(2026, 2, 2, 21, 0, tzinfo=timezone.utc).timestamp())
    monkeypatch.setattr(
        httpx,
        "get",
        lambda url, **_kw: _yahoo_payload(158.0, [ts_jan15, ts_mon], [100.0, 158.0], ts_mon)
        if "/NVDA" in url
        else _yahoo_payload(100.0, [ts_jan15, ts_mon], [100.0, 100.0], ts_mon),
    )
    md1.enable_live_yahoo = True
    sess_tue_0800 = get_us_market_session(datetime(2026, 2, 3, 13, 0, tzinfo=timezone.utc))
    assert sess_tue_0800.session == "pre_market"
    assert sess_tue_0800.et_date_str == "2026-02-03"
    assert sess_tue_0800.effective_et_date_str == "2026-02-02"
    eng1.get_market_session = lambda: sess_tue_0800  # type: ignore[method-assign]

    # Yahoo checked Monday 2026-02-02; Shioaji returns Tuesday 08:00 ET pre-market quote NVDA=$160 (+60%) -> NAV=130!
    md1.ensure_splits_synced_bounded(["NVDA", "AVGO"], "2026-02-02", force_refetch=True)
    broker1._quotes["NVDA"] = 160.0
    broker1._timestamps["NVDA"] = "2026-02-03T13:00:00+00:00"
    broker1._quotes["AVGO"] = 100.0
    broker1._timestamps["AVGO"] = "2026-02-03T13:00:00+00:00"

    row_tue = eng1.list_custom_etfs()[0]
    assert row_tue["nav_verified"] is True
    assert row_tue["virtual_nav"] == pytest.approx(130.0, abs=0.05)  # NOT dropped to 100.0!

    upd_tue = eng1.update_custom_etf(
        etf_old["id"],
        UpdateCustomETFRequest(
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=60.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=40.0),
            ]
        ),
    )
    assert upd_tue is not None
    assert upd_tue["nav_verified"] is True
    assert upd_tue["base_nav"] == pytest.approx(130.0, abs=0.05)

    # ---------- 2) R6-P2-1b: Same old ETF at 08:00 ET on 10:1 ex-date BEFORE Yahoo posts split ----------
    db2 = Database(tmp_path / "r6_premarket_ex.db", fixed_mode="shioaji_live")
    s2 = db2.get_settings()
    s2.broker_type = "shioaji_live"
    s2.shioaji_simulation = False
    db2.save_settings(s2)
    md2 = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    eng2 = StrategyEngine(db2, md2)
    broker2 = FakeLiveAsyncBroker(
        {"NVDA": 1000.0, "AVGO": 100.0},
        default_timestamp="2026-01-15T20:00:00+00:00",
    )
    eng2.broker = broker2
    eng2.get_market_session = lambda: _frozen_session("after_hours", "2026-01-15")  # type: ignore[method-assign]
    etf_ex = eng2.create_custom_etf(
        CreateCustomETFRequest(
            ticker="OLDEX",
            name="既有ETF除權日盤前攔截測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="r6-oldex-create",
    )

    ts_fri = int(datetime(2026, 1, 30, 21, 0, tzinfo=timezone.utc).timestamp())
    monkeypatch.setattr(
        httpx,
        "get",
        lambda url, **_kw: _yahoo_payload(1000.0, [ts_jan15, ts_fri], [1000.0, 1000.0], ts_fri)
        if "/NVDA" in url
        else _yahoo_payload(100.0, [ts_jan15, ts_fri], [100.0, 100.0], ts_fri),
    )
    md2.enable_live_yahoo = True
    sess_mon_0800 = get_us_market_session(datetime(2026, 2, 2, 13, 0, tzinfo=timezone.utc))
    eng2.get_market_session = lambda: sess_mon_0800  # type: ignore[method-assign]
    md2.ensure_splits_synced_bounded(["NVDA", "AVGO"], "2026-01-30", force_refetch=True)
    # Shioaji pre-market 08:00 ET trades post-split at $100, while Yahoo still quotes Friday $1000 without split!
    broker2._quotes["NVDA"] = 100.0
    broker2._timestamps["NVDA"] = "2026-02-02T13:00:00+00:00"
    broker2._quotes["AVGO"] = 100.0
    broker2._timestamps["AVGO"] = "2026-02-02T13:00:00+00:00"

    row_ex = eng2.list_custom_etfs()[0]
    assert row_ex["nav_verified"] is False  # Marked unverified, NOT false 55.0!
    assert row_ex["virtual_nav"] == pytest.approx(100.0, abs=0.05)

    with pytest.raises(ValueError, match="差距達"):
        eng2.update_custom_etf(
            etf_ex["id"],
            UpdateCustomETFRequest(
                constituents=[
                    CustomETFConstituentInput(symbol="NVDA", target_weight_pct=60.0),
                    CustomETFConstituentInput(symbol="AVGO", target_weight_pct=40.0),
                ]
            ),
        )

    # ---------- 3) R6-P3-1: Create ETF right after restart when DB has today's sync date but RAM has no Yahoo quote ----------
    db3_path = tmp_path / "r6_restart_create.db"
    db3_seed = Database(db3_path, fixed_mode="shioaji_live")
    s3 = db3_seed.get_settings()
    s3.broker_type = "shioaji_live"
    s3.shioaji_simulation = False
    db3_seed.save_settings(s3)
    # Persist today's split sync date (from 09:31 ET check BEFORE restart!) into SQLite
    db3_seed.merge_stock_splits("NVDA", [], "2026-02-02")
    db3_seed.merge_stock_splits("AVGO", [], "2026-02-02")

    # Fresh restart at 09:35 ET: RAM `_last_live_quotes` is EMPTY, SQLite already has `synced_et_date == "2026-02-02"`!
    db3 = Database(db3_path, fixed_mode="shioaji_live")
    md3 = MarketDataProvider(enable_live_yahoo=True, allow_overrides=False)
    eng3 = StrategyEngine(db3, md3)
    assert md3.get_latest_yahoo_quote_no_network("NVDA") is None
    ts_mon_0935 = int(datetime(2026, 2, 2, 14, 35, tzinfo=timezone.utc).timestamp())
    monkeypatch.setattr(
        httpx,
        "get",
        lambda url, **_kw: _yahoo_payload(1000.0, [ts_jan15, ts_mon_0935], [1000.0, 1000.0], ts_mon_0935)
        if "/NVDA" in url
        else _yahoo_payload(100.0, [ts_jan15, ts_mon_0935], [100.0, 100.0], ts_mon_0935),
    )
    eng3.broker = FakeLiveAsyncBroker(
        {"NVDA": 100.0, "AVGO": 100.0},
        default_timestamp="2026-02-02T14:35:00+00:00",
    )
    eng3.get_market_session = lambda: _frozen_session("rth", "2026-02-02")  # type: ignore[method-assign]

    # MUST force-refetch Yahoo despite persisted sync date and BLOCK creation on 10x price divergence!
    with pytest.raises(ValueError, match="差距達"):
        eng3.create_custom_etf(
            CreateCustomETFRequest(
                ticker="RSTDIV",
                name="重啟後建倉價差攔截測試",
                constituents=[
                    CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                    CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
                ],
            ),
            idempotency_key="r6-rst-div",
        )


def test_custom_etf_offhours_compensation_queue_buy_sell_rebalance_and_guards(tmp_path: Path):
    """End-to-end test for Off-Hours Custom ETF Ordering (`queue_for_open` / `_must_queue_for_rth`):
    1) Paper off-hours BUY queuing (`queue_for_open=True`), idempotency replay, cash reservation,
       RTH open flush with gap-chase cancel on leg A (+8%) and discounted fill on leg B (-3%)!
    2) Paper off-hours SELL queuing, share reservation (`_get_free_etf_sell_shares`),
       RTH open flush with gap-drop resting limit on leg A (-6%) -> rebound fill via `evaluate_resting_compensations`!
    3) Paper off-hours REBALANCE queuing: SELL legs run strictly before BUY legs in FIFO, funding BUY legs!
    4) Shioaji Sim off-hours BUY queuing with stale overnight/weekend real closing quotes (accepted for queue!),
       strictly rejecting static placeholder `snapshot` quotes & `is_halted=True` quotes!
    5) Edit/delete/cancel-all guards + Telegram formatter for `custom_etf_queued`!
    """
    from backend.notifier import format_event_telegram_html

    # --- 1) Paper off-hours BUY queuing + gap-chase protection + discounted RTH fill ---
    eng = _make_paper_engine(tmp_path / "etf_off_paper", cash=20_000.0)
    eng.get_market_session = lambda: _frozen_session("overnight_23h", "2026-12-04")  # type: ignore[method-assign]
    eng.market_data.set_override("NVDA", 100.0)
    eng.market_data.set_override("AVGO", 100.0)
    s = eng.db.get_settings()
    s.enforce_rth_in_paper = True
    s.velocity_guard_enabled = False
    s.max_buy_gap_chase_pct = 2.0
    s.max_sell_gap_drop_pct = 2.0
    eng.db.save_settings(s)

    etf = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="OFFETF",
            name="非正規盤自組ETF",
            slippage_limit_pct=0.5,
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="off-create-1",
    )

    prev_buy = eng.preview_custom_etf_trade(
        etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=4_000.0, queue_for_open=True)
    )
    assert prev_buy["will_queue_for_open"] is True
    assert prev_buy["executable_legs_count"] == 2

    q_res = eng.trade_custom_etf(
        etf["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=4_000.0, note="盤前預約"),
        idempotency_key="off-buy-1",
    )
    assert q_res["queued"] is True
    assert q_res["queued_count"] == 2
    assert q_res["etf"]["queued_comps_count"] == 2
    assert len(eng.db.list_compensation_orders(status="queued")) == 2
    # Telegram summary formatter works cleanly!
    tg_html = format_event_telegram_html({**q_res, "account_label": "模擬盤"})
    assert tg_html and "OFFETF" in tg_html and "開盤補償佇列" in tg_html

    # Idempotency replay MUST NOT duplicate compensation items!
    q_replay = eng.trade_custom_etf(
        etf["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=4_000.0, note="盤前預約"),
        idempotency_key="off-buy-1",
    )
    assert q_replay.get("idempotent_replay") is True
    assert q_replay.get("queued") is True
    assert len(eng.db.list_compensation_orders(status="queued")) == 2

    # Cash reservation MUST deduct the queued ETF BUY legs!
    assert eng._get_staged_buy_reserved_usd() > 3_500.0

    # Removing constituent with queued comp MUST fail!
    with pytest.raises(ValueError, match="預約開盤補償單"):
        eng.update_custom_etf(
            etf["id"],
            UpdateCustomETFRequest(
                constituents=[
                    CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                    CustomETFConstituentInput(symbol="MSFT", target_weight_pct=50.0),
                ]
            ),
        )

    # At RTH open: NVDA gaps UP +8% ($108) -> Wave 2 (A1): NOT cancelled, a real limit rests at the +2% cap ($102);
    # AVGO opens -3% ($97) -> buys at the sweeter price
    eng.get_market_session = lambda: _frozen_session("rth", "2026-12-04")  # type: ignore[method-assign]
    eng.market_data.set_override("NVDA", 108.0)
    eng.market_data.set_override("AVGO", 97.0)
    flush_evs = eng.process_compensation_queue(force_simulate_open=False)
    assert not any(e.get("event") == "compensation_cancelled_gap" for e in flush_evs)
    assert sum(1 for e in flush_evs if e.get("event") == "compensation_executed") == 2

    etf_after_buy = eng.db.get_custom_etf(etf["id"])
    assert etf_after_buy is not None
    sh_map = {c.symbol: c.shares for c in etf_after_buy.constituents}
    assert sh_map["NVDA"] == 0  # never chased to $108 ...
    nvda_rest = [o for o in eng.db.list_open_orders() if o.symbol == "NVDA" and o.action == "BUY"]
    assert len(nvda_rest) == 1 and nvda_rest[0].limit_price <= 102.0  # ... it rests at the cap instead
    assert sh_map["AVGO"] >= 19  # Filled at ~$97.48!

    # Buy NVDA normally during RTH so both legs hold shares for SELL & REBALANCE tests
    eng.market_data.set_override("NVDA", 100.0)
    eng.sync_broker_orders()  # the capped NVDA order fills on the pullback
    assert [o for o in eng.db.list_open_orders() if o.symbol == "NVDA"] == []
    eng.market_data.set_override("AVGO", 100.0)
    eng.trade_custom_etf(
        etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=4_000.0), idempotency_key="rth-buy-fill"
    )
    etf_both = eng.db.get_custom_etf(etf["id"])
    assert etf_both is not None
    nvda_sh_before = next(c.shares for c in etf_both.constituents if c.symbol == "NVDA")
    avgo_sh_before = next(c.shares for c in etf_both.constituents if c.symbol == "AVGO")
    assert nvda_sh_before > 0 and avgo_sh_before > 0

    # --- 2) Off-hours SELL queuing + share reservation + anti-dump resting_limit + rebound fill ---
    eng.get_market_session = lambda: _frozen_session("after_hours", "2026-12-04")  # type: ignore[method-assign]
    q_sell = eng.trade_custom_etf(
        etf["id"], TradeCustomETFRequest(action="SELL", sell_ratio_pct=50.0), idempotency_key="off-sell-1"
    )
    assert q_sell["queued"] is True and q_sell["queued_count"] == 2
    # Free sell shares MUST be reduced by the queued SELL compensations!
    etf_q_sell = eng.db.get_custom_etf(etf["id"])
    assert eng._get_free_etf_sell_shares(etf_q_sell, "NVDA") < nvda_sh_before

    # RTH open: NVDA gaps DOWN -6% ($94) -> Wave 2 (A2-comp): a REAL limit rests at its floor ($98), never dumped
    # and never a software resting_limit; AVGO opens flat ($100) -> sells immediately
    eng.get_market_session = lambda: _frozen_session("rth", "2026-12-05")  # type: ignore[method-assign]
    eng.market_data.set_override("NVDA", 94.0)
    eng.market_data.set_override("AVGO", 100.0)
    sell_evs = eng.process_compensation_queue(force_simulate_open=False)
    assert sum(1 for e in sell_evs if e.get("event") == "compensation_executed") == 2
    assert eng.db.list_compensation_orders(status="resting_limit") == []
    nvda_sell = [o for o in eng.db.list_open_orders() if o.symbol == "NVDA" and o.action == "SELL"]
    assert len(nvda_sell) == 1 and nvda_sell[0].limit_price >= 98.0

    # Rebound to $101 during RTH -> the real resting order fills
    eng.market_data.set_override("NVDA", 101.0)
    eng.sync_broker_orders()
    assert [o for o in eng.db.list_open_orders() if o.symbol == "NVDA"] == []
    etf_after_sell = eng.db.get_custom_etf(etf["id"])
    assert next(c.shares for c in etf_after_sell.constituents if c.symbol == "NVDA") < nvda_sh_before

    # --- 3) Off-hours REBALANCE queuing: SELL runs strictly BEFORE BUY in FIFO ---
    eng.get_market_session = lambda: _frozen_session("pre_market", "2026-12-06")  # type: ignore[method-assign]
    eng.market_data.set_override("NVDA", 400.0)  # Strongly overweight -> SELL
    eng.market_data.set_override("AVGO", 100.0)  # Underweight -> BUY
    # Keep free cash tight ($100) so Paper BUY leg DEPENDS on SELL leg executing FIRST!
    p_tight = eng.db.get_pools()
    p_tight.broker_cash_usd = 100.0
    eng.db.save_pools(p_tight)
    q_reb = eng.trade_custom_etf(
        etf["id"], TradeCustomETFRequest(action="REBALANCE"), idempotency_key="off-reb-1"
    )
    assert q_reb["queued"] is True and q_reb["queued_count"] >= 2
    assert q_reb["legs"][0]["action"] == "SELL"
    assert q_reb["legs"][-1]["action"] == "BUY"

    # Cannot queue a second conflicting REBALANCE while active comps exist!
    with pytest.raises(ValueError, match="預約開盤補償單"):
        eng.trade_custom_etf(
            etf["id"], TradeCustomETFRequest(action="REBALANCE"), idempotency_key="off-reb-dup"
        )

    # Flush at RTH open -> SELL fills first, raises cash, then BUY executes cleanly!
    eng.get_market_session = lambda: _frozen_session("rth", "2026-12-06")  # type: ignore[method-assign]
    reb_flush = eng.process_compensation_queue(force_simulate_open=False)
    exec_syms = [e["item"]["symbol"] for e in reb_flush if e.get("event") == "compensation_executed"]
    assert "NVDA" in exec_syms and "AVGO" in exec_syms

    # --- 4) One-click cancel_custom_etf_compensations & delete_custom_etf auto-cancel ---
    eng.get_market_session = lambda: _frozen_session("overnight_23h", "2026-12-06")  # type: ignore[method-assign]
    p_more = eng.db.get_pools()
    p_more.broker_cash_usd = 10_000.0
    eng.db.save_pools(p_more)
    eng.trade_custom_etf(
        etf["id"], TradeCustomETFRequest(action="BUY", budget_usd=2_000.0), idempotency_key="off-cxl-1"
    )
    cxl_res = eng.cancel_custom_etf_compensations(etf["id"])
    assert cxl_res["cancelled"] == 2
    assert len(eng._get_etf_active_compensations(etf["id"])) == 0

    # --- 5) Shioaji Sim off-hours queuing accepts stale real closing quotes, rejects snapshot & halted ---
    db_sim = Database(tmp_path / "etf_off_sim.db", fixed_mode="shioaji_sim")
    s_sim = db_sim.get_settings()
    s_sim.broker_type = "shioaji_sim"
    s_sim.shioaji_simulation = True
    s_sim.velocity_guard_enabled = False
    db_sim.save_settings(s_sim)
    p_sim = db_sim.get_pools()
    p_sim.broker_cash_usd = 20_000.0
    db_sim.save_pools(p_sim)
    md_sim = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    eng_sim = StrategyEngine(db_sim, md_sim, auto_connect=False)
    broker_sim = FakeLiveAsyncBroker({"NVDA": 130.0, "AVGO": 170.0})
    broker_sim.broker_type = "shioaji_sim"
    broker_sim.healthy = False  # Even if broker is offline during weekend/overnight maintenance!
    eng_sim.broker = broker_sim
    eng_sim.get_market_session = lambda: _frozen_session("weekend", "2026-12-06")  # type: ignore[method-assign]
    # Use REAL stale closing quotes (`source="shioaji_us"`, `is_stale=True`, `rth_session_ready=False`)
    stale_real = {
        "NVDA": Quote(
            symbol="NVDA", price=130.0, prev_close=128.0, change_pct=1.5, high_52w=150.0, low_52w=90.0,
            drawdown_pct=-13.3, timestamp="2026-12-04T21:00:00+00:00", source="shioaji_us",
            is_override=False, is_stale=True, rth_session_ready=False, is_halted=False,
        ),
        "AVGO": Quote(
            symbol="AVGO", price=170.0, prev_close=168.0, change_pct=1.2, high_52w=200.0, low_52w=110.0,
            drawdown_pct=-15.0, timestamp="2026-12-04T21:00:00+00:00", source="yahoo",
            is_override=False, is_stale=True, rth_session_ready=False, is_halted=False,
        ),
    }
    broker_sim.get_quote = lambda sym: stale_real[sym.upper()]  # type: ignore[method-assign]
    etf_sim = eng_sim.create_custom_etf(
        CreateCustomETFRequest(
            ticker="WKND",
            name="週末預約測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="wknd-create",
    )
    # Restore real `_must_queue_for_rth` on eng_sim so weekend automatically queues!
    eng_sim._must_queue_for_rth = StrategyEngine._must_queue_for_rth.__get__(eng_sim, StrategyEngine)  # type: ignore[method-assign]
    q_wknd = eng_sim.trade_custom_etf(
        etf_sim["id"], TradeCustomETFRequest(action="BUY", budget_usd=3_000.0), idempotency_key="wknd-buy-1"
    )
    assert q_wknd["queued"] is True and q_wknd["queued_count"] == 2

    # Halted quote MUST STILL BE REJECTED even for off-hours queuing!
    stale_real["NVDA"] = stale_real["NVDA"].model_copy(update={"is_halted": True})
    with pytest.raises(ValueError, match="暫停交易|有效真實報價"):
        eng_sim.trade_custom_etf(
            etf_sim["id"], TradeCustomETFRequest(action="BUY", budget_usd=3_000.0), idempotency_key="wknd-buy-halt"
        )

    # Static placeholder `snapshot` quote MUST STILL BE REJECTED!
    stale_real["NVDA"] = stale_real["NVDA"].model_copy(update={"is_halted": False, "source": "snapshot"})
    with pytest.raises(ValueError, match="暫停交易|有效真實報價"):
        eng_sim.trade_custom_etf(
            etf_sim["id"], TradeCustomETFRequest(action="BUY", budget_usd=3_000.0), idempotency_key="wknd-buy-snap"
        )


def test_custom_etf_offhours_audit_r1_regressions(tmp_path, monkeypatch):
    """Opus 5.5 Round 1 regression suite covering P2-1, P2-2, P3-1, P3-2, P3-3, and P3-4."""
    def _mk(sub: str, cash: float):
        d = tmp_path / sub
        d.mkdir(parents=True, exist_ok=True)
        e = _make_paper_engine(d, cash=cash)
        return e, e.db, e.market_data

    # ---------- 1) P2-1: Explicit 0.0% slippage must NEVER be replaced by ETF default ----------
    eng, db, md = _mk("p2_1", cash=20_000.0)
    md.set_override("NVDA", 100.0)
    md.set_override("AVGO", 100.0)
    etf0 = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="SLIP0",
            name="零滑價測試",
            slippage_limit_pct=5.0,
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="p2-1-create",
    )
    eng.get_market_session = lambda: _frozen_session("pre_market", "2026-12-04")  # type: ignore[method-assign]
    q0 = eng.trade_custom_etf(
        etf0["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=10_010.0, slippage_limit_pct=0.0, queue_for_open=True),
        idempotency_key="p2-1-queue",
    )
    assert q0["queued"] is True and q0["queued_count"] == 2
    comps0 = eng._get_etf_active_compensations(etf0["id"])
    assert len(comps0) == 2
    assert all(c.slippage_limit_pct == 0.0 for c in comps0)

    eng.get_market_session = lambda: _frozen_session("rth_open", "2026-12-04")  # type: ignore[method-assign]
    evs0 = eng.process_compensation_queue(force_simulate_open=True)
    assert len(evs0) == 2
    orders0 = db.list_orders(limit=20)
    assert len(orders0) == 2
    for o in orders0:
        assert o.limit_price == 100.0
        comp_match = db.get_compensation_order(o.comp_id or "")
        assert comp_match is not None
        assert o.notional_usd + o.fee_usd <= comp_match.budget_cap_usd + 0.01

    # ---------- 2) P2-2: Queued replay must reflect LIVE cancelled & executed states ----------
    eng2, db2, md2 = _mk("p2_2", cash=20_000.0)
    md2.set_override("NVDA", 100.0)
    md2.set_override("AVGO", 100.0)
    etf2 = eng2.create_custom_etf(
        CreateCustomETFRequest(
            ticker="REPLAY",
            name="重送回放測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="p2-2-create",
    )
    eng2.get_market_session = lambda: _frozen_session("pre_market", "2026-12-04")  # type: ignore[method-assign]
    req_q = TradeCustomETFRequest(action="BUY", budget_usd=2_000.0, queue_for_open=True)
    r_init = eng2.trade_custom_etf(etf2["id"], req_q, idempotency_key="p2-2-cancel-key")
    assert r_init["queued"] is True and r_init["queued_count"] == 2 and r_init.get("event") == "custom_etf_queued"

    # Immediate replay while still queued -> queued=True, NO duplicate event
    r_still = eng2.trade_custom_etf(etf2["id"], req_q, idempotency_key="p2-2-cancel-key")
    assert r_still["idempotent_replay"] is True
    assert r_still["queued"] is True and r_still["queued_count"] == 2
    assert "event" not in r_still

    # Cancel all, then replay with SAME key -> queued=False, queued_count=0, cancelled_count=2!
    eng2.cancel_custom_etf_compensations(etf2["id"])
    r_after_cancel = eng2.trade_custom_etf(etf2["id"], req_q, idempotency_key="p2-2-cancel-key")
    assert r_after_cancel["idempotent_replay"] is True
    assert r_after_cancel["queued"] is False
    assert r_after_cancel["queued_count"] == 0
    assert r_after_cancel["cancelled_count"] == 2
    assert r_after_cancel["etf"]["queued_comps_count"] == 0
    assert "event" not in r_after_cancel
    assert all(lg["status"] == "cancelled_user" for lg in r_after_cancel["legs"])

    # Queue new basket, execute at RTH open, then replay -> queued=False, filled_count=2!
    r_init2 = eng2.trade_custom_etf(etf2["id"], req_q, idempotency_key="p2-2-fill-key")
    assert r_init2["queued"] is True
    eng2.get_market_session = lambda: _frozen_session("rth_open", "2026-12-04")  # type: ignore[method-assign]
    eng2.process_compensation_queue(force_simulate_open=True)
    r_after_fill = eng2.trade_custom_etf(etf2["id"], req_q, idempotency_key="p2-2-fill-key")
    assert r_after_fill["idempotent_replay"] is True
    assert r_after_fill["queued"] is False
    assert r_after_fill["queued_count"] == 0
    assert r_after_fill["filled_count"] == 2
    assert all(lg["status"] == "filled" and lg["order"] is not None for lg in r_after_fill["legs"])

    # ---------- 3) P3-1: Queued BUY gross volume feeds fee tier + unconditional budget_cap trim ----------
    eng3, db3, md3 = _mk("p3_1", cash=120_000.0)
    md3.set_override("NVDA", 100.0)
    md3.set_override("AVGO", 100.0)
    etf3 = eng3.create_custom_etf(
        CreateCustomETFRequest(
            ticker="TIER",
            name="階梯手續費測試",
            slippage_limit_pct=0.0,
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="p3-1-create",
    )
    eng3.get_market_session = lambda: _frozen_session("pre_market", "2026-12-04")  # type: ignore[method-assign]
    b1 = eng3.trade_custom_etf(
        etf3["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=45_000.0, slippage_limit_pct=0.0, queue_for_open=True),
        idempotency_key="p3-1-b1",
    )
    assert b1["queued"] is True
    _, _, extra_vol_after_b1 = eng3._get_buy_reservations()
    assert extra_vol_after_b1 > 40_000.0

    # Queue second $45k basket (crosses $50k tier into 1.0% fee)
    b2 = eng3.trade_custom_etf(
        etf3["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=45_000.0, slippage_limit_pct=0.0, queue_for_open=True),
        idempotency_key="p3-1-b2",
    )
    assert b2["queued"] is True
    eng3.get_market_session = lambda: _frozen_session("rth_open", "2026-12-04")  # type: ignore[method-assign]
    eng3.process_compensation_queue(force_simulate_open=True)
    for o in db3.list_orders(limit=20):
        comp_m = db3.get_compensation_order(o.comp_id or "")
        assert comp_m is not None
        assert o.notional_usd + o.fee_usd <= comp_m.budget_cap_usd + 0.01

    # Also verify unconditional exact-fee trim when an external fill jumps fee tier BEFORE flat open!
    eng3b, db3b, md3b = _mk("p3_1b", cash=120_000.0)
    md3b.set_override("NVDA", 100.0)
    md3b.set_override("AVGO", 100.0)
    etf3b = eng3b.create_custom_etf(
        CreateCustomETFRequest(
            ticker="TIER2",
            name="突增月量測試",
            slippage_limit_pct=0.0,
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="p3-1b-create",
    )
    eng3b.get_market_session = lambda: _frozen_session("pre_market", "2026-12-04")  # type: ignore[method-assign]
    eng3b.trade_custom_etf(
        etf3b["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=20_000.0, slippage_limit_pct=0.0, queue_for_open=True),
        idempotency_key="p3-1b-q",
    )
    # Record an external $55k fill this month so monthly volume jumps to 1% tier before flat open!
    db3b.record_order_fill(
        order_id="ext-fill-1",
        broker_order_id="EXT-1",
        symbol="SPY",
        action="BUY",
        delta_qty=100,
        cum_filled_qty=100,
        fill_price=550.0,
        notional_usd=55_000.0,
        fee_usd=45.0,
    )
    eng3b.get_market_session = lambda: _frozen_session("rth_open", "2026-12-04")  # type: ignore[method-assign]
    eng3b.process_compensation_queue(force_simulate_open=True)
    orders3b = db3b.list_orders(limit=20)
    assert len(orders3b) == 2
    for o in orders3b:
        comp_m = db3b.get_compensation_order(o.comp_id or "")
        assert comp_m is not None
        # Trimmed from 99 shares so even at 1% fee, actual net <= budget_cap_usd!
        assert o.notional_usd + o.fee_usd <= comp_m.budget_cap_usd + 0.01

    # ---------- 4) P3-2: Unknown order on leg 2 immediately stops legs 3..5 of same basket ----------
    (tmp_path / "p3_2").mkdir(parents=True, exist_ok=True)
    db4 = Database(db_path=str(tmp_path / "p3_2" / "sim.db"), fixed_mode="shioaji_sim")
    p4 = db4.get_pools()
    p4.broker_cash_usd = 50_000.0
    db4.save_pools(p4)
    md4 = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
    eng4 = StrategyEngine(db4, md4, auto_connect=False)
    syms5 = ["NVDA", "AVGO", "TSM", "TXN", "MSFT"]

    sent_syms: list[str] = []

    def _on_place(req_ord: BrokerOrderRequest):
        sent_syms.append(req_ord.symbol)
        if req_ord.symbol == "AVGO":
            return BrokerOrderResult(
                broker_order_id="",
                status="unknown",
                fill_price=None,
                notional_usd=0.0,
                fee_usd=0.0,
                message="simulated broker timeout on leg 2",
            )
        return None

    broker4 = FakeLiveAsyncBroker({s: 100.0 for s in syms5})
    broker4.on_place = _on_place
    broker4.broker_type = "shioaji_sim"
    eng4.broker = broker4
    eng4._must_queue_for_rth = StrategyEngine._must_queue_for_rth.__get__(eng4, StrategyEngine)  # type: ignore[method-assign]
    etf4 = eng4.create_custom_etf(
        CreateCustomETFRequest(
            ticker="FIVE",
            name="五檔急停測試",
            constituents=[CustomETFConstituentInput(symbol=s, target_weight_pct=20.0) for s in syms5],
        ),
        idempotency_key="p3-2-create",
    )
    eng4.get_market_session = lambda: _frozen_session("pre_market", "2026-12-04")  # type: ignore[method-assign]
    q4 = eng4.trade_custom_etf(
        etf4["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=5_000.0, queue_for_open=True),
        idempotency_key="p3-2-b1",
    )
    assert q4["queued_count"] == 5
    # Also queue a second separate basket on the same ETF -> must be held while unknown order exists!
    q4_b2 = eng4.trade_custom_etf(
        etf4["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=2_000.0, queue_for_open=True),
        idempotency_key="p3-2-b2",
    )
    assert q4_b2["queued_count"] == 5

    eng4.get_market_session = lambda: _frozen_session("rth_open", "2026-12-04")  # type: ignore[method-assign]
    eng4.process_compensation_queue(force_simulate_open=True)
    # ONLY NVDA & AVGO were sent — TSM, TXN, MSFT of basket 1 AND all of basket 2 were NOT sent!
    assert sent_syms == ["NVDA", "AVGO"]
    b1_comps = [db4.get_compensation_order(lg["compensation_id"]) for lg in q4["legs"]]
    assert b1_comps[0] is not None and b1_comps[0].status == "executed"
    assert b1_comps[1] is not None and b1_comps[1].status == "failed"
    for c_rem in b1_comps[2:]:
        assert c_rem is not None and c_rem.status == "queued" and c_rem.wait_code == "basket_reconcile"
        assert "對帳中" in (c_rem.resolution_note or "")
    # Basket 2 BUY legs remain held in queued (not sent while unknown order exists!)
    b2_comps = [db4.get_compensation_order(lg["compensation_id"]) for lg in q4_b2["legs"]]
    assert all(c is not None and c.status == "queued" for c in b2_comps)

    # ---------- 5) P3-3: Cancel-all works even when ETF JSON row is corrupt (no 500, cash freed!) ----------
    eng5, db5, md5 = _mk("p3_3", cash=10_000.0)
    md5.set_override("NVDA", 100.0)
    md5.set_override("AVGO", 100.0)
    etf5 = eng5.create_custom_etf(
        CreateCustomETFRequest(
            ticker="CORR",
            name="損毀解除鎖定測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="p3-3-create",
    )
    eng5.get_market_session = lambda: _frozen_session("pre_market", "2026-12-04")  # type: ignore[method-assign]
    eng5.trade_custom_etf(
        etf5["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=4_000.0, queue_for_open=True),
        idempotency_key="p3-3-q",
    )
    assert eng5._get_staged_buy_reserved_usd() > 3_500.0
    # Corrupt the custom_etfs JSON row on disk
    with db5._tx() as conn:
        conn.execute("UPDATE custom_etfs SET data = '{corrupt_json' WHERE id = ?", (etf5["id"],))
    res_cancel = eng5.cancel_custom_etf_compensations(etf5["id"])
    assert res_cancel["cancelled"] == 2
    assert eng5._get_staged_buy_reserved_usd() == 0.0

    # ---------- 6) P3-3 HTTP & P3-4: Cancel corrupt ETF HTTP 200 + replay NEVER sends 2nd Telegram alert ----------
    import asyncio
    from starlette.requests import Request as StarletteRequest

    eng6, db6, md6 = _mk("p3_4", cash=20_000.0)
    md6.set_override("NVDA", 100.0)
    md6.set_override("AVGO", 100.0)
    etf6 = eng6.create_custom_etf(
        CreateCustomETFRequest(
            ticker="TGNR",
            name="通知去重測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="AVGO", target_weight_pct=50.0),
            ],
        ),
        idempotency_key="p3-4-create",
    )
    eng6.get_market_session = lambda: _frozen_session("pre_market", "2026-12-04")  # type: ignore[method-assign]
    sent_tg: list[dict] = []

    async def _noop_broadcast(*a, **kw):
        return None

    monkeypatch.setattr(main_mod, "_resolve_account", lambda req: (db6, eng6, None))
    monkeypatch.setattr(main_mod.ws_manager, "broadcast", _noop_broadcast)
    monkeypatch.setattr(
        main_mod,
        "enqueue_telegram_events",
        lambda evs, **kw: sent_tg.extend(evs),
    )

    st_req = StarletteRequest(
        {
            "type": "http",
            "method": "POST",
            "path": f"/api/custom-etfs/{etf6['id']}/trade",
            "headers": [(b"x-idempotency-key", b"p3-4-http-idem")],
            "query_string": b"",
        }
    )
    req_body = TradeCustomETFRequest(action="BUY", budget_usd=2000.0, queue_for_open=True)
    d1 = asyncio.run(main_mod.trade_custom_etf(etf6["id"], req_body, st_req))
    d2 = asyncio.run(main_mod.trade_custom_etf(etf6["id"], req_body, st_req))
    assert d1["queued"] is True
    assert d2["idempotent_replay"] is True
    assert len(sent_tg) == 1
    assert sent_tg[0]["event"] == "custom_etf_queued"

    # Also verify HTTP cancel endpoint handles corrupt ETF row cleanly (returns dict, never 500)
    with db6._tx() as conn:
        conn.execute("UPDATE custom_etfs SET data = '{corrupt_json' WHERE id = ?", (etf6["id"],))
    cancel_req = StarletteRequest(
        {
            "type": "http",
            "method": "POST",
            "path": f"/api/custom-etfs/{etf6['id']}/compensations/cancel",
            "headers": [],
            "query_string": b"",
        }
    )
    cancel_res = asyncio.run(main_mod.cancel_custom_etf_compensations(etf6["id"], cancel_req))
    assert cancel_res["cancelled"] == 2
    assert eng6._get_staged_buy_reserved_usd() == 0.0


def test_custom_etf_offhours_audit_r2_exception_pause_requires_broker_proof(tmp_path):
    """After a send exception, a local status edit alone must not release the paused siblings."""
    import sqlite3

    syms5 = ["NVDA", "AVGO", "TSM", "TXN", "MSFT"]
    scenarios = [
        ("place_runtime", "place", RuntimeError("broker RPC exploded")),
        ("place_sql_lock", "place", sqlite3.OperationalError("database is locked")),
        ("postsave_runtime", "post_save", RuntimeError("post-submit save exploded")),
        ("postsave_sql_lock", "post_save", sqlite3.OperationalError("database is locked")),
    ]
    for name, where, exc_obj in scenarios:
        sub = tmp_path / name
        sub.mkdir(parents=True, exist_ok=True)
        db_x = Database(db_path=str(sub / "sim.db"), fixed_mode="shioaji_sim")
        p_x = db_x.get_pools()
        p_x.broker_cash_usd = 50_000.0
        db_x.save_pools(p_x)
        md_x = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
        eng_x = StrategyEngine(db_x, md_x, auto_connect=False)

        sent_syms: list[str] = []

        def _make_on_place(target_where: str, target_exc: Exception, log_list: list[str]):
            def _on_place(req_ord: BrokerOrderRequest):
                log_list.append(req_ord.symbol)
                if target_where == "place" and req_ord.symbol == "AVGO":
                    raise target_exc
                return None

            return _on_place

        broker_x = FakeLiveAsyncBroker({s: 100.0 for s in syms5})
        broker_x.broker_type = "shioaji_sim"
        broker_x.on_place = _make_on_place(where, exc_obj, sent_syms)
        eng_x.broker = broker_x
        eng_x._must_queue_for_rth = StrategyEngine._must_queue_for_rth.__get__(eng_x, StrategyEngine)  # type: ignore[method-assign]

        etf_x = eng_x.create_custom_etf(
            CreateCustomETFRequest(
                ticker="EXABT",
                name="例外急停防復活測試",
                constituents=[CustomETFConstituentInput(symbol=s, target_weight_pct=20.0) for s in syms5],
            ),
            idempotency_key=f"r2-create-{name}",
        )
        eng_x.get_market_session = lambda: _frozen_session("pre_market", "2026-12-04")  # type: ignore[method-assign]
        q_x = eng_x.trade_custom_etf(
            etf_x["id"],
            TradeCustomETFRequest(action="BUY", budget_usd=5_000.0, queue_for_open=True),
            idempotency_key=f"r2-queue-{name}",
        )
        assert q_x["queued_count"] == 5

        if where == "post_save":
            orig_save_order = db_x.save_order
            avgo_saved_once = {"done": False}

            def _flaky_save_order(order_rec: OrderRecord):
                if order_rec.symbol == "AVGO" and order_rec.status != "pending_submit" and not avgo_saved_once["done"]:
                    avgo_saved_once["done"] = True
                    raise exc_obj
                return orig_save_order(order_rec)

            db_x.save_order = _flaky_save_order  # type: ignore[method-assign]

        eng_x.get_market_session = lambda: _frozen_session("rth_open", "2026-12-04")  # type: ignore[method-assign]
        eng_x.process_compensation_queue(force_simulate_open=True)

        # Only NVDA and AVGO should reach the broker.
        assert sent_syms == ["NVDA", "AVGO"], f"{name}: unexpected sent_syms={sent_syms}"
        comps_after = [db_x.get_compensation_order(lg["compensation_id"]) for lg in q_x["legs"]]
        assert comps_after[0] is not None and comps_after[0].status == "executed", f"{name}: leg 1"
        assert comps_after[1] is not None and comps_after[1].status == "failed", f"{name}: leg 2"
        for idx_rem, c_rem in enumerate(comps_after[2:], start=3):
            assert c_rem is not None and c_rem.status == "queued" and c_rem.wait_code == "basket_reconcile", (
                f"{name}: leg {idx_rem} expected pause, found {c_rem.status if c_rem else None}"
            )

        # Now resolve AVGO's pending_submit order (e.g. operator marks cancelled) and run ANOTHER tick!
        for ord_r in db_x.list_orders(limit=20):
            if ord_r.symbol == "AVGO" and ord_r.status in ("pending_submit", "unknown", "needs_review"):
                ord_r.status = "cancelled"
                db_x.save_order(ord_r)

        eng_x.process_compensation_queue(force_simulate_open=True)
        # A status edit without broker evidence cannot release the basket.
        assert sent_syms == ["NVDA", "AVGO"], f"{name}: resurrected and sent on next tick: {sent_syms}"
        for idx_rem, c_rem in enumerate([db_x.get_compensation_order(lg["compensation_id"]) for lg in q_x["legs"][2:]], start=3):
            assert c_rem is not None and c_rem.status == "queued" and c_rem.wait_code == "basket_reconcile", f"{name}: leg {idx_rem} changed after next tick"


def test_custom_etf_offhours_audit_r3_resting_sell_abort_save_fails(tmp_path):
    """Opus 5.5 Round 3 P3-1 regression: in `evaluate_resting_compensation_orders`, when leg 1's
    `place_order` raises AND the first abort `save_compensation_order` to `failed` hits a transient
    DB lock, remaining resting SELL legs of the same basket MUST NOT be sent in this tick OR the next tick!
    """
    import sqlite3

    syms5 = ["NVDA", "AVGO", "TSM", "TXN", "MSFT"]
    for name, exc_cls in [("runtime", RuntimeError), ("sql_lock", sqlite3.OperationalError)]:
        sub = tmp_path / f"r3_rest_{name}"
        sub.mkdir(parents=True, exist_ok=True)
        db_r = Database(db_path=str(sub / "sim.db"), fixed_mode="shioaji_sim")
        p_r = db_r.get_pools()
        p_r.broker_cash_usd = 50_000.0
        db_r.save_pools(p_r)
        s_r = db_r.get_settings()
        s_r.velocity_guard_enabled = False
        db_r.save_settings(s_r)
        md_r = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
        eng_r = StrategyEngine(db_r, md_r, auto_connect=False)
        broker_r = FakeLiveAsyncBroker({s: 100.0 for s in syms5})
        broker_r.broker_type = "shioaji_sim"
        eng_r.broker = broker_r
        eng_r._must_queue_for_rth = StrategyEngine._must_queue_for_rth.__get__(eng_r, StrategyEngine)  # type: ignore[method-assign]

        etf_r = eng_r.create_custom_etf(
            CreateCustomETFRequest(
                ticker="RST5",
                name="鎖價賣出急停測試",
                constituents=[CustomETFConstituentInput(symbol=s, target_weight_pct=20.0) for s in syms5],
            ),
            idempotency_key=f"r3-create-{name}",
        )
        # Seed 10 held shares on each constituent
        etf_obj = db_r.get_custom_etf_checked(etf_r["id"])
        assert etf_obj is not None
        for c in etf_obj.constituents:
            c.shares = 10
            c.avg_cost = 90.0
            c.total_cost_basis = 900.0
        db_r.save_custom_etf(etf_obj)

        # Queue 5 SELL legs off-hours at $100
        eng_r.get_market_session = lambda: _frozen_session("pre_market", "2026-12-04")  # type: ignore[method-assign]
        q_sell = eng_r.trade_custom_etf(
            etf_r["id"],
            TradeCustomETFRequest(action="SELL", sell_ratio_pct=100.0, queue_for_open=True),
            idempotency_key=f"r3-sell-{name}",
        )
        assert q_sell["queued_count"] == 5

        # Wave 2 (A2-comp): no software resting phase anymore — the gap-down open places REAL resting limits at
        # each leg's floor. The same basket-abort safety must hold in that open flush: leg 1 (NVDA) raises in
        # place_order AND the first abort save to `failed` hits a DB lock.
        for s in syms5:
            broker_r._quotes[s] = 90.0
        eng_r.get_market_session = lambda: _frozen_session("rth_open", "2026-12-04")  # type: ignore[method-assign]
        sent_syms: list[str] = []

        def _make_on_place(cls_e, log_list: list[str]):
            def _on_place(req_ord: BrokerOrderRequest):
                log_list.append(req_ord.symbol)
                if req_ord.symbol == "NVDA":
                    raise cls_e("simulated fault on resting leg 1")
                return None

            return _on_place

        broker_r.on_place = _make_on_place(exc_cls, sent_syms)
        orig_save_comp = db_r.save_compensation_order
        failed_save_once = {"done": False}

        def _flaky_save_comp(c_item):
            if c_item.status == "failed" and not failed_save_once["done"]:
                failed_save_once["done"] = True
                raise sqlite3.OperationalError("database is locked during abort save")
            return orig_save_comp(c_item)

        db_r.save_compensation_order = _flaky_save_comp  # type: ignore[method-assign]

        # Tick 1: ONLY leg 1 (NVDA) reaches place_order; remaining 4 legs are stopped by in-memory paused_etf_baskets!
        eng_r.process_compensation_queue(force_simulate_open=True)
        assert sent_syms == ["NVDA"], f"{name}: tick 1 sent extra resting legs: {sent_syms}"

        # Tick 2 (DB lock cleared): _recover_stuck_processing_compensations repairs leg 1 and pauses legs 2..5 in the DB.
        eng_r.process_compensation_queue(force_simulate_open=True)
        assert sent_syms == ["NVDA"], f"{name}: tick 2 sent extra resting legs: {sent_syms}"
        comps_final = [db_r.get_compensation_order(lg["compensation_id"]) for lg in q_sell["legs"]]
        assert comps_final[0].status == "failed" and comps_final[0].wait_code == "unknown_reconcile"
        assert all(c.status == "queued" and c.wait_code == "basket_reconcile" for c in comps_final[1:])


def test_custom_etf_offhours_audit_r4_double_save_failure_both_loops(tmp_path):
    """Opus 5.5 Round 4 P3-1 regression: when leg 2 of a 5-leg SELL basket raises in `place_order`
    AND the first TWO saves to `failed` (Tick 1 abort + Tick 2 recovery) BOTH fail with a DB lock,
    legs 3..5 MUST STILL NOT be sent in either `process_compensation_queue` OR
    `evaluate_resting_compensation_orders`, while an independent SELL basket on another ETF runs normally!
    """
    import sqlite3

    syms5 = ["NVDA", "AVGO", "TSM", "TXN", "MSFT"]
    syms_other = ["AAPL", "GOOGL"]
    for loop_kind in ("queue", "resting"):
        for exc_name, exc_cls in [("runtime", RuntimeError), ("sql_lock", sqlite3.OperationalError)]:
            sub = tmp_path / f"r4_{loop_kind}_{exc_name}"
            sub.mkdir(parents=True, exist_ok=True)
            db_r = Database(db_path=str(sub / "sim.db"), fixed_mode="shioaji_sim")
            p_r = db_r.get_pools()
            p_r.broker_cash_usd = 50_000.0
            db_r.save_pools(p_r)
            s_r = db_r.get_settings()
            s_r.velocity_guard_enabled = False
            db_r.save_settings(s_r)
            md_r = MarketDataProvider(enable_live_yahoo=False, allow_overrides=False)
            eng_r = StrategyEngine(db_r, md_r, auto_connect=False)
            broker_r = FakeLiveAsyncBroker({s: 100.0 for s in syms5 + syms_other})
            broker_r.broker_type = "shioaji_sim"
            eng_r.broker = broker_r
            eng_r._must_queue_for_rth = StrategyEngine._must_queue_for_rth.__get__(eng_r, StrategyEngine)  # type: ignore[method-assign]

            etf_a = eng_r.create_custom_etf(
                CreateCustomETFRequest(
                    ticker="SELL5",
                    name="雙重鎖定賣出測試",
                    constituents=[CustomETFConstituentInput(symbol=s, target_weight_pct=20.0) for s in syms5],
                ),
                idempotency_key=f"r4-a-{loop_kind}-{exc_name}",
            )
            etf_b = eng_r.create_custom_etf(
                CreateCustomETFRequest(
                    ticker="OTHER2",
                    name="獨立賣出測試",
                    constituents=[CustomETFConstituentInput(symbol=s, target_weight_pct=50.0) for s in syms_other],
                ),
                idempotency_key=f"r4-b-{loop_kind}-{exc_name}",
            )
            for eid in (etf_a["id"], etf_b["id"]):
                eo = db_r.get_custom_etf_checked(eid)
                assert eo is not None
                for c in eo.constituents:
                    c.shares = 10
                    c.avg_cost = 90.0
                    c.total_cost_basis = 900.0
                db_r.save_custom_etf(eo)

            eng_r.get_market_session = lambda: _frozen_session("pre_market", "2026-12-04")  # type: ignore[method-assign]
            q_a = eng_r.trade_custom_etf(
                etf_a["id"],
                TradeCustomETFRequest(action="SELL", sell_ratio_pct=100.0, queue_for_open=True),
                idempotency_key=f"r4-qa-{loop_kind}-{exc_name}",
            )
            q_b = eng_r.trade_custom_etf(
                etf_b["id"],
                TradeCustomETFRequest(action="SELL", sell_ratio_pct=100.0, queue_for_open=True),
                idempotency_key=f"r4-qb-{loop_kind}-{exc_name}",
            )

            eng_r.get_market_session = lambda: _frozen_session("rth_open", "2026-12-04")  # type: ignore[method-assign]
            if loop_kind == "resting":
                # Wave 2 (A2-comp): the former software-resting case is now a gap-down open that places REAL
                # resting limits at each leg's floor — the basket-abort guarantee must hold there too
                for s in syms5 + syms_other:
                    broker_r._quotes[s] = 90.0

            sent_syms: list[str] = []

            def _make_on_place(cls_e, log_list: list[str]):
                def _on_place(req_ord: BrokerOrderRequest):
                    log_list.append(req_ord.symbol)
                    if req_ord.symbol == "AVGO":
                        raise cls_e("simulated fault on leg 2")
                    return None

                return _on_place

            broker_r.on_place = _make_on_place(exc_cls, sent_syms)
            orig_save_comp = db_r.save_compensation_order
            fail_counter = {"n": 0}

            def _flaky_save_comp_twice(c_item):
                if c_item.status == "failed" and fail_counter["n"] < 2:
                    fail_counter["n"] += 1
                    raise sqlite3.OperationalError(f"locked #{fail_counter['n']}")
                return orig_save_comp(c_item)

            db_r.save_compensation_order = _flaky_save_comp_twice  # type: ignore[method-assign]

            def run_tick():
                eng_r.evaluate_resting_compensation_orders()  # legacy migration step (no-op here)
                return eng_r.process_compensation_queue(force_simulate_open=True)

            # Tick 1: leg 2 raises + abort save #1 fails -> legs 3..5 stopped; OTHER2 runs cleanly!
            run_tick()
            assert "TSM" not in sent_syms and "TXN" not in sent_syms and "MSFT" not in sent_syms
            assert "NVDA" in sent_syms and "AVGO" in sent_syms
            assert "AAPL" in sent_syms and "GOOGL" in sent_syms

            # Tick 2: recovery save #2 ALSO fails -> durable DB guard STILL stops legs 3..5!
            run_tick()
            assert [s for s in sent_syms if s in syms5] == ["NVDA", "AVGO"], (
                f"{loop_kind}/{exc_name} tick 2 leaked legs: {sent_syms}"
            )

            # Recovery finalizes leg 2 and pauses legs 3..5.
            run_tick()
            assert [s for s in sent_syms if s in syms5] == ["NVDA", "AVGO"], (
                f"{loop_kind}/{exc_name} tick 3 leaked legs: {sent_syms}"
            )
            comps_a = [db_r.get_compensation_order(lg["compensation_id"]) for lg in q_a["legs"]]
            assert comps_a[0] is not None and comps_a[0].status == "executed"
            for idx_f, cf in enumerate(comps_a[1:], start=2):
                assert cf is not None and cf.status == ("failed" if idx_f == 2 else "queued"), (
                    f"{loop_kind}/{exc_name} leg {idx_f}: {cf.status if cf else None}"
                )
            comps_b = [db_r.get_compensation_order(lg["compensation_id"]) for lg in q_b["legs"]]
            assert all(cb is not None and cb.status == "executed" for cb in comps_b)














