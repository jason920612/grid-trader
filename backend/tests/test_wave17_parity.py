"""Wave R17 accounting parity using the same fill sequences as the C++ tests."""
import sqlite3
from decimal import Decimal
from types import SimpleNamespace

import pytest

from backend.brokers.base import BrokerAccountBalance
from backend.engine.calculator import allocate
from backend.models import BotConfig, OrderRecord, SpotOrderRequest
from backend.tests.test_strategy_engine import make_engine, make_live_engine


def trade(side="SELL", qty=2, bot=None):
    return OrderRecord(
        id="r17-" + side, broker_order_id="br-" + side, broker_type="paper",
        symbol="SMH", action=side, quantity=qty, limit_price=1, notional_usd=0,
        fee_usd=0, status="submitted", created_at="2026-12-15T15:00:00Z",
        bot_id=bot.id if bot else None, leg_type="manual_bot" if bot else "spot",
    )


def holding(shares=2):
    return BotConfig(
        id="test17", name="test17", symbol="SMH", budget_usd=1000,
        total_shares=shares, total_cost_basis=5.35, pure_cost=5.35, avg_cost=2.68,
        auto_reset_cycle=False, skim_ratio_pct=50, status="holding",
    )


@pytest.mark.parametrize("available,clawback", [(1, 0.5), (0.2, 0.2), (0, 0)])
def test_cumulative_skim_and_half_even_basis(tmp_path, available, clawback):
    db, md, eng = make_engine(tmp_path)
    md.set_override("SMH", 4.68)
    q = md.get_quote("SMH")
    bot = holding()
    db.save_bot(bot)
    o = trade(bot=bot)
    start = db.get_pools().broker_cash_usd
    assert allocate(5.35, 1, 2) == Decimal("2.68")
    assert allocate(5.33, 1, 2) == Decimal("2.66")
    with db.atomic():
        eng._apply_sell_fill(bot, None, 1, 4.68, o, q, False, 4.68, 0)
    assert bot.total_cost_basis == bot.pure_cost == 2.67
    assert o.booked_realized_profit_usd == 2
    assert o.booked_skimmed_profit_usd == bot.skimmed_profit_usd == 1
    p = db.get_pools()
    assert p.skimmed_cash_pool_usd == 1
    p.skimmed_cash_pool_usd = available
    db.save_pools(p)
    with db.atomic():
        eng._apply_sell_fill(bot, None, 1, 1.67, o, q, True, 1.67, 0)
    assert db.get_order_by_id(o.id).booked_realized_profit_usd == 1
    assert o.booked_skimmed_profit_usd == bot.skimmed_profit_usd == 1 - clawback
    assert db.get_pools().skimmed_cash_pool_usd == available - clawback
    assert db.get_pools().broker_cash_usd == round(start + 5.35 + clawback, 2)
    assert bot.total_cost_basis == bot.pure_cost == 0


def test_negative_overfill_proceeds(tmp_path):
    db, md, eng = make_engine(tmp_path)
    md.set_override("SMH", 1)
    bot = holding(0)
    bot.total_cost_basis = bot.avg_cost = bot.pure_cost = 0
    db.save_bot(bot)
    start = db.get_pools().broker_cash_usd
    with db.atomic():
        eng._apply_sell_fill(bot, None, 2, 1, trade(bot=bot), md.get_quote("SMH"), True, 2, 4)
    assert db.get_pools().broker_cash_usd == start - 2
    assert db.list_ledger()[0].principal_returned_usd == -2
    assert bot.realized_profit_usd == 0


def test_spot_gross_survives_reload_and_overfill_is_separate(tmp_path):
    db, _, eng = make_engine(tmp_path)
    buy = trade("BUY", 300)
    for price, gross in [(1.02, 102), (1.01, 101), (1.01, 101)]:
        with db.atomic():
            eng._apply_spot_fill(buy, 100, price, gross, 0.01)
    pos = db.get_manual_position("SMH")
    assert (pos.pure_cost, pos.avg_cost, pos.total_cost_basis) == (304, 1.01, 304.03)
    assert "pure_cost" not in pos.model_dump()
    with db.atomic():
        eng._apply_spot_fill(trade(qty=150), 150, 1, 150, 0)
    pos = db.get_manual_position("SMH")
    assert (pos.shares, pos.pure_cost, pos.total_cost_basis) == (150, 152, 152.01)
    start = db.get_pools().broker_cash_usd
    with db.atomic():
        eng._apply_spot_fill(trade(qty=300), 300, 1, 300, 302)
    assert db.get_manual_position("SMH") is None
    assert db.get_pools().broker_cash_usd == start - 2
    assert db.list_ledger()[0].principal_returned_usd == -1
    assert db.get_total_manual_realized_pnl_usd() == -155.03


@pytest.mark.parametrize("tif", ["IOC", "FOK"])
@pytest.mark.parametrize("qty,closing", [(1, False), (1001, False), (1000, True)])
def test_tw_immediate_tif_preserved_or_rejected(tmp_path, monkeypatch, tif, qty, closing):
    db, _, eng = make_engine(tmp_path)
    monkeypatch.setattr(type(eng), "market", property(lambda self: "TW"))
    session = SimpleNamespace(is_closing_auction=closing)
    monkeypatch.setattr(eng, "get_market_session", lambda: session)
    req = SpotOrderRequest(symbol="2330", action="BUY", order_type="MKT", tif=tif, quantity=qty)
    for fn in (eng.preview_spot_order, eng.place_spot_order):
        with pytest.raises(ValueError, match="IOC／FOK.*ROD"):
            fn(req)
    assert not db.list_open_orders()
    eng._check_tw_immediate_tif("ROD", qty, session)
    eng._check_tw_immediate_tif(tif, 1000, SimpleNamespace(is_closing_auction=False))


def test_positions_must_be_verified_again_after_failure(tmp_path, monkeypatch):
    db, _, live, eng = make_live_engine(tmp_path)
    cash = db.get_pools().broker_cash_usd
    live.balance = BrokerAccountBalance(currency="USD", available_cash_usd=cash, total_cash_usd=cash)
    assert eng.reconcile_positions()["status"] == "matched"

    def failed():
        raise RuntimeError("unavailable")

    for fn in (lambda: None, failed):
        monkeypatch.setattr(live, "list_positions", fn)
        result = eng.reconcile_positions()
        assert result["positions_verified"] is False
        assert result["status"] == eng._last_reconciliation["status"] == "unverified"
    monkeypatch.setattr(live, "list_positions", lambda: [])
    assert eng.reconcile_positions()["status"] == "matched"
    monkeypatch.setattr(live, "get_account_balance", failed)
    result = eng.reconcile_positions()
    assert result["positions_verified"] is True
    assert result["status"] == "unverified"


def test_correction_cannot_draw_from_another_orders_skim(tmp_path):
    db, md, eng = make_engine(tmp_path)
    md.set_override("SMH", 4.68)
    bot = holding()
    bot.skimmed_profit_usd = 7
    db.save_bot(bot)
    pools = db.get_pools()
    pools.skimmed_cash_pool_usd = 7
    db.save_pools(pools)
    o = trade(bot=bot)
    o.filled_quantity = 1
    o.tentative_fill_price = True
    o.fill_price = o.notional_usd = o.cum_filled_value_usd = 4.68
    with db.atomic():
        db.require_new_order_fill(o.id, o.broker_order_id, "SMH", "SELL", 1, 1, 4.68, 4.68, 0)
        eng._apply_sell_fill(bot, None, 1, 4.68, o, md.get_quote("SMH"), False, 4.68, 0)
    assert db.get_pools().skimmed_cash_pool_usd == 8
    eng._apply_tentative_price_correction(o, 1.00)
    assert db.get_pools().skimmed_cash_pool_usd == 7
    assert db.get_bot(bot.id).skimmed_profit_usd == 7
    assert db.get_order_by_id(o.id).booked_skimmed_profit_usd == 0


def test_duplicate_fill_and_cumulative_cent_allocation(tmp_path):
    db, _, _ = make_engine(tmp_path)
    args = ("ord", "br", "SMH", "BUY", 1)
    with db.atomic() as conn:
        for qty in range(1, 5):
            db.require_new_order_fill(*args, qty, 2, 2, 0)
        assert db.record_order_fill(*args, 1, 2, 2, 0) is False
        db.adjust_order_fills_for_price_correction("ord", 1.3375, 5.35, 0.02)
        rows = conn.execute(
            "SELECT notional_usd,fee_usd FROM order_fills WHERE order_id='ord' ORDER BY cum_filled_qty"
        ).fetchall()
        assert [tuple(row) for row in rows] == [(1.34, 0), (1.34, 0.01), (1.33, 0.01), (1.34, 0)]
    with pytest.raises(sqlite3.IntegrityError), db.atomic():
        db.require_new_order_fill(*args, 1, 2, 2, 0)
    with pytest.raises(sqlite3.IntegrityError), db.atomic() as conn:
        conn.execute("CREATE TRIGGER no_fill BEFORE INSERT ON order_fills BEGIN SELECT RAISE(IGNORE); END")
        db.record_order_fill(*args, 5, 2, 2, 0)


def test_missing_modern_execution_cannot_clear_review(tmp_path):
    db, _, eng = make_engine(tmp_path)
    o = trade("BUY")
    o.status = "partially_filled"
    o.filled_quantity = 1
    o.notional_usd = o.cum_filled_value_usd = o.fill_price = 1
    o.tentative_fill_price = True
    db.save_order(o)
    before = db.get_pools().broker_cash_usd
    ev = eng._process_single_order_update(SimpleNamespace(
        broker_order_id=o.broker_order_id, status="filled", filled_qty=2, avg_fill_price=1,
    ))
    assert ev["event"] == "order_needs_review"
    assert db.get_order_by_id(o.id).status == "needs_review"
    assert db.get_pools().broker_cash_usd == before
    with pytest.raises(sqlite3.IntegrityError):
        db.adjust_order_fills_for_price_correction(o.id, 0.9, 0.9, 0)
    o.legacy_without_fills = True
    db.save_order(o)
    assert db.booked_fills_match(db.get_order_by_id(o.id))
