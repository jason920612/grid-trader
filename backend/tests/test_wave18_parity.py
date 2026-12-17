"""Wave R18. Exercise real SQLite executions and the HTTP review contract without a broker."""
import json
from dataclasses import replace
from types import SimpleNamespace

import pytest
from fastapi.testclient import TestClient

from backend.brokers.base import BrokerOrderUpdate
from backend.engine.order_review import ReviewConflict
from backend.models import (
    BotConfig, BotETFConstituent, CustomETF, CustomETFConstituent, ManualPosition,
    OrderRecord, QueuedCompensationOrder, SpotOrderRequest,
)
from backend.tests.test_custom_etf import _frozen_session
from backend.tests.test_strategy_engine import make_engine


@pytest.fixture
def rig(tmp_path):
    db, md, engine = make_engine(tmp_path)
    md.set_override("SMH", 10)
    return SimpleNamespace(db=db, eng=engine, md=md)


def order(rig, side="BUY", qty=2, *, owner="spot", status="submitted", limit=10, name="a"):
    row = OrderRecord(
        id="order-" + name, broker_order_id="broker-" + name, broker_type="paper",
        symbol="SMH", action=side, quantity=qty, limit_price=limit, notional_usd=0, fee_usd=0,
        status=status, created_at="2026-12-01T12:00:00+00:00",
        bot_id=None if owner == "spot" else owner, cycle_count=1,
        leg_type={"spot": "spot", "etf": "custom_etf"}.get(owner, "manual_bot"),
    )
    return rig.db.save_order(row)


def report(rig, row, qty, price, *, fee=0, tentative=False, **extra):
    return rig.eng._process_single_order_update(BrokerOrderUpdate(
        broker_order_id=row.broker_order_id, symbol=row.symbol, action=row.action, order_qty=row.quantity,
        status="filled" if qty == row.quantity else "partially_filled", filled_qty=qty,
        avg_fill_price=price, price_is_tentative=tentative, **extra,
    ), manual_fee_override=fee)


def seed(rig, owner, shares=1, cost=10):
    position = dict(symbol="SMH", shares=shares, pure_cost=cost, total_cost_basis=cost,
                    avg_cost=round(cost / shares, 2) if shares else 0)
    if owner == "spot":
        if shares:
            rig.db.save_manual_position(ManualPosition(**position))
    elif owner == "etf":
        rig.db.save_custom_etf(CustomETF(
            id="etf", ticker="TEST", name="TEST",
            constituents=[CustomETFConstituent(**position, target_weight_pct=100)],
        ))
    else:
        bot = BotConfig(
            id=owner, name=owner, symbol="SMH", total_shares=shares, avg_cost=position["avg_cost"],
            total_cost_basis=cost, pure_cost=cost, budget_usd=5000, skim_ratio_pct=50, auto_reset_cycle=False,
        )
        if owner == "basket":
            bot.custom_etf_id = "fund"
            bot.pure_cost = None
            bot.etf_constituents = [BotETFConstituent(**position, target_weight_pct=100)]
        rig.db.save_bot(bot)


def position(rig, owner):
    if owner == "spot":
        return rig.db.get_manual_position("SMH")
    if owner == "etf":
        return rig.db.get_custom_etf("etf").constituents[0]
    bot = rig.db.get_bot(owner)
    return bot.etf_constituents[0] if owner == "basket" else bot


def total_cash(rig):
    pools = rig.db.get_pools()
    return round(pools.broker_cash_usd + pools.skimmed_cash_pool_usd, 2)


@pytest.mark.parametrize("tif", ["IOC", "FOK"])
def test_preopen_protective_conversion_never_changes_immediate_tif(rig, monkeypatch, tif):
    monkeypatch.setattr(type(rig.eng), "market", property(lambda self: "TW"))
    session = replace(_frozen_session("rth"), is_preopen_auction=True)
    sessions = iter([session])
    monkeypatch.setattr(rig.eng, "get_market_session", lambda: next(sessions))
    rig.md.set_override("2330", 500)
    req = SpotOrderRequest(symbol="2330", action="SELL", order_type="MKT", quantity=1000, tif=tif)
    with pytest.raises(ValueError, match="IOC／FOK.*ROD"):
        rig.eng.place_spot_order(req, bypass_rth_queue=True)
    assert not rig.db.list_orders()


@pytest.mark.parametrize("tif,comp_tif", [("IOC", "ROD"), ("FOK", "ROD"), ("ROD", "IOC"), ("ROD", "FOK")])
def test_immediate_best_open_neither_cancels_nor_replaces(rig, monkeypatch, tif, comp_tif):
    row = order(rig, "SELL", 1000)
    row.comp_id, row.tif = "open", tif
    rig.db.save_order(row)
    comp = QueuedCompensationOrder(
        id="open", symbol="SMH", action="SELL", source="spot", leg_type="spot", quantity=1000,
        order_type="MKT", cap_mode="best_open", original_trigger_price=10, reason="test",
        status="executed", tif=comp_tif,
    )
    rig.db.save_compensation_order(comp)
    monkeypatch.setattr(rig.eng, "get_market_session", lambda: _frozen_session("rth"))
    monkeypatch.setattr(rig.eng, "_check_broker_healthy_for_order", lambda: None)
    monkeypatch.setattr(rig.eng, "_request_cancel_order", lambda *a: pytest.fail("unexpected cancel"))
    monkeypatch.setattr(rig.eng, "place_spot_order", lambda *a, **kw: pytest.fail("unexpected replacement"))
    monkeypatch.setattr(rig.eng.broker, "get_quote", lambda *a: pytest.fail("unexpected price scan"))
    assert rig.eng._drive_open_mkt_reprices() == []
    row.status, row.mkt_reprice_requested = "cancelled", True
    rig.db.save_order(row)
    assert rig.eng._drive_open_mkt_reprices() == []
    saved = rig.db.get_order_by_id(row.id)
    assert saved.mkt_reprice_done and not saved.mkt_reprice_requested
    assert len(rig.db.list_orders()) == 1


OWNERS = ["spot", "bot", "etf", "basket"]


@pytest.mark.parametrize("owner", OWNERS)
def test_broker_reprices_overfill_once(rig, owner):
    seed(rig, owner)
    sell = order(rig, "SELL", owner=owner)
    cash = total_cash(rig)
    report(rig, sell, 2, 10, tentative=True)
    report(rig, sell, 2, 12)
    assert report(rig, sell, 2, 12) is None
    assert total_cash(rig) == cash + 24
    assert rig.db.list_order_fills(sell.id)[0]["excess_cash_delta"] == 120000
    assert rig.db.get_pools().skimmed_cash_pool_usd == (1 if owner in ("bot", "basket") else 0)
    if owner == "spot":
        assert rig.db.get_total_manual_realized_pnl_usd() == 2
    else:
        assert rig.db.get_order_by_id(sell.id).booked_realized_profit_usd == 2


@pytest.mark.parametrize("owner", OWNERS)
def test_overfill_late_correction_allocates_fee_and_reverses(rig, owner):
    seed(rig, owner)
    row = order(rig, "SELL", owner=owner)
    start = total_cash(rig)
    report(rig, row, 2, 10, fee=0.01, tentative=True)
    before = rig.db.get_order_by_id(row.id)
    result = rig.eng.resolve_review_order(
        row.id, "mark_filled", fill_price=12, fee_usd=0.03, expected_revision=before.review_revision(),
        idempotency_key="overfill-price",
    )
    fill, = rig.db.list_order_fills(row.id)
    assert (fill["owned_qty"], fill["excess_qty"], fill["excess_cash_delta"]) == (1, 1, 119800)
    assert total_cash(rig) == round(start + 23.97, 2)
    if owner == "spot":
        assert rig.db.get_total_manual_realized_pnl_usd() == 1.99
    else:
        assert result["order"]["booked_realized_profit_usd"] == 1.99
        assert position(rig, owner).fees_paid_usd == 0.01
    assert rig.db.get_pools().skimmed_cash_pool_usd == (1 if owner in ("bot", "basket") else 0)
    correction = next(c for c in rig.db.list_ledger() if c.tier_label == "超額賣出校正")
    assert (correction.principal_returned_usd, correction.realized_profit_usd) == (1.98, 0)
    restored = rig.eng.reverse_manual_fill(row.id, expected_revision=result["order"]["review_revision"])["order"]
    assert restored["status"] == "filled" and restored["tentative_fill_price"]
    assert not restored["fee_manually_verified"]
    assert rig.db.list_order_fills(row.id)[0]["excess_cash_delta"] == 100000
    assert total_cash(rig) == round(start + 19.99, 2)
    assert rig.db.get_pools().skimmed_cash_pool_usd == 0


@pytest.mark.parametrize("owner", OWNERS)
def test_manual_overfill_reverses_owned_and_excess_separately(rig, owner):
    seed(rig, owner)
    row = order(rig, "SELL", owner=owner, status="needs_review")
    start = total_cash(rig)
    result = rig.eng.resolve_review_order(row.id, "mark_filled", fill_price=12, fee_usd=1, idempotency_key="sale-fill")
    assert rig.db.list_order_fills(row.id)[0]["excess_cash_delta"] == 115000
    rig.eng.reverse_manual_fill(row.id, expected_revision=result["order"]["review_revision"])
    assert total_cash(rig) == start
    assert position(rig, owner).pure_cost == 10
    assert not rig.db.list_order_fills(row.id)
    entries = [c for c in rig.db.list_ledger() if c.shares_sold < 0]
    assert any((c.shares_sold, c.gross_proceeds_usd, c.fee_usd, c.principal_returned_usd,
                c.realized_profit_usd) == (-1, -12, -0.5, -11.5, 0) for c in entries)
    if owner == "spot":
        with rig.db.atomic() as conn:
            undo = json.loads(conn.execute("SELECT data FROM manual_realized_pnl ORDER BY rowid DESC LIMIT 1").fetchone()[0])
        assert (undo["shares_sold"], undo["gross_proceeds_usd"], undo["fee_usd"]) == (-1, -12, -0.5)
        assert rig.db.get_total_manual_realized_pnl_usd() == 0
    else:
        assert sorted(c.realized_profit_usd for c in entries) == [-1.5, 0]
        assert sum(c.gross_proceeds_usd for c in rig.db.list_ledger()) == 0


@pytest.mark.parametrize("owner", OWNERS)
def test_buy_replay_corrects_held_cost_and_prior_sale_then_undo(rig, owner):
    seed(rig, owner, 0, 0)
    buy = order(rig, owner=owner)
    sale = order(rig, "SELL", 1, owner=owner, name="sale")
    report(rig, buy, 2, 10, tentative=True)
    report(rig, sale, 1, 10)
    before = total_cash(rig)
    result = rig.eng.resolve_review_order(
        buy.id, "mark_filled", fill_price=9, fee_usd=0, idempotency_key="replay-buy",
    )
    held = position(rig, owner)
    assert (held.total_cost_basis, held.pure_cost, held.avg_cost) == (9, 9, 9)
    assert total_cash(rig) == before + 2
    if owner == "spot":
        assert rig.db.get_total_manual_realized_pnl_usd() == held.realized_pnl_usd == 1
    elif owner == "etf":
        assert held.realized_pnl_usd == rig.db.get_custom_etf("etf").realized_pnl_usd == 1
    else:
        assert rig.db.get_bot(owner).realized_profit_usd == rig.db.get_order_by_id(sale.id).booked_realized_profit_usd == 1
        assert rig.db.get_pools().skimmed_cash_pool_usd == 0.5
    rig.eng.reverse_manual_fill(buy.id, expected_revision=result["order"]["review_revision"])
    assert position(rig, owner).pure_cost == 10
    assert rig.db.get_order_by_id(sale.id).booked_realized_profit_usd == 0
    assert total_cash(rig) == before
    assert rig.db.get_total_manual_realized_pnl_usd() == rig.db.get_pools().skimmed_cash_pool_usd == 0


def test_buy_replay_uses_dual_half_even_costs_and_chronological_rows(rig):
    buy = order(rig, limit=11)
    report(rig, buy, 2, 10.005, tentative=True)
    report(rig, order(rig, "SELL", 1, name="s1"), 1, 10)
    report(rig, order(rig, "BUY", 1, name="b2"), 1, 8)
    report(rig, order(rig, "SELL", 1, name="s2"), 1, 10)
    # 20.01 -> 20.02. First sale releases 10.00 -> 10.01 and both remaining bases are identical.
    report(rig, buy, 2, 10.01)
    assert position(rig, "spot").pure_cost == 9.01
    assert rig.db.get_total_manual_realized_pnl_usd() == 0.99
    assert rig.db.list_order_fills(buy.id)[0]["notional_usd"] == 20.02


@pytest.mark.parametrize("manual", [False, True])
def test_confirmation_and_new_shares_settle_in_one_transaction(rig, manual):
    buy = order(rig, qty=3)
    report(rig, buy, 2, 10, tentative=True)
    report(rig, order(rig, "SELL", 1, name="sale"), 1, 10)
    start = total_cash(rig)
    if manual:
        partial = rig.db.get_order_by_id(buy.id)
        partial.status = "needs_review"
        rig.db.save_order(partial)
        marked = rig.eng.resolve_review_order(
            buy.id, "mark_filled", filled_quantity=3, fill_price=9, fee_usd=0,
            idempotency_key="new-shares", expected_revision=partial.review_revision(),
        )
    else:
        report(rig, buy, 3, 9)
    assert [r["notional_usd"] for r in rig.db.list_order_fills(buy.id)] == [18, 9]
    assert position(rig, "spot").pure_cost == 18
    assert rig.db.get_total_manual_realized_pnl_usd() == 1
    assert total_cash(rig) == start - 7
    if manual:
        rig.eng.reverse_manual_fill(buy.id, expected_revision=marked["order"]["review_revision"])
        assert [r["notional_usd"] for r in rig.db.list_order_fills(buy.id)] == [20]
        assert position(rig, "spot").pure_cost == 10
        assert rig.db.get_total_manual_realized_pnl_usd() == 0 and total_cash(rig) == start


@pytest.mark.parametrize("owner", ["bot", "etf", "basket"])
def test_transfer_combines_principal_and_preserves_remainder(rig, owner):
    seed(rig, "spot", 300, 304)
    seed(rig, owner, 300, 302)
    if owner == "etf":
        rig.eng.delete_custom_etf(owner, transfer_shares_to_manual=True)
    else:
        rig.eng.delete_bot(owner, transfer_shares_to_manual=True)
    pos = position(rig, "spot")
    assert (pos.shares, pos.total_cost_basis, pos.pure_cost, pos.avg_cost) == (600, 606, 606, 1.01)
    assert "pure_cost" not in pos.model_dump()
    seed(rig, "bot", 300, 304)
    rig.eng.transfer_manual_shares_to_bot("bot", 125)
    assert position(rig, "bot").pure_cost == 430.25
    assert position(rig, "spot").pure_cost == 479.75
    rig.eng.transfer_bot_shares_to_manual("bot")
    assert position(rig, "spot").pure_cost == 910
    assert not position(rig, "bot").pure_cost
    assert json.loads(rig.db.get_kv("manual_transfer_ckpt:SMH"))["gross_raw"] == 9100000


def test_transfer_checkpoint_keeps_prior_basis_during_buy_replay(rig):
    seed(rig, "bot", 2, 20)
    rig.eng.transfer_bot_shares_to_manual("bot")
    buy = order(rig)
    report(rig, buy, 2, 10, tentative=True)
    report(rig, order(rig, "SELL", 2, name="sold"), 2, 10)
    report(rig, buy, 2, 9)
    assert position(rig, "spot").pure_cost == 19
    assert rig.db.get_total_manual_realized_pnl_usd() == 1


@pytest.mark.parametrize("side,bad,first", [("BUY", 10.0001, 9), ("SELL", 9.9999, 11)])
@pytest.mark.parametrize("kind", ["cumulative", "delta", "reprice", "manual", "manual_delta", "exact"])
def test_strict_limits_preserve_reservations_and_original_fills(rig, side, bad, first, kind):
    if side == "SELL":
        seed(rig, "spot", 2, 20)
    row = order(rig, side)
    if kind in ("delta", "manual_delta", "reprice"):
        report(rig, row, 1, first, tentative=kind == "reprice")
    saved = rig.db.get_order_by_id(row.id)
    cash = total_cash(rig)
    executions = rig.db.list_order_fills(row.id)
    if kind.startswith("manual"):
        saved.status = "needs_review"
        rig.db.save_order(saved)
        with pytest.raises(ValueError, match="限價"):
            rig.eng.resolve_review_order(row.id, "mark_filled", fill_price=bad if kind == "manual" else 10)
    elif kind == "exact":
        report(rig, row, 1, 10, exact_cum_value=bad)
    else:
        report(rig, row, 2 if kind == "delta" else 1, 10 if kind == "delta" else bad)
    after = rig.db.get_order_by_id(row.id)
    assert after.status == "needs_review" and after.filled_quantity == saved.filled_quantity
    assert row.id in {o.id for o in rig.db.list_reserved_orders()}
    assert rig.db.list_order_fills(row.id) == executions
    assert total_cash(rig) == cash


def test_unattributed_sell_cannot_be_repriced(rig):
    seed(rig, "bot")
    row = order(rig, "SELL", owner="bot")
    report(rig, row, 2, 10, tentative=True)
    with rig.db.atomic() as conn:
        conn.execute("UPDATE order_fills SET owned_qty=NULL, excess_qty=0, excess_cash_delta=0")
    cash = total_cash(rig)
    assert report(rig, row, 2, 12)["event"] == "order_needs_review"
    assert total_cash(rig) == cash
    assert rig.db.get_order_by_id(row.id).notional_usd == 20
    assert rig.db.get_bot("bot").realized_profit_usd == 0


@pytest.mark.parametrize("side,first", [("BUY", 9), ("SELL", 11)])
def test_confirmed_prefix_cannot_be_replaced_by_an_illegal_implied_price(rig, side, first):
    if side == "SELL":
        seed(rig, "spot", 2, 20)
    row = order(rig, side)
    report(rig, row, 1, first)
    report(rig, row, 2, first, tentative=True)
    cash, fills = total_cash(rig), rig.db.list_order_fills(row.id)
    assert report(rig, row, 2, 10)["event"] == "order_needs_review"
    assert rig.db.list_order_fills(row.id) == fills and total_cash(rig) == cash
    rig.eng.resolve_review_order(row.id, "mark_filled", fill_price=(first + 10) / 2, fee_usd=0)
    assert [r["fill_price"] for r in rig.db.list_order_fills(row.id)] == [first, 10]


def test_price_only_overfill_can_reverse_negative_net_proceeds(rig):
    seed(rig, "spot", 1, 1)
    sell = order(rig, "SELL", limit=1)
    report(rig, sell, 2, 1, tentative=True)
    cash = total_cash(rig)
    result = rig.eng.resolve_review_order(sell.id, "mark_filled", fill_price=1.2, fee_usd=3, idempotency_key="negative")
    assert rig.db.list_order_fills(sell.id)[0]["excess_cash_delta"] == -3000
    assert rig.db.get_total_manual_realized_pnl_usd() == -1.3
    rig.eng.reverse_manual_fill(sell.id, expected_revision=result["order"]["review_revision"])
    assert rig.db.list_order_fills(sell.id)[0]["excess_cash_delta"] == 10000
    assert total_cash(rig) == cash and rig.db.get_total_manual_realized_pnl_usd() == 0


def test_fee_only_keeps_per_fill_prices_and_verified_zero_survives_broker_confirmation(rig):
    row = order(rig)
    report(rig, row, 1, 9, fee=0.02, tentative=True)
    report(rig, row, 2, 9.5, fee=0.04, tentative=True)
    before = rig.db.get_order_by_id(row.id)
    args = dict(action="mark_filled", fee_only=True, fee_usd=0, expected_revision=before.review_revision(),
                idempotency_key="verified-fee")
    with pytest.raises(ValueError, match="單獨修正"):
        rig.eng.resolve_review_order(row.id, fill_price=9, **args)
    confirmed = rig.eng.resolve_review_order(row.id, **args)["order"]
    assert confirmed["fee_manually_verified"] and confirmed["tentative_fill_price"]
    assert [(f["fill_price"], f["fee_usd"]) for f in rig.db.list_order_fills(row.id)] == [(9, 0), (10, 0)]
    assert position(rig, "spot").total_cost_basis == 19
    report(rig, row, 2, 9, fee=None)
    fresh = rig.db.get_order_by_id(row.id)
    assert fresh.fee_manually_verified and not fresh.tentative_fill_price
    assert fresh.booked_fee_usd == 0 and position(rig, "spot").total_cost_basis == 18
    with pytest.raises(ReviewConflict):
        rig.eng.resolve_review_order(row.id, **args)
    with pytest.raises(ReviewConflict):
        rig.eng.reverse_manual_fill(row.id, expected_revision=confirmed["review_revision"])
    with pytest.raises(ValueError, match="均價校正"):
        rig.eng.reverse_manual_fill(row.id, expected_revision=fresh.review_revision())


@pytest.mark.parametrize("path", ["reverse", "reverse-manual-fill"])
def test_http_revision_replay_reversal_tombstone_and_remark(rig, monkeypatch, path):
    import backend.main as main

    monkeypatch.setattr(main, "_resolve_account", lambda request: (rig.db, rig.eng, rig.md))
    client = TestClient(main.app, headers={"X-Account-Id": "paper"})
    row = order(rig, status="needs_review")
    cash = total_cash(rig)
    initial = client.get("/api/orders").json()[0]
    assert initial["fee_manually_verified"] is False
    base = f"/api/orders/{row.id}"
    url = base + "/resolve-review"
    body = dict(action="mark_filled", fill_price=9, fee_usd=0, expected_revision=initial["review_revision"],
                idempotency_key="review-case-a")
    assert client.post(url, json={**body, "expected_revision": {}}).status_code == 409
    response = client.post(url, json=body)
    assert response.status_code == 200, response.text
    filled = response.json()["order"]
    revision = filled["review_revision"]
    assert revision["gross"] == 180000 and revision["fee_verified"] is True and len(revision["snapshot"]) == 64
    assert client.post(url, json=body).json()["idempotent_replay"]
    assert client.post(url, json={**body, "fill_price": 8}).status_code == 409
    assert total_cash(rig) == cash - 18
    reverse = base + "/" + path
    assert client.post(reverse, json={}).status_code == 409
    assert client.post(reverse, json={"expected_revision": body["expected_revision"]}).status_code == 409
    undone = client.post(reverse, json={"expected_revision": revision})
    assert undone.status_code == 200, undone.text
    current = undone.json()["order"]["review_revision"]
    assert current["reversed"] and current["status"] == "needs_review" and not current["fee_verified"]
    assert client.post(reverse, json={"expected_revision": revision}).status_code == 409
    for prefix in ("", "#http#"):
        assert rig.db.get_idempotency_result(prefix + "review-case-a")["status"] == "reversed"
    assert client.post(url, json=body).status_code == 409
    body["idempotency_key"] = "review-case-b"
    assert client.post(url, json=body).status_code == 409
    assert total_cash(rig) == cash and position(rig, "spot") is None
    body["expected_revision"] = current
    assert client.post(url, json=body).status_code == 200
    assert total_cash(rig) == cash - 18
    assert client.post(url, json={**body, "idempotency_key": "review-case-a"}).status_code == 409


def test_snapshot_divergence_prevents_undo_and_does_not_tombstone(rig):
    row = order(rig, status="needs_review")
    result = rig.eng.resolve_review_order(row.id, "mark_filled", fill_price=10, fee_usd=0, idempotency_key="snapshot-1")
    pos = position(rig, "spot")
    pos.pure_cost -= 0.01
    rig.db.save_manual_position(pos)
    cash = total_cash(rig)
    with pytest.raises(ValueError, match="禁止自動沖銷"):
        rig.eng.reverse_manual_fill(row.id, expected_revision=result["order"]["review_revision"])
    assert rig.db.get_idempotency_result("snapshot-1")["kind"] == "resolve_review"
    assert total_cash(rig) == cash and len(rig.db.list_order_fills(row.id)) == 1


def test_history_recent_window_union_order_and_review_closed(rig):
    with rig.db.atomic():
        old = [order(rig, name=status, status=status) for status in (
            "pending_submit", "unknown", "cancel_pending", "needs_review", "submitted", "partially_filled",
        )]
        tentative = order(rig, status="filled", name="pending-price")
        tentative.tentative_fill_price = True
        rig.db.save_order(tentative)
        for i in range(205):
            order(rig, name=str(i), status="cancelled")
        recent = order(rig, name="recent", status="needs_review")
    rows = rig.db.order_history()
    assert len(rows) == len({r["id"] for r in rows}) == 207
    assert [r["id"] for r in rows] == (
        [recent.id] + [f"order-{i}" for i in range(204, 5, -1)] + [tentative.id] + [r.id for r in reversed(old)]
    )
    assert {r["status"] for r in rows[-7:] if "review_revision" in r} == {
        "pending_submit", "unknown", "cancel_pending", "needs_review", "filled",
    }
    assert "review_revision" not in rows[1]
    closed = rig.eng.resolve_review_order(recent.id, "mark_cancelled")
    assert rig.db.order_history()[0]["review_revision"] == closed["order"]["review_revision"]
    assert closed["order"]["fee_manually_verified"] is False
