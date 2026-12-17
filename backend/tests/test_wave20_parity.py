"""Round 18 regressions at the SDK, persisted ledger, periodic sync and HTTP boundaries."""
from dataclasses import replace
from datetime import datetime, timedelta, timezone
from types import SimpleNamespace

import pytest
from fastapi import HTTPException

from backend.brokers.base import BrokerOrderResult
from backend.brokers.shioaji_common import map_shioaji_status, parse_execution, stage_trade
from backend.brokers.shioaji_tw import ShioajiTWBroker
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.engine import etf_execution, order_evidence, spot_receipt, tw_settlement
from backend.engine.calculator import statutory_fee
from backend.models import ManualPosition, SpotOrderRequest, TradeCustomETFRequest
from backend.tests.test_custom_etf import _frozen_session
from backend.tests.test_wave18_parity import order, rig, total_cash
from backend.tests.test_wave19_parity import (
    basket, current, enqueue, held, http, send, snapshot, spot, submitted, tw,
)

DAY = "2026-12-01"
SPLIT_CONFLICT = "可賣股數或預約交易日已變更，尚未建立委託。請重新整理並確認最新的本日賣出與次一交易日預約股數。"


def install_poll(rig, monkeypatch, poll):
    monkeypatch.setattr(rig.eng, "get_market_session", lambda: _frozen_session("rth", DAY))
    monkeypatch.setattr(rig.eng, "_run_session_closeout", lambda: [])
    monkeypatch.setattr(rig.eng.broker, "sync_open_orders", poll)


@pytest.mark.parametrize("adapter", [ShioajiUSBroker, ShioajiTWBroker])
def test_p1_02_today_filled_two_polls_correct_once_and_ignore_other_day(rig, monkeypatch, adapter):
    row = order(rig, qty=4, limit=110)
    original = snapshot(adapter, row, [(4, 100)], "Filled")
    send(rig, original)
    before = total_cash(rig)
    prior = current(rig, row)
    prior.fee_manually_verified = True
    rig.db.save_order(prior)
    for label, fields in (("old", dict(submitted_et_date="2026-11-30")),
                          ("manual", dict(manually_filled=True))):
        rig.db.save_order(prior.model_copy(update=dict(id=label, broker_order_id=label, **fields)))
    assert [o.id for o in rig.db.list_orders_needing_sync(DAY)] == [row.id]
    cache = {row.broker_order_id: original}

    def poll(ids, force):
        assert force and ids == [row.broker_order_id]
        fresh = {}
        stage_trade(cache, fresh, snapshot(adapter, row, [(4, 99)], "Filled"))
        cache.update(fresh)
        return fresh

    install_poll(rig, monkeypatch, poll)
    rig.eng._handle_broker_order_callback(replace(original, trade_date_ymd="2026-12-02"))
    assert current(rig, row).status == "filled"
    rig.eng._handle_broker_order_callback(replace(
        original, broker_order_id="old", trade_date_ymd="2026-11-30", deal_conflict=True))
    assert rig.db.get_order_by_id("old").status == "filled"
    rig.eng.sync_broker_orders(periodic=True)
    assert total_cash(rig) == before and current(rig, row).status == "needs_review"
    events = rig.eng.sync_broker_orders(periodic=True)
    assert [e["event"] for e in events].count("order_price_corrected") == 1
    rig.eng.sync_broker_orders(periodic=True)
    assert current(rig, row).status == "filled"
    assert current(rig, row).fill_price == 99 and total_cash(rig) == before + 4
    assert len(rig.db.list_order_fills(row.id)) == 1


def sdk(row, deals, qty=4, state="PartFilled", **kwargs):
    status = SimpleNamespace(status=state, deal_quantity=qty, deals=deals, trade_date=DAY, **kwargs)
    return parse_execution(status, order_id=row.broker_order_id, symbol=row.symbol,
                           action=row.action, quantity=row.quantity, limit=row.limit_price, us=True)


@pytest.mark.parametrize("adapter", [ShioajiTWBroker, ShioajiUSBroker])
@pytest.mark.parametrize("state", ["PendingSubmit", "Unknown", "Submitted"])
def test_p1_03_placement_cannot_lose_unpriced_deal_or_fill_floor(tw, monkeypatch, adapter, state):
    raw = SimpleNamespace(symbol="2330", action="BUY", quantity=10, limit_price=100, broker_order_id="placed")
    update = snapshot(adapter, raw, [(4, None)], state, avg_price=90)
    status = "unknown" if update.unproven_working or update.status == "unknown" else "submitted"
    result = BrokerOrderResult("placed", status, None, 0, 0, initial_update=update)
    monkeypatch.setattr(tw.eng.broker, "place_order", lambda req: result)
    receipt = tw.eng.place_spot_order(SpotOrderRequest(**spot(action="BUY", quantity=10)))
    row = tw.db.get_order_by_id(receipt["order"]["id"])
    assert row.pricing_requires_deals and order_evidence.quantity_floor(tw.db, row) == 4
    send(tw, replace(submitted(row), status="cancelled", trade_date_ymd=DAY))
    assert current(tw, row).status == "needs_review"
    send(tw, sdk(row, [], avg_price=90))
    pending = current(tw, row)
    assert pending.pricing_requires_deals and pending.tentative_fill_price
    assert pending.notional_usd == 400
    send(tw, snapshot(adapter, row, [(4, 90)]))
    assert current(tw, row).notional_usd == 360
    assert not current(tw, row).pricing_requires_deals


def test_p1_04_seqno_zero_and_backfill_do_not_duplicate(rig):
    row = order(rig, qty=10)
    u = sdk(row, [dict(seqno=" 0 ", quantity=4), dict(seq=0, quantity=4, price=9),
                  dict(seqno=0, quantity=4, price=9)])
    assert u.filled_qty == u.priced_filled_qty == 4 and u.exact_cum_gross == 36
    send(rig, u)
    assert current(rig, row).filled_quantity == 4
    assert len(rig.db.list_order_fills(row.id)) == 1


@pytest.mark.parametrize("deals", [
    [dict(quantity=4, price=9)] * 2,
    [dict(seq="1", quantity=4, price=9), dict(seqno="1", quantity=3, price=9)],
    [dict(seq="a", seqno="b", quantity=4, price=9)],
    [dict(seq="1", quantity=4, price=9), dict(seq="2", quantity=4, price=9)],
])
def test_p1_04_contradiction_quarantined_until_clean_requery(rig, deals):
    row = order(rig, qty=10)
    before = total_cash(rig)
    bad = sdk(row, deals)
    assert bad.deal_data_anomaly and bad.status == "unknown"
    send(rig, bad)
    assert current(rig, row).status == "needs_review"
    assert order_evidence.quantity_floor(rig.db, row) == 4
    assert not rig.db.list_order_fills(row.id) and total_cash(rig) == before
    send(rig, sdk(row, [dict(seqno="1", quantity=4, price=9)]))
    assert current(rig, row).filled_quantity == 4 and total_cash(rig) == before - 36


@pytest.mark.parametrize("token,expected", [
    ("Status.PendingCancel", "submitted"), ("OrderStatus.cancel_requested", "submitted"),
    ("Cancelling", "submitted"), ("PreSubmitted", "submitted"), ("PendingSubmit", "unknown"),
    ("CancelFailed", "unknown"), ("Cancelled", "cancelled"), ("Expired", "cancelled"),
])
def test_p1_05_only_exact_terminal_tokens_release_stock(rig, token, expected):
    row = order(rig)
    assert map_shioaji_status(token, 0, 2) == expected
    send(rig, sdk(row, [], 0, state=token, cancel_quantity=2 if expected == "cancelled" else None))
    assert bool(rig.db.list_reserved_orders()) == (expected != "cancelled")


@pytest.mark.parametrize("case", ["active", "other_day", "missing_day", "wrong_qty", "anomaly", "no_intent", "floor"])
def test_p1_06_only_verified_active_review_orders_retry_cancel(rig, monkeypatch, case):
    row = order(rig, status="needs_review")
    row.user_cancel_requested = case != "no_intent"
    row.review_kind = "cancel_unverified"
    rig.db.save_order(row)
    rig.db.set_kv("unverified_cancel:" + row.id, "1")
    if case == "floor":
        rig.db.set_kv("cancel_observed_qty:" + row.id, "1")
    u = replace(submitted(row), trade_date_ymd={"other_day": "2026-12-02", "missing_day": ""}.get(case, DAY),
                order_qty=10 if case == "wrong_qty" else row.quantity, sdk_report=True,
                deal_data_anomaly=case == "anomaly")
    install_poll(rig, monkeypatch, lambda ids, **kw: {row.broker_order_id: u})
    calls = []
    monkeypatch.setattr(rig.eng, "_is_paper_broker", lambda: False)
    monkeypatch.setattr(rig.eng, "_now_utc", lambda: datetime(2026, 12, 1, 16, tzinfo=timezone.utc))
    monkeypatch.setattr(rig.eng.broker, "cancel_order", lambda oid: (calls.append(oid) or True, "ok"))
    for _ in range(2):
        rig.eng.sync_broker_orders(periodic=True)
    assert calls == ([row.broker_order_id] if case == "active" else [])
    assert current(rig, row).status == ("submitted" if case == "no_intent" else "needs_review")
    if case == "no_intent":
        assert not rig.db.get_kv("unverified_cancel:" + row.id)
    if case == "active":
        assert current(rig, row).cancel_attempts == 1 and current(rig, row).next_cancel_retry_at


def set_fees(tw, **changes):
    tw.db.save_settings(tw.db.get_settings().model_copy(update=dict(
        buy_cash_buffer_pct=0, tw_fee_discount=0.2, **changes)))


def test_p1_07_p2_03_buy_configured_fees_and_statutory_cash_are_distinct(tw, http):
    set_fees(tw)
    pools = tw.db.get_pools()
    pools.broker_cash_usd = 100141
    tw.db.save_pools(pools, confirm_balance=True)
    body = spot(action="BUY", quantity=1000, idempotency_key="r20-reserve")
    preview = http.post("/api/spot/preview", json=body).json()
    assert preview["fees"]["net_settlement_usd"] == 100028
    assert preview["effective_required_usd"] == 100142
    assert preview["remaining_cash_after_usd"] == -1
    assert preview["max_buyable_shares"] == 999 and not preview["sufficient_funds"]
    assert "buy_cash_reserve_net" not in preview
    assert http.post("/api/spot/order", json=body).status_code == 400
    assert not tw.db.list_orders()
    assert statutory_fee(1000, 100) == 20 and statutory_fee(12, 100) == 1


def test_p1_07_mixed_lot_and_partial_fill_reserve(tw, http):
    set_fees(tw)
    fees = tw.eng._calc_fees("BUY", 1001, 100, symbol="2330")
    assert fees.buy_cash_reserve_net == 100100 + 142 + 1
    body = spot(action="BUY", quantity=1001, queue_for_open=True, idempotency_key="r20-queue")
    comp = http.post("/api/spot/order", json=body).json()["compensation"]
    assert comp["budget_cap_usd"] == fees.buy_cash_reserve_net
    row = order(tw, qty=1000, limit=100)
    row.status = "partially_filled"
    row.filled_quantity = 900
    row.notional_usd = 81000
    row.booked_fee_usd = 22
    tw.db.save_order(row)
    assert tw_settlement.remaining_buy_reserve(tw.eng, row, 100) == 10000 + 129 - 22
    assert spot_receipt.estimated_remaining(tw.eng, row) == 10107
    assert tw.eng._get_buy_reservations()[0] == 10107 + comp["budget_cap_usd"]
    row.booked_fee_usd = 500
    assert spot_receipt.estimated_remaining(tw.eng, row) == 10000


def test_p2_04_small_sale_signed_preview_and_actual_lot(tw, http):
    set_fees(tw, tw_odd_lot_min_fee_twd=4)
    tw.db.save_manual_position(ManualPosition(symbol="2330", shares=1, avg_cost=2, total_cost_basis=2, pure_cost=2))
    tw.md.set_override("2330", 2)
    body = spot(quantity=1, limit_price=2)
    preview = http.post("/api/spot/preview", json=body).json()
    assert preview["fees"]["net_settlement_usd"] == preview["fees"]["cash_delta_usd"] == -2
    assert preview["estimated_realized_pnl_usd"] == -4
    assert preview["remaining_cash_after_usd"] == preview["broker_cash_usd"] - 2
    actual = tw.eng._calc_fees("SELL", 1, 2, symbol="2330", actual_order_lot="IntradayOdd")
    assert actual.net_settlement_usd == actual.cash_delta_usd == -2


def confirmed(**changes):
    fields = dict(expected_immediate_quantity=1000, expected_t1_deferred_quantity=200,
                  expected_target_et_date="2026-12-02", idempotency_key="r20-split")
    return spot(**{**fields, **changes})


@pytest.mark.parametrize("changes", [
    dict(expected_immediate_quantity=999), dict(expected_t1_deferred_quantity=0),
    dict(expected_target_et_date=DAY), dict(expected_immediate_quantity=None),
    dict(expected_target_et_date=None), dict(quantity=1300),
])
def test_p1_08_partial_or_stale_split_returns_409_without_children(tw, http, monkeypatch, changes):
    held(tw, monkeypatch, 1200, 200)
    response = http.post("/api/spot/order", json=confirmed(**changes))
    if None in changes.values():
        assert response.status_code == 422
    else:
        assert response.status_code == 409
        assert response.json() == {"detail": SPLIT_CONFLICT, "code": "split_plan_changed"}
    assert not tw.db.list_orders() and not tw.db.list_compensation_orders()


@pytest.mark.parametrize("field", ["expected_immediate_quantity", "expected_t1_deferred_quantity"])
def test_p1_08_negative_confirmed_quantity_is_422(tw, http, field):
    response = http.post("/api/spot/order", json=confirmed(**{field: -1}))
    assert response.status_code == 422
    assert response.json()["detail"][0]["loc"] == ["body", field]


@pytest.mark.parametrize("kind,clock", [("LMT", "08:30"), ("MKT", "09:00")])
@pytest.mark.parametrize("locked", [0, 200, 1200])
def test_p2_12_schedule_in_preview_comp_and_replay(tw, http, monkeypatch, kind, clock, locked):
    held(tw, monkeypatch, 1200, locked)
    body = spot(order_type=kind, queue_for_open=not locked, idempotency_key="r20-open")
    preview = http.post("/api/spot/preview", json=body).json()
    target = "2026-12-02" if locked else DAY
    assert preview["target_et_date"] == target
    assert preview["scheduled_open_tw"] == f"{target} {clock}"
    body.update(expected_immediate_quantity=preview["immediate_quantity"],
                expected_t1_deferred_quantity=locked, expected_target_et_date=target)
    for _ in range(2):
        response = http.post("/api/spot/order", json=body)
        assert response.status_code == 200, response.text
        receipt = response.json()
        assert receipt["compensation"]["scheduled_open_tw"] == f"{target} {clock}"
        if locked:
            assert "execution_summary" in receipt
    assert len(tw.db.list_compensation_orders()) == 1


def check_deferred(data):
    assert data["requested_quantity"] == 1200 and data["immediate_quantity"] == 1000
    assert data["t1_deferred_quantity"] == data["compensation"]["quantity"] == 200
    assert data["wait_code"] == "t1_locked"
    return data["execution_summary"]


@pytest.mark.parametrize("result", ["unknown", "rejected", "error"])
def test_p2_05_06_first_leg_failure_keeps_saved_split(tw, http, monkeypatch, result):
    held(tw, monkeypatch, 1200, 200)
    calls = []

    def place(req):
        calls.append(req)
        if result == "error":
            raise RuntimeError("interrupted")
        return BrokerOrderResult("first", result, None, 0, 0, message="待確認")

    monkeypatch.setattr(tw.eng.broker, "place_order", place)
    first = http.post("/api/spot/order", json=confirmed())
    replay = http.post("/api/spot/order", json=confirmed())
    assert replay.status_code == 400
    for res in (first, replay):
        data = res.json()
        summary = check_deferred(data)
        if result == "rejected":
            assert summary["rejected_shares"] == 1000
            assert "unknown_shares" not in summary
        else:
            assert res.status_code == 400 and res.headers["X-Order-Outcome"] == "unknown"
            assert summary["unknown_shares"] == 1000 and summary["unsent_shares"] == 0
        assert not data.get("definitely_unsent")
    if result == "rejected":
        assert replay.json()["detail"].startswith("先前同識別碼委託已遭券商拒單：")
    assert len(calls) == len(tw.db.list_compensation_orders()) == len(tw.db.list_orders()) == 1


def test_p2_06_rejected_first_common_leg_does_not_drop_odd_remainder(tw, http, monkeypatch):
    monkeypatch.setattr(tw.eng.broker, "place_order", lambda req: BrokerOrderResult("rj", "rejected", None, 0, 0))
    body = spot(action="BUY", idempotency_key="r20-refused")
    http.post("/api/spot/order", json=body)
    replay = http.post("/api/spot/order", json=body)
    assert replay.status_code == 400
    summary = replay.json()["execution_summary"]
    assert summary["rejected_shares"] == 1000 and summary["unsent_shares"] == 200
    assert len(tw.db.list_orders()) == 1


@pytest.mark.parametrize("code", [409, 504])
def test_p2_05_inflight_snapshot_counts_unattempted_as_unknown(tw, http, monkeypatch, code):
    import backend.main as main

    held(tw, monkeypatch, 1200, 200)
    monkeypatch.setattr(tw.eng.broker, "place_order", lambda req: BrokerOrderResult("live", "submitted", None, 0, 0))
    http.post("/api/spot/order", json=confirmed())

    async def inflight(*args, **kwargs):
        raise HTTPException(status_code=code, detail="等待券商", headers={"Retry-After": "3"})

    monkeypatch.setattr(main, "_run_account_http_mutation", inflight)
    res = http.post("/api/spot/order", json=confirmed())
    assert res.status_code == code and res.headers["X-Order-Outcome"] == "unknown"
    assert res.headers["Retry-After"] == "3" and res.json()["unknown"]
    summary = check_deferred(res.json())
    assert summary["estimate_unavailable"] and summary["estimated_remaining_settlement_usd"] == 0
    assert "idempotent_replay" not in res.json()
    # Snapshot while only the first leg of a mixed lot exists.
    live = tw.db.list_orders()[0]
    live.idempotency_key = "in-flight|twleg|0"
    live.status = "pending_submit"
    tw.db.save_order(live)
    snap = spot_receipt.saved_receipt(tw.db, "in-flight", 1200)
    assert snap["execution_summary"]["unknown_shares"] == 1200
    assert snap["execution_summary"]["unsent_shares"] == 0


def test_p2_05_single_order_interrupted_after_save(tw, http, monkeypatch):
    calls = []

    def interrupted(req):
        calls.append(req)
        raise RuntimeError("interrupted")

    monkeypatch.setattr(tw.eng.broker, "place_order", interrupted)
    body = spot(action="BUY", quantity=4, idempotency_key="r20-interrupt")
    response = http.post("/api/spot/order", json=body)
    assert response.status_code == 400 and response.headers["X-Order-Outcome"] == "unknown"
    info = response.json()
    assert info["execution_summary"]["unknown_shares"] == info["requested_quantity"] == 4
    assert not info.get("definitely_unsent")
    replay = http.post("/api/spot/order", json=body)
    assert replay.status_code == 400 and replay.headers["X-Order-Outcome"] == "unknown"
    assert replay.json()["execution_summary"] == info["execution_summary"]
    assert len(calls) == len(tw.db.list_orders()) == 1


def test_p2_05_estimate_failure_does_not_hide_working_leg(tw, monkeypatch):
    row = order(tw)
    monkeypatch.setattr(spot_receipt, "estimated_remaining", lambda *args: 1 / 0)
    result = spot_receipt.summarize(tw.eng, [row], row.quantity, force_summary=True)
    summary = result["execution_summary"]
    assert summary["estimate_unavailable"] and summary["remaining_quantity"] == row.quantity
    assert not result["unknown"] and "unknown_shares" not in summary


@pytest.mark.parametrize("action,locked", [("BUY", 0), ("SELL", 0), ("SELL", 200)])
def test_p2_07_disconnected_before_dispatch_is_definitely_unsent(tw, http, monkeypatch, action, locked):
    held(tw, monkeypatch, 1200, locked)
    monkeypatch.setattr(tw.eng, "_is_paper_broker", lambda: False)
    monkeypatch.setattr(tw.eng, "_is_quote_tradable", lambda *a, **k: True)
    monkeypatch.setattr(tw.eng.broker, "is_healthy", lambda: False)
    for _ in range(2):
        res = http.post("/api/spot/order", json=confirmed() if locked else spot(action=action, quantity=1000, idempotency_key="r20-offline"))
        assert res.status_code == 503, res.text
        data = res.json()
        assert data["definitely_unsent"] and not data["submitted"] and not data["unknown"]
        assert data["execution_summary"]["blocked_shares"] == 1000
        if locked:
            check_deferred(data)
            assert data["detail"].endswith("本日委託未送出，次一交易日預約已保存，請勿重複預約。")
    assert not tw.db.list_orders() and len(tw.db.list_compensation_orders()) == int(bool(locked))


def test_p2_07_session_changes_before_deferred_commit(tw, http, monkeypatch):
    held(tw, monkeypatch, 1200, 200)
    monkeypatch.setattr(tw.eng, "_ensure_disposition_sell_reserve", lambda *a: (
        monkeypatch.setattr(tw.eng, "get_market_session", lambda: _frozen_session("after_hours", DAY)) or True, ""))
    response = http.post("/api/spot/order", json=confirmed())
    assert response.status_code == 409
    assert response.json()["detail"] == "市場時段已變更，尚未建立委託。請重新整理並確認最新的拆單計畫。"
    assert not tw.db.list_orders() and not tw.db.list_compensation_orders()


def test_p2_02_budget_includes_old_finished_basket_siblings(basket):
    b = basket
    early = enqueue(b, 1000)
    early.status = "executed"
    b.db.save_compensation_order(early)
    row = order(b, qty=1000, limit=100)
    row.comp_id, row.etf_basket_id, row.bot_id = early.id, "r19", "wave"
    row.symbol, row.leg_type = "2317", "custom_etf"
    b.db.save_order(row)
    for i in range(105):
        b.db.save_compensation_order(early.model_copy(update={
            "id": f"filler-{i}", "created_at": "2026-12-02T10:00:00+00:00", "etf_basket_id": "elsewhere",
        }))
    sibling = enqueue(b, 500, idx=2)
    assert early.id not in {c.id for c in b.db.list_compensation_orders()}
    assert {c.id for c in b.db.list_compensation_orders_by_basket("r19")} == {early.id, sibling.id}
    assert etf_execution.available_budget(b.eng, sibling, 0) == 125000 - 100142


@pytest.mark.parametrize("reason,retries,eligible", [
    ("rate limit", 0, True), ("rate limit", 2, True), ("rate limit", 3, False),
    ("insufficient cash", 0, False),
])
def test_p2_09_executed_zero_fill_rejection_creates_one_bounded_retry(basket, reason, retries, eligible):
    b = basket
    parent = enqueue(b, 100, retries)
    parent.max_buy_limit_price = 101
    parent.intent_id = "original"
    b.db.save_compensation_order(parent)
    b.flush()
    assert b.db.get_compensation_order(parent.id).status == "executed"
    row = b.db.find_orders_by_comp_id(parent.id)[0]
    refusal = replace(submitted(row), status="rejected", message=reason, trade_date_ymd=DAY)
    for _ in range(2):
        send(b, refusal)
    pending = b.db.list_compensation_orders(status="queued")
    assert len(pending) == int(eligible)
    if eligible:
        child = pending[0]
        assert child.id == parent.id + "-retry" and child.intent_id == "original"
        assert child.rolled_order_ids == [row.id] and child.quantity == 100
        assert child.max_buy_limit_price == 101 and child.retry_count == retries + 1
        assert child.wait_code == "reject_wait" and child.budget_cap_usd == parent.budget_cap_usd
        b.flush()
        assert len(b.calls) == 1
        b.clock += timedelta(seconds=61)
        b.flush()
        assert len(b.calls) == 2
    assert b.db.get_compensation_order(parent.id).status == "executed"


@pytest.mark.parametrize("terminal", [False, True])
def test_p2_10_rejected_with_partial_is_not_all_rejected(basket, terminal):
    b = basket
    req = TradeCustomETFRequest(action="BUY", budget_usd=100000, tif="ROD")
    b.responses = [("submitted", ""), ("rejected", "refused")]
    b.eng.trade_custom_etf("wave", req, "r20-partial")
    row = b.db.get_order_by_broker_id("leg-1")
    send(b, snapshot(ShioajiTWBroker, row, [(10, 99)], "Cancelled" if terminal else "PartFilled",
                     cancel_quantity=row.quantity - 10 if terminal else None))
    receipt = b.eng.trade_custom_etf("wave", req, "r20-partial")
    assert receipt["rejected_count"] == 1 and receipt["filled_shares"] == 10
    assert receipt["working_shares"] == (0 if terminal else row.quantity - 10)
    assert len(b.calls) == 2


@pytest.mark.parametrize("trigger", ["replay", "sync", "queue"])
def test_p2_11_resume_only_unsent_legs_once_after_dated_proof(basket, trigger, monkeypatch):
    b = basket
    req = TradeCustomETFRequest(action="BUY", budget_usd=100000, tif="ROD")
    key = "r20-resume"
    b.responses = [("unknown", "timeout")]
    first = b.eng.trade_custom_etf("wave", req, key)
    assert first["unknown_count"] == first["skipped_count"] == 1
    assert b.db.pending_etf_resumes() == [("wave", key)]
    plan = b.db.get_idempotency_result(key)
    assert plan["resume_from"] == 1
    row = b.db.get_order_by_broker_id("leg-1")
    send(b, replace(submitted(row), unproven_working=True))
    b.eng.trade_custom_etf("wave", req, key)
    assert len(b.calls) == 1
    proof = replace(submitted(row), trade_date_ymd=DAY)
    if trigger == "sync":
        install_poll(b, monkeypatch, lambda ids, **kwargs: {row.broker_order_id: proof})
        b.eng.sync_broker_orders(periodic=True)
    else:
        send(b, proof)
        if trigger == "queue":
            b.flush()
        else:
            b.eng.trade_custom_etf("wave", req, key)
    assert not b.db.pending_etf_resumes() and len(b.calls) == 2
    assert b.calls[-1].symbol == plan["planned_legs"][1]["symbol"]
    assert b.calls[-1].limit_price == plan["planned_legs"][1]["limit_price"]
    assert b.calls[-1].quantity == plan["planned_legs"][1]["quantity"]
    replay = b.eng.trade_custom_etf("wave", req, key)
    assert replay["idempotent_replay"] and not replay["skipped_count"] and not replay["unknown"]
    assert replay["working_count"] == 2 and len(b.calls) == 2


@pytest.mark.parametrize("guard", ["day", "cancel", "holdings", "settings", "kill"])
def test_p2_11_changed_plan_or_expired_session_never_resumes(basket, http, monkeypatch, guard):
    b = basket
    body = dict(action="BUY", budget_usd=100000, tif="ROD", idempotency_key="r20-pause")
    b.responses = [("unknown", "timeout")]
    url = "/api/custom-etfs/wave/trade"
    assert http.post(url, json=body).status_code == 400
    assert http.post(url, json=dict(body, budget_usd=120000)).status_code == 409
    assert http.post(url, json=dict(body, idempotency_key="new-basket")).status_code == 409
    row = b.db.get_order_by_broker_id("leg-1")
    send(b, replace(submitted(row), trade_date_ymd=DAY))
    if guard == "day":
        monkeypatch.setattr(b.eng, "get_market_session", lambda: _frozen_session("rth", "2026-12-02"))
    if guard == "cancel":
        b.db.save_order(current(b, row).model_copy(update={"user_cancel_requested": True}))
    if guard == "holdings":
        etf = b.db.get_custom_etf("wave")
        etf.constituents[0].shares += 1
        b.db.save_custom_etf(etf)
    if guard == "settings":
        b.db.save_settings(b.db.get_settings().model_copy(update={"buy_cash_buffer_pct": 4}))
    if guard == "kill":
        b.eng.set_emergency_kill_latch(True)
    http.post(url, json=body)
    assert len(b.calls) == 1 and not b.db.pending_etf_resumes()


def test_p2_11_restart_keeps_split_leg_progress_across_two_unknowns(basket, tmp_path, monkeypatch):
    b = basket
    key = "r20-restart"
    req = TradeCustomETFRequest(action="BUY", budget_usd=250000, tif="ROD")
    b.responses = [("submitted", ""), ("unknown", "timeout"), ("unknown", "timeout")]
    first = b.eng.trade_custom_etf("wave", req, key)
    assert first["planned_count"] == 4 and first["skipped_count"] == 2
    legs = b.db.get_idempotency_result(key)["planned_legs"]
    assert len(b.calls) == 2

    # No in-memory cursor, replies or order state survives the engine restart.
    db = type(b.db)(tmp_path / "test.db")
    restarted = type(b.eng)(db=db, market_data=b.md)
    monkeypatch.setattr(restarted, "get_market_session", b.eng.get_market_session)
    monkeypatch.setattr(restarted, "_get_tw_price_limits", b.eng._get_tw_price_limits)
    monkeypatch.setattr(restarted, "_tw_today", b.eng._tw_today)
    monkeypatch.setattr(restarted.broker, "place_order", b.eng.broker.place_order)
    for index in (2, 3):
        assert db.pending_etf_resumes() == [("wave", key)]
        row = db.get_order_by_broker_id(f"leg-{index}")
        assert row.status == "unknown" and db.get_idempotency_result(key)["waiting"] == row.id
        restarted._handle_broker_order_callback(replace(submitted(row), trade_date_ymd=DAY))
        restarted.trade_custom_etf("wave", req, key)
        assert len(b.calls) == index + 1
    assert not db.pending_etf_resumes()
    receipt = restarted.trade_custom_etf("wave", req, key)
    assert receipt["working_count"] == 4 and receipt["skipped_count"] == 0
    assert [(r.symbol, r.quantity, r.limit_price) for r in b.calls] == [
        (leg["symbol"], leg["quantity"], leg["limit_price"]) for leg in legs
    ]
