"""R23 regression cases with an isolated ledger, local SDK reports and a simulated order gateway."""
import json
from dataclasses import replace
from types import SimpleNamespace

import pytest

from backend.brokers.base import BrokerOrderResult, BrokerOrderUpdate
from backend.brokers.shioaji_common import parse_execution
from backend.engine import strategy_engine
from backend.engine.calculator import cents
from backend.engine.order_review import ReviewConflict
from backend.models import TradeCustomETFRequest
from backend.tests.test_custom_etf import _frozen_session
from backend.tests.test_wave18_parity import order, position, report, rig, seed, total_cash
from backend.tests.test_wave19_parity import basket, current, enqueue, http, send, submitted, tw
from backend.tests.test_wave20_parity import DAY
from backend.tests.test_wave22_parity import deal, fees, observe, slices
from backend.tests.test_wave24_parity import inventory, manual_buy, settle


def tw_report(row, *deals):
    qty = sum(d["quantity"] for d in deals)
    wire = SimpleNamespace(status="Filled" if qty == row.quantity else "PartFilled",
                           deal_quantity=qty, deals=deals, trade_date=DAY)
    return parse_execution(wire, order_id=row.broker_order_id, symbol=row.symbol, action=row.action,
                           quantity=row.quantity, limit=row.limit_price, us=False, multiplier=1)


@pytest.mark.parametrize("mode", ["advance", "single_chunk", "poll"])
@pytest.mark.parametrize("owner", ["spot", "bot", "etf", "basket"])
def test_tw_deals_straddle_sale(tw, monkeypatch, mode, owner):
    seed(tw, owner, 1, 100)
    if owner in ("bot", "basket"):
        tw.db.save_bot(tw.db.get_bot(owner).model_copy(update={"auto_reset_cycle": True}))
    buy = order(tw, qty=2, limit=110, owner=owner)
    sale = order(tw, "SELL", name="sale", qty=1, limit=105, owner=owner)
    # Poll after all three executions. The first trade has a timestamp before it has a price.
    monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: DAY + "T15:00:04+00:00")
    confirmed = tw_report(buy, deal(3, qty=1, price=110), deal(1, qty=1, price=90))
    sold = tw_report(sale, deal(2, qty=1, price=105))
    if mode == "poll":
        updates = {u.broker_order_id: u for u in (sold, confirmed)}
        for update, part, _ in tw.eng._ordered_sync_updates(updates, updates):
            tw.eng._process_single_order_update(update, fill_slice=part, manual_fee_override=0)
    else:
        send(tw, tw_report(buy, deal(1, qty=1 if mode == "advance" else 2, price=None)))
        assert current(tw, buy).tentative_fill_price
        assert tw.db.list_order_fills(buy.id)[0]["created_at"].startswith(DAY + "T15:00:01.")
        send(tw, sold)
        send(tw, confirmed)
    rows = tw.db.list_order_fills(buy.id)
    assert [(r["notional_usd"], r["deal_seq"]) for r in rows] == [(90, "1"), (110, "3")]
    assert current(tw, sale).booked_realized_profit_usd == 10
    assert position(tw, owner).total_cost_basis == 205
    assert not current(tw, buy).tentative_fill_price
    assert tw.db.booked_fills_match(current(tw, buy))


def test_tw_aggregate_without_deals_uses_confirmed_average(tw):
    buy = order(tw, qty=2, limit=110)
    report(tw, buy, 1, 110, tentative=True)
    report(tw, buy, 2, 100)
    assert [r["notional_usd"] for r in tw.db.list_order_fills(buy.id)] == [100, 100]


@pytest.mark.parametrize("owner", ["bot", "etf", "basket"])
def test_confirmed_sale_time_precedes_already_booked_purchase(rig, owner, monkeypatch):
    seed(rig, owner, 10, 1000)
    settle(rig, order(rig, qty=10, limit=101, owner=owner), 2, 101)
    sale = order(rig, "SELL", qty=5, limit=105, name="sale", owner=owner)
    monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: DAY + "T15:00:03+00:00")
    report(rig, sale, 5, 105, tentative=True)
    assert current(rig, sale).booked_realized_profit_usd == 22.50
    cash = total_cash(rig)
    settle(rig, sale, 1, 105)
    assert current(rig, sale).booked_realized_profit_usd == 25
    assert position(rig, owner).total_cost_basis == 1510
    assert total_cash(rig) == cash


@pytest.mark.parametrize("owner", ["bot", "core_dca", "etf", "basket"])
@pytest.mark.parametrize("later_sale", [False, True])
def test_late_sell_books_historical_cost_and_reprices_later_sales(rig, owner, later_sale):
    seed(rig, owner, 10, 1000)
    if owner == "core_dca":
        rig.db.save_bot(rig.db.get_bot(owner).model_copy(update={"strategy_type": owner}))
    late = order(rig, "SELL", qty=5, limit=105, name="late", owner=owner)
    settle(rig, order(rig, qty=10, limit=101, owner=owner), 2, 101)
    if later_sale:
        last = order(rig, "SELL", qty=3, limit=110, name="last", owner=owner)
        settle(rig, last, 3, 110)
    cash = total_cash(rig)
    settle(rig, late, 1, 105)
    settle(rig, late, 1, 105)
    entry, = [r for r in rig.db.list_ledger() if r.shares_sold == 5]
    assert (entry.avg_cost, entry.principal_returned_usd, entry.realized_profit_usd) == (100, 500, 25)
    assert current(rig, late).booked_realized_profit_usd == 25
    assert total_cash(rig) == cents(cash, 525)
    held = position(rig, owner)
    basis, pnl = (1208, 53) if later_sale else (1510, 25)
    assert held.pure_cost == held.total_cost_basis == basis
    assert (held.shares if owner in ("basket", "etf") else held.total_shares) == (12 if later_sale else 15)
    assert cents(*(r.realized_profit_usd for r in rig.db.list_ledger())) == pnl
    if later_sale:
        assert current(rig, last).booked_realized_profit_usd == 28
    if owner == "etf":
        assert held.realized_pnl_usd == rig.db.get_custom_etf(owner).realized_pnl_usd == pnl
    else:
        bot = rig.db.get_bot(owner)
        assert (bot.total_cost_basis, bot.realized_profit_usd) == (basis, pnl)
        assert rig.db.get_pools().skimmed_cash_pool_usd == bot.skimmed_profit_usd == pnl / 2
        assert current(rig, late).booked_skimmed_profit_usd == 12.50


@pytest.mark.parametrize("owner,reset", [("bot", False), ("basket", False), ("etf", False),
                                          ("bot", True), ("basket", True)])
def test_late_sell_fails_before_historical_short_or_cycle_reset(rig, owner, reset):
    seed(rig, owner, 5, 500)
    if reset:
        rig.db.save_bot(rig.db.get_bot(owner).model_copy(update={"auto_reset_cycle": True}))
    late = order(rig, "SELL", qty=5 if reset else 6, limit=105, name="late", owner=owner)
    settle(rig, order(rig, qty=10, limit=101, owner=owner), 2, 101)
    before = position(rig, owner), rig.db.get_pools(), rig.db.list_ledger()
    result = settle(rig, late, 1, 105)
    assert result["event"] == "order_needs_review"
    assert current(rig, late).status == "needs_review" and not rig.db.list_order_fills(late.id)
    assert (position(rig, owner), rig.db.get_pools(), rig.db.list_ledger()) == before


@pytest.mark.parametrize("conflict", [None, "b", "c", "verified_b", "verified_c_mismatch"])
def test_reversal_reprices_preexisting_b_after_inserted_c(rig, conflict):
    fees(rig, monthly_fee_cap_usd=1500)
    a = order(rig, qty=10, limit=100)
    b = rig.db.save_order(order(rig, name="b", qty=4, limit=100).model_copy(update={"symbol": "QQQ"}))
    c = rig.db.save_order(order(rig, name="c", qty=1, limit=110).model_copy(update={"symbol": "SPY"}))
    for row, seq in ((a, 1), (b, 3)):
        rig.eng._process_single_order_update(observe(row, deal(seq, qty=row.quantity)))
    a = rig.db.save_order(current(rig, a).model_copy(update={"tentative_fill_price": True}))
    marked = rig.eng.resolve_review_order(a.id, "mark_filled", fill_price=99)
    assert b.id not in json.loads(current(rig, a).manual_fill_snapshot_json)["post_downstream"]
    rig.eng._process_single_order_update(observe(c, deal(2, qty=1, price=110)))
    assert slices(rig, b) == [.32]
    if conflict == "b":
        rig.eng._apply_tentative_price_correction(current(rig, b), 100, fee_only=True, fee_override=.33)
    elif conflict in ("c", "verified_c_mismatch"):
        # Even a later fill that remains below the cap must match its historical rate.
        rig.eng._apply_tentative_price_correction(current(rig, c), 110, fee_only=True, fee_override=.33)
    if conflict in ("verified_b", "verified_c_mismatch"):
        locked = current(rig, b if conflict == "verified_b" else c)
        rig.db.save_order(locked.model_copy(update={"fee_manually_verified": True}))
    cash = total_cash(rig)

    def reverse():
        rig.eng.reverse_manual_fill(a.id, expected_revision=marked["order"]["review_revision"])

    if conflict:
        before = [current(rig, row) for row in (a, b, c)]
        with pytest.raises(ReviewConflict):
            reverse()
        assert total_cash(rig) == cash and slices(rig, b) == ([.33] if conflict == "b" else [.32])
        assert [current(rig, row) for row in (a, b, c)] == before
    else:
        reverse()
        assert slices(rig, b) == [10] and current(rig, b).booked_fee_usd == 10
        assert rig.db.get_manual_position("QQQ").total_cost_basis == 410
        assert total_cash(rig) == cents(cash, -10, -.01, -9.68)


@pytest.mark.parametrize("filled", [2, 3, 10])
def test_pos_prot_triggered_reserves_only_outstanding_shares(rig, filled):
    seed(rig, "spot", 4, 400)
    a = manual_buy(rig)
    rig.db.set_kv("pos_prot:QQQ", "invalid")
    rig.db.set_kv("pos_prot:SMH", json.dumps({"rules": [
        {"status": "triggered", "target_shares": 7, "filled_shares": filled},
        {"status": "armed", "target_shares": 100, "filled_shares": 0},
    ]}))
    if filled == 2:
        with pytest.raises(ReviewConflict, match="圈存"):
            rig.eng.reverse_manual_fill(a.id, expected_revision=a.review_revision())
        assert current(rig, a) == a
    else:
        rig.eng.reverse_manual_fill(a.id, expected_revision=a.review_revision())
        assert position(rig, "spot").shares == 4


def test_legacy_and_shared_protection_commitments_add_up(rig):
    seed(rig, "spot", 4, 400)
    a = manual_buy(rig)
    rig.db.set_kv("spot_protection:SMH", json.dumps(dict(status="triggered", quantity=2)))
    rig.db.set_kv("pos_prot:SMH", json.dumps({"rules": [
        dict(status="triggered", target_shares=4, filled_shares=1)
    ]}))
    with pytest.raises(ReviewConflict, match="圈存"):
        rig.eng.reverse_manual_fill(a.id, expected_revision=a.review_revision())
    assert current(rig, a) == a


@pytest.mark.parametrize("remaining", [4, 5])
def test_linked_protection_counts_only_uncovered_shares(rig, remaining):
    seed(rig, "spot", 4, 400)
    a = manual_buy(rig)
    child = order(rig, "SELL", qty=2, limit=101, name="linked")
    rig.db.set_kv("pos_prot:SMH", json.dumps({"rules": [
        dict(status="triggered", target_shares=remaining + 1, filled_shares=1, order_id=child.id)
    ]}))
    if remaining > 4:
        with pytest.raises(ReviewConflict, match="圈存"):
            rig.eng.reverse_manual_fill(a.id, expected_revision=a.review_revision())
        assert current(rig, a) == a
    else:
        rig.eng.reverse_manual_fill(a.id, expected_revision=a.review_revision())
        assert position(rig, "spot").shares == 4


@pytest.mark.parametrize("raw", ["{", "{}", '{"rules":null}', '{"rules":[{"status":"triggered"}]}',
                                 '{"rules":[{"status":"triggered","target_shares":5,"filled_shares":false}]}'])
def test_corrupt_pos_prot_aborts_reversal(rig, raw):
    a = manual_buy(rig)
    rig.db.set_kv("pos_prot:SMH", raw)
    before = total_cash(rig), position(rig, "spot"), current(rig, a)
    with pytest.raises(ReviewConflict):
        rig.eng.reverse_manual_fill(a.id, expected_revision=a.review_revision())
    assert (total_cash(rig), position(rig, "spot"), current(rig, a)) == before


def pause_basket(basket):
    inventory(basket, 1500)
    req = TradeCustomETFRequest(action="BUY", budget_usd=100000, tif="ROD")
    basket.responses.append(("unknown", "timeout"))
    basket.eng.trade_custom_etf("wave", req, "w25-original")
    return req, basket.db.get_order_by_broker_id("leg-1")


def test_unknown_http_receipt_keeps_actual_basket(basket, http):
    basket.responses.append(("unknown", "timeout"))
    body = dict(action="BUY", budget_usd=100000, tif="ROD", idempotency_key="w25-unknown")
    response = http.post("/api/custom-etfs/wave/trade", json=body)
    assert response.status_code == 400 and response.headers["X-Order-Outcome"] == "unknown"
    result = response.json()
    assert result["unknown"] and result["detail"] and result["etf_id"] == "wave"
    assert result["planned_count"] == len(result["legs"]) == 2
    assert result["legs"][0]["order"]["idempotency_key"].startswith("w25-unknown|etf|")
    assert result["legs"][1]["status"] == "skipped_unknown_order"
    assert result["etf"]["has_pending_resume"] and result["etf"]["has_unclear_orders"]


def test_manual_etf_unknown_http_receipt_keeps_legs(rig, http, monkeypatch):
    receipt = dict(event="etf_bot_basket_sent", etf_basket=True, unknown=True, planned_count=2,
                   legs=[{"status": "needs_review"}, {"status": "deferred"}], message="核對中")
    monkeypatch.setattr(rig.eng, "place_manual_bot_order", lambda *a, **k: receipt)
    res = http.post("/api/bots/basket/manual-order", json=dict(action="BUY", budget_usd=200, idempotency_key="w25-basket"))
    assert res.status_code == 400 and res.headers["X-Order-Outcome"] == "unknown"
    assert res.json() == {**receipt, "detail": "自組 ETF 委託狀態不明：核對中"}


@pytest.mark.parametrize("mode", ["cancel", "sell", "queue_sell"])
def test_confirmed_working_allows_exit_and_retires_original_snapshot(basket, mode):
    b = basket
    buy, first = pause_basket(b)
    sell = TradeCustomETFRequest(action="SELL", sell_ratio_pct=100, tif="ROD", queue_for_open=mode == "queue_sell")
    for req in (buy, sell, TradeCustomETFRequest(action="REBALANCE", tif="ROD")):
        p = b.eng.preview_custom_etf_trade("wave", req)
        assert p["has_pending_resume"] is True and p["has_unclear_orders"] is True
    with pytest.raises(ValueError):
        b.eng.trade_custom_etf("wave", sell, "w25-exit")
    assert b.db.pending_etf_resumes() == [("wave", "w25-original")]
    send(b, replace(submitted(first), trade_date_ymd=DAY))
    for dto in (b.eng.list_custom_etfs()[0], b.eng.preview_custom_etf_trade("wave", sell)):
        assert dto["has_pending_resume"] is True and dto["has_unclear_orders"] is False
        assert dto["open_orders_count"] == 1
    if mode == "cancel":
        assert b.eng.cancel_custom_etf_compensations("wave")["cancelled"] == 1
        assert b.eng.cancel_custom_etf_compensations("wave")["cancelled"] == 0
    else:
        result = b.eng.trade_custom_etf("wave", sell, "w25-exit")
        assert result["action"] == "SELL"
        assert result.get("queued", False) == (mode == "queue_sell")
    assert not b.db.pending_etf_resumes()
    cached = b.db.get_idempotency_result("w25-original")
    count = len(b.calls)
    replayed = b.eng.trade_custom_etf("wave", buy, "w25-original")
    for receipt in (cached["result"], replayed):
        assert receipt["event"] == "custom_etf_cancelled"
        assert receipt["cancelled"] is True and receipt["resumable"] is False
        assert receipt["cancelled_count"] == 1 and receipt["skipped_count"] == 0
        assert receipt["unknown"] is False and receipt["legs"][0]["status"] == "submitted"
        assert receipt["legs"][1]["status"] == "cancelled" and not receipt["legs"][1]["order"]
        assert receipt["etf"]["has_pending_resume"] is False
    assert replayed["idempotent_replay"] and len(b.calls) == count
    assert current(b, first).status == "submitted"


@pytest.mark.parametrize("block", ["missing_proof", "queued_buy", "write_failure"])
def test_failed_exit_preserves_pending_plan(basket, monkeypatch, block):
    b = basket
    _, first = pause_basket(b)
    send(b, replace(submitted(first), trade_date_ymd=DAY))
    before = b.db.get_idempotency_result("w25-original")
    if block == "missing_proof":
        b.db.delete_kv("etf_working:" + first.id)
    elif block == "queued_buy":
        enqueue(b, 10)
    else:
        def fail(order):
            raise RuntimeError("simulated order write failure")
        monkeypatch.setattr(b.db, "save_order", fail)
    with pytest.raises(RuntimeError if block == "write_failure" else ValueError):
        req = TradeCustomETFRequest(action="SELL", tif="ROD", sell_ratio_pct=100)
        b.eng.trade_custom_etf("wave", req, "w25-sell")
    assert b.db.get_idempotency_result("w25-original") == before
    assert b.db.pending_etf_resumes() == [("wave", "w25-original")] and len(b.calls) == 1


@pytest.mark.parametrize("terminal", ["cancelled", "rejected"])
@pytest.mark.parametrize("queued", [False, True])
@pytest.mark.parametrize("deferred", [False, True])
def test_rebalance_zero_fill_sell_never_wakes_buy(basket, terminal, queued, deferred, monkeypatch):
    b = basket
    inventory(b, 3000)
    req = TradeCustomETFRequest(action="REBALANCE", queue_for_open=queued, tif="ROD", slippage_limit_pct=0)
    if deferred:
        b.responses.append(("unknown", "timeout"))
    elif terminal == "cancelled":
        def cancelled(request, **kw):
            b.calls.append(request)
            update = BrokerOrderUpdate("leg-1", request.symbol, request.action, "cancelled", request.quantity,
                                       trade_date_ymd=DAY, cancel_quantity=request.quantity)
            return BrokerOrderResult("leg-1", "submitted", None, 0, 0, initial_update=update)
        monkeypatch.setattr(b.eng.broker, "place_order", cancelled)
    else:
        b.responses.append(("rejected", "permanent"))
    result = b.eng.trade_custom_etf("wave", req, "w25-rebalance")
    assert result["etf"]["id"] == "wave"
    assert any(l["action"] == "BUY" for l in result["legs"])
    if queued:
        b.flush()
    if deferred:
        row = b.db.get_order_by_broker_id("leg-1")
        send(b, replace(submitted(row), trade_date_ymd=DAY, status=terminal,
                        cancel_quantity=row.quantity if terminal == "cancelled" else None))
        b.flush()
    b.flush()
    assert [r.action for r in b.calls] == ["SELL"]
    assert not b.db.pending_etf_resumes()
    if queued:
        buys = [c for c in b.db.list_compensation_orders() if c.action == "BUY"]
        assert buys and all(c.status == "cancelled_user" for c in buys)
    else:
        replayed = b.eng.trade_custom_etf("wave", req, "w25-rebalance")
        assert replayed["cancelled"] and not replayed["resumable"]
        assert replayed["aborted_reason"] == "rebalance_sell_failed"
        assert len(b.calls) == 1


@pytest.mark.parametrize("side", ["BUY", "SELL"])
@pytest.mark.parametrize("outcome", ["submitted", "filled", "rejected", "bad_price", "initial_fill", "notify_failure"])
def test_single_manual_bot_uses_final_status_and_notifies_once(rig, http, monkeypatch, side, outcome):
    import backend.main as main

    shares = 2 if side == "SELL" else 0
    seed(rig, "bot", shares, 100 * shares)
    rig.md.set_override("SMH", 100)
    monkeypatch.setattr(rig.eng, "get_market_session", lambda: _frozen_session("rth", DAY))
    pushed = []

    def collect(events, **kw):
        pushed.extend(e["event"] for e in events)
    monkeypatch.setattr(main, "enqueue_telegram_events", collect)
    def fail(events):
        raise RuntimeError("notification queue unavailable")

    monkeypatch.setattr(rig.eng, "on_notify_events", fail if outcome == "notify_failure" else collect)

    def place(request, **kw):
        if outcome in ("bad_price", "initial_fill"):
            raw = SimpleNamespace(broker_order_id="placed", quantity=1, symbol="SMH", action=side,
                                  limit_price=request.limit_price)
            adverse = 101 if side == "BUY" else 99
            update = observe(raw, deal(1, qty=1, price=adverse if outcome == "bad_price" else 100))
            return BrokerOrderResult("placed", "submitted", None, 0, 0, initial_update=update)
        status = "filled" if outcome == "notify_failure" else outcome
        return BrokerOrderResult("placed", status, 100 if status == "filled" else None, 0, 0)

    monkeypatch.setattr(rig.eng.broker, "place_order", place)
    body = dict(action=side, quantity=1, idempotency_key="w25-single")
    response = http.post("/api/bots/bot/manual-order", json=body)
    row = rig.db.get_order_by_broker_id("placed")
    if outcome == "bad_price":
        assert response.status_code == 400 and response.headers["X-Order-Outcome"] == "unknown"
        assert row.status == response.json()["order"]["status"] == "needs_review"
        assert response.json()["unknown"] and not rig.db.list_order_fills(row.id)
        assert rig.db.get_bot("bot").total_shares == shares
        expected = "order_unknown"
    elif outcome == "rejected":
        assert response.status_code == 400 and "X-Order-Outcome" not in response.headers
        expected = "order_rejected"
    else:
        expected = "order_submitted" if outcome == "submitted" else "order_filled"
        assert response.status_code == 200 and response.json()["event"] == expected
    http.post("/api/bots/bot/manual-order", json=body)
    assert pushed == [expected] and len(rig.db.list_orders()) == 1
