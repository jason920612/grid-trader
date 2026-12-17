"""Round 17 parity tests using deterministic SDK snapshots, SQLite and local HTTP."""
from dataclasses import replace
from datetime import datetime, timedelta, timezone
from decimal import Decimal
from types import SimpleNamespace

import pytest
from fastapi.testclient import TestClient

from backend.brokers.base import BrokerAccountBalance, BrokerOrderResult, BrokerOrderUpdate, BrokerSettlement
from backend.brokers.shioaji_common import map_shioaji_status, stage_trade
from backend.brokers.shioaji_tw import ShioajiTWBroker
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.engine import etf_execution, order_evidence, tw_settlement
from backend.models import (
    CustomETF, CustomETFConstituent, ManualPosition, QueuedCompensationOrder, TradeCustomETFRequest,
)
from backend.tests.test_custom_etf import _frozen_session
from backend.tests.test_wave18_parity import order, report, rig, seed, total_cash


def snapshot(adapter, row, deals, status="PartFilled", **kwargs):
    raw = SimpleNamespace(status=status, deal_quantity=sum(q for q, _ in deals),
                          order_datetime="2026-12-01T12:00:00Z", **kwargs)
    raw.deals = [SimpleNamespace(price=p, quantity=q, seq=str(i)) for i, (q, p) in enumerate(deals)]
    trade = SimpleNamespace(
        status=raw, contract=SimpleNamespace(code=row.symbol),
        order=SimpleNamespace(id=row.broker_order_id, action=row.action, quantity=row.quantity,
                              order_lot="IntradayOdd", price=row.limit_price),
    )
    broker = adapter.__new__(adapter)
    broker._order_lot_mult_by_id = {}
    return broker._parse_trade_to_update(trade)


def send(rig, update):
    return rig.eng._process_single_order_update(update, manual_fee_override=0)


def current(rig, row):
    return rig.db.get_order_by_id(row.id)


def submitted(row):
    return BrokerOrderUpdate(row.broker_order_id, row.symbol, row.action, "submitted", row.quantity)


@pytest.mark.parametrize("adapter", [ShioajiUSBroker, ShioajiTWBroker])
def test_m02_zero_part_is_never_proof_of_working(rig, adapter):
    row = order(rig, status="needs_review")
    assert map_shioaji_status("Status.PartFilled", 0, 2) == "unknown"
    empty = snapshot(adapter, row, [])
    assert empty.status == "unknown" and empty.unproven_working
    assert not order_evidence.working(empty)
    send(rig, empty)
    send(rig, replace(submitted(row), status="partially_filled"))
    assert current(rig, row).status == "needs_review"
    assert not rig.db.list_order_fills(row.id)
    send(rig, submitted(row))
    assert current(rig, row).status == "submitted"


@pytest.mark.parametrize("adapter", [ShioajiUSBroker, ShioajiTWBroker])
def test_m08_adapter_exact_notional_to_engine(rig, adapter):
    row = order(rig, qty=201)
    fills = [(198, 10), (1, "9.99")]
    first = snapshot(adapter, row, fills)
    last = snapshot(adapter, row, fills + [(2, 10)], "Filled")
    assert (first.exact_avg_fill_price, last.exact_avg_fill_price) == (
        Decimal("9.99994975"), Decimal("9.99995025"))
    assert last.exact_cum_value - first.exact_cum_value == Decimal("20.0000")
    assert last.deal_min_price == Decimal("9.99") and last.deal_max_price == 10
    assert first.avg_fill_price == 9.9999 and last.avg_fill_price == 10
    send(rig, first)
    send(rig, last)
    assert current(rig, row).status == "filled"
    assert current(rig, row).cum_filled_value_usd == 2009.99
    assert [f["notional_usd"] for f in rig.db.list_order_fills(row.id)] == [1989.99, 20.0]


@pytest.mark.parametrize("side", ["BUY", "SELL"])
def test_m01_offsetting_deals_cannot_hide_limit_breach(rig, side):
    row = order(rig, side)
    send(rig, snapshot(ShioajiUSBroker, row, [(1, "9.99999999"), (1, "10.00000001")], "Filled"))
    assert current(rig, row).status == "needs_review"
    assert not rig.db.list_order_fills(row.id)


def test_h01_unpriced_increment_preserves_confirmed_prefix(rig):
    row = order(rig, qty=2000, limit=110)
    before = total_cash(rig)
    send(rig, snapshot(ShioajiUSBroker, row, [(1000, 90)]))
    first = rig.db.list_order_fills(row.id)[0]
    stale = snapshot(ShioajiUSBroker, row, [(1000, 90), (1000, None)], "Filled", avg_price=90)
    assert stale.unpriced_deals_present and stale.exact_avg_fill_price is None
    send(rig, stale)
    pending = current(rig, row)
    assert pending.model_dump()["review_kind"] == "tentative_price"
    assert pending.model_dump()["pricing_requires_deals"] is True
    assert pending.notional_usd == 200000 and pending.fill_price == 100
    no_details = replace(stale, avg_fill_price=90, exact_avg_fill_price=Decimal("90"),
                         priced_filled_qty=0, deals_qty=0, unpriced_deals_present=False,
                         avg_price_is_fallback=False, price_is_tentative=False)
    send(rig, no_details)
    assert current(rig, row).tentative_fill_price and total_cash(rig) == before - 200000
    priced = snapshot(ShioajiUSBroker, row, [(1000, 90), (1000, 100)], "Filled")
    for _ in range(2):
        send(rig, priced)
    assert total_cash(rig) == before - 190000
    assert rig.db.get_manual_position("SMH").total_cost_basis == 190000
    assert not rig.db.get_kv("deals_gross_pending:" + row.id)
    fills = rig.db.list_order_fills(row.id)
    assert len(fills) == 2 and fills[0]["id"] == first["id"]
    assert [f["notional_usd"] for f in fills] == [90000, 100000]
    assert "pricing_requires_deals" not in current(rig, row).model_dump()


@pytest.mark.parametrize("bad", [
    dict(exact_avg_fill_price=None), dict(avg_price_is_fallback=True), dict(priced_filled_qty=Decimal("9.5")),
])
def test_h01_display_fallback_or_partial_price_is_not_final(rig, bad):
    row = order(rig, qty=10, limit=110)
    stale = replace(snapshot(ShioajiUSBroker, row, [(10, 98)], "Filled"), **bad)
    send(rig, stale)
    assert current(rig, row).notional_usd == 1100
    assert current(rig, row).tentative_fill_price
    send(rig, snapshot(ShioajiUSBroker, row, [(10, 99)], "Filled"))
    assert current(rig, row).notional_usd == 990
    assert not current(rig, row).tentative_fill_price


@pytest.mark.parametrize("n,cancel", [(10, False), (4, False), (4, True)])
def test_h02_m10_matching_fresh_reports_correct_once_and_preserve_cancel(rig, n, cancel):
    row = order(rig, qty=10, limit=110)
    status = "Filled" if n == 10 else "PartFilled"
    original = snapshot(ShioajiUSBroker, row, [(n, 100)], status)
    send(rig, original)
    if cancel:
        rig.db.save_order(current(rig, row).model_copy(update={"user_cancel_requested": True}))
    before = total_cash(rig)
    key = row.broker_order_id
    changed = snapshot(ShioajiUSBroker, row, [(n, 99)], status)
    bad = replace(changed)
    cache = {}
    stage_trade({key: original}, cache, bad)
    send(rig, bad)
    assert current(rig, row).model_dump()["review_kind"] == "price_conflict"
    assert not rig.db.get_kv("unverified_cancel:" + row.id)
    send(rig, changed)
    stage_trade(cache, {}, changed)
    assert changed.price_corroborated
    send(rig, replace(changed, exact_cum_gross=Decimal(98 * n)))
    assert current(rig, row).status == "needs_review" and total_cash(rig) == before
    for _ in range(3):
        send(rig, changed)
    fixed = current(rig, row)
    assert fixed.status == ("cancel_pending" if cancel else "filled" if n == 10 else "partially_filled")
    if cancel:
        assert fixed.next_cancel_retry_at
    assert not fixed.tentative_fill_price and "review_kind" not in fixed.model_dump()
    assert not rig.db.get_kv("price_conflict:" + row.id)
    assert fixed.fill_price == 99 and total_cash(rig) == before + n
    assert len(rig.db.list_order_fills(row.id)) == 1


def test_m05_m13_polling_recovers_only_clean_verified_orders(rig, monkeypatch):
    row = order(rig, qty=10, status="needs_review")
    assert {"pricing_requires_deals", "review_kind", "reject_category"}.isdisjoint(row.model_dump())
    clean = submitted(row)
    for invalid in (replace(clean, symbol="WRONG"), replace(clean, unproven_working=True)):
        send(rig, invalid)
        assert current(rig, row).status == "needs_review"
    monkeypatch.setattr(rig.eng.broker, "sync_open_orders", lambda ids: {row.broker_order_id: clean})
    rig.eng.sync_broker_orders()
    assert current(rig, row).status == "submitted"
    part = snapshot(ShioajiUSBroker, row, [(3, 9)])
    send(rig, replace(part, deal_data_anomaly=True, unverified_cancel=True))
    assert current(rig, row).model_dump()["review_kind"] == "deal_anomaly"
    assert not rig.db.get_kv("unverified_cancel:" + row.id)
    send(rig, clean)
    assert current(rig, row).status == "needs_review"
    send(rig, part)
    assert current(rig, row).status == "partially_filled"
    send(rig, replace(part, unverified_cancel=True))
    assert current(rig, row).model_dump()["review_kind"] == "cancel_unverified"
    send(rig, part)
    assert current(rig, row).status == "partially_filled"
    assert not rig.db.get_kv("unverified_cancel:" + row.id)


def test_m15_missing_cross_day_details_stay_pending_until_priced(rig, monkeypatch):
    row = order(rig)
    row.effective_et_date = "2026-11-30"
    rig.db.save_order(row)
    report(rig, row, 2, 10, tentative=True)
    monkeypatch.setattr(rig.eng, "_is_paper_broker", lambda: False)
    monkeypatch.setattr(rig.eng.broker, "sync_open_orders", lambda ids: {})
    monkeypatch.setattr(rig.eng, "get_market_session", lambda: _frozen_session("rth", "2026-12-02"))
    events = rig.eng.sync_broker_orders() + rig.eng.sync_broker_orders()
    assert sum(e["event"] == "order_needs_review" for e in events) == 1
    assert current(rig, row).tentative_fill_price
    assert rig.db.get_kv("deals_gross_pending:" + row.id)
    clean = snapshot(ShioajiUSBroker, row, [(2, 9)], "Filled")
    send(rig, replace(clean, trade_date_ymd=row.effective_et_date))
    assert current(rig, row).fill_price == 9
    assert not current(rig, row).tentative_fill_price


@pytest.fixture
def tw(rig, monkeypatch):
    eng = rig.eng
    monkeypatch.setattr(type(eng), "market", property(lambda self: "TW"))
    monkeypatch.setattr(type(eng), "currency", property(lambda self: "TWD"))
    monkeypatch.setattr(eng, "_tw_today", lambda: "2026-12-01")
    monkeypatch.setattr(eng, "get_market_session", lambda: _frozen_session("rth", "2026-12-01"))
    monkeypatch.setattr(eng, "_get_tw_price_limits", lambda symbol: (None, None))
    pools = rig.db.get_pools()
    pools.broker_cash_usd = 500000
    rig.db.save_pools(pools, confirm_balance=True)
    for symbol in ("2317", "2330"):
        rig.md.set_override(symbol, 100)
    return rig


@pytest.fixture
def http(rig, monkeypatch):
    import backend.main as main

    monkeypatch.setattr(main, "_resolve_account", lambda request: (rig.db, rig.eng, rig.md))
    monkeypatch.setattr(main, "enqueue_telegram_events", lambda *a, **k: None)
    return TestClient(main.app, headers={"X-Account-Id": "paper"})


@pytest.mark.parametrize("kind", ["canceled", "rejected", "blocked", "unsent"])
def test_m06_http_replay_breaks_down_every_share(rig, http, kind):
    key = "r19-" + kind
    first = order(rig, qty=1000)
    first.idempotency_key = key + "|twleg|0"
    rig.db.save_order(first)
    report(rig, first, 1000, 10, fee=4)
    if kind in ("canceled", "rejected"):
        other = order(rig, qty=200, name="second")
        other.idempotency_key = key + "|twleg|1"
        rig.db.save_order(other)
        report(rig, other, 50, 10, fee=1)
        status = "cancelled" if kind == "canceled" else "rejected"
        if kind == "rejected":
            # Replay a legacy ledger entry. New broker reports cannot reject executed shares.
            rig.db.save_order(current(rig, other).model_copy(update={"status": status}))
        else:
            send(rig, replace(submitted(other), status=status, filled_qty=50, avg_fill_price=10, cancel_quantity=150))
    elif kind == "blocked":
        blocked = dict(quantity=200, block_code="insufficient_cash", reason="資金不足")
        rig.db.save_idempotency_result(key, {"kind": "spot", "result": {"blocked": [blocked]}})
    res = http.post("/api/spot/order", json=dict(
        symbol="SMH", action="BUY", quantity=1200, limit_price=10, order_type="LMT", idempotency_key=key))
    assert res.status_code == 200, res.text
    summary = res.json()["execution_summary"]
    actual = 1050 if kind in ("canceled", "rejected") else 1000
    assert summary["remaining_quantity"] == summary["estimated_remaining_settlement_usd"] == 0
    assert summary["executed_quantity"] == actual
    assert summary["booked_notional_usd"] == 10 * actual
    assert summary["booked_fee_usd"] == (5 if actual == 1050 else 4)
    for name in ("canceled", "rejected", "blocked", "unsent"):
        assert summary[name + "_shares"] == (1200 - actual if name == kind else 0)


def spot(**kwargs):
    return dict(dict(symbol="2330", action="SELL", quantity=1200, limit_price=100, order_type="LMT",
                     tif="ROD"), **kwargs)


def test_m06_first_blocked_split_keeps_detail_and_unsent(tw, http):
    body = spot(quantity=6200, action="BUY", idempotency_key="r19-funds")
    res = http.post("/api/spot/order", json=body)
    assert res.status_code == 400, res.text
    info = res.json()
    assert info["detail"] == info["blocked"][0]["reason"]
    assert info["execution_summary"]["blocked_shares"] == 6000
    assert info["execution_summary"]["unsent_shares"] == 200
    assert not tw.db.list_orders()


def held(tw, monkeypatch, qty, locked):
    tw.db.save_manual_position(ManualPosition(symbol="2330", shares=qty, pure_cost=qty * 100,
                                             avg_cost=100, total_cost_basis=qty * 100))
    monkeypatch.setattr(tw.eng, "_t0_locked", lambda **kw: locked)


@pytest.mark.parametrize("locked", [200, 1200])
def test_m12_spot_preview_order_and_replay_use_same_split(tw, http, monkeypatch, locked):
    held(tw, monkeypatch, 1200, locked)
    body = spot()
    res = http.post("/api/spot/preview", json=body)
    assert res.status_code == 200, res.text
    plan = res.json()
    assert plan["sufficient_shares"] and not plan["sufficient_shares_now"]
    assert plan["immediate_quantity"] == 1200 - locked
    assert plan["t1_deferred_quantity"] == locked and plan["scheduled_open_tw"] == "2026-12-02 08:30"
    if locked == 200:
        fees = plan["fees"]
        assert fees["tw_lot_strategy"] is None
        assert fees["tw_lot_summary_zh"] == "本日 1,000 股，次一交易日 200 股"
        assert [leg["quantity"] for leg in fees["tw_legs"]] == [1000, 200]
        assert fees["total_fees_usd"] == sum(
            tw.eng._calc_fees("SELL", n, 100, symbol="2330", tif="ROD").total_fees_usd for n in (1000, 200))
    body["idempotency_key"] = "r19-locked"
    for _ in range(2):
        response = http.post("/api/spot/order", json=body)
        assert response.status_code == 200, response.text
        receipt = response.json()
        assert receipt["wait_code"] == "t1_locked" and receipt["t1_deferred_quantity"] == locked
        assert receipt["compensation"]["quantity"] == locked
        assert receipt["compensation"]["scheduled_open_tw"] == plan["scheduled_open_tw"]
        assert receipt["queued"] == (locked == 1200)
    tw.eng.process_compensation_queue(force_simulate_open=True)
    assert len(tw.db.list_compensation_orders(status="queued")) == 1
    assert len(tw.db.list_orders()) == (1 if locked == 200 else 0)


@pytest.mark.parametrize("args,reason", [
    (dict(tif="IOC", quantity=1000), "今日買進股數不可排入 IOC／FOK，請改用 ROD。"),
    (dict(tif="FOK", quantity=1000), "今日買進股數不可排入 IOC／FOK，請改用 ROD。"),
    (dict(queue_for_open=True), "預約單不可再拆排今日買進股數，請於可交易時段使用 ROD。"),
    (dict(quantity=1400), "手動可賣股數不足（欲賣 1,400 股，扣除在途委託後僅可賣 900 股）"),
])
def test_m12_ineligible_splits_are_rejected_without_queueing(tw, http, monkeypatch, args, reason):
    held(tw, monkeypatch, 1200, 300)
    body = spot(**args)
    preview = http.post("/api/spot/preview", json=body)
    assert preview.status_code == 200, preview.text
    assert preview.json()["insufficient_shares_reason"] == reason
    assert preview.json()["t1_deferred_quantity"] == 0
    assert preview.json()["immediate_quantity"] == 0  # Pass 2A returns the full SELL plan.
    response = http.post("/api/spot/order", json=dict(body, idempotency_key="r19-invalid"))
    assert response.status_code == 400 and response.json()["detail"] == reason
    assert not tw.db.list_compensation_orders() and not tw.db.list_orders()


def bank(total, rows=()):
    return BrokerAccountBalance(currency="TWD", total_cash_usd=total, available_cash_usd=total,
                                raw_status="verified_empty" if not rows else "verified", settlement_rows=rows)


@pytest.mark.parametrize("qty,parts,expected", [(500, 1, 50071), (500, 4, 50071), (1000, 1, 520)])
def test_h04_reserve_grouped_by_order_and_settlement_date(tw, monkeypatch, qty, parts, expected):
    row = order(tw, qty=qty, limit=100)
    for n in range(1, parts + 1):
        report(tw, row, n * (500 // parts if qty == 500 else 5), 100)
    now = datetime.now(timezone.utc)
    result = tw_settlement.combined_payable(tw.db, bank(500000), now)
    assert result.statutory == expected
    assert result.recorded == (50000 if qty == 500 else 500)
    assert result.net_for_reconcile == -result.recorded
    monkeypatch.setattr(tw.eng, "_uses_simulated_cash", lambda: False)
    bounds = tw.eng._compute_live_balance_bounds(
        bank(500000), local_free=500000, local_expected_total=500000-result.recorded,
        skimmed_cash=0, all_res=0, unconf_res=0, recent_buy_fills=result.recorded, recent_sell_fills=0)
    assert bounds[-1] == expected and bounds[2] == 500000 - expected and bounds[4] == 0


def test_h05_signed_sell_sync_verified_empty_posted_and_reversal(tw, monkeypatch):
    seed(tw, "spot", shares=1, cost=2)
    row = order(tw, "SELL", qty=1, limit=2, status="needs_review")
    before = total_cash(tw)
    tw.eng.resolve_review_order(row.id, "mark_filled", fill_price=2, fee_usd=4,
                                expected_revision=row.review_revision())
    assert total_cash(tw) == before - 2
    assert tw.db.get_total_manual_realized_pnl_usd() == -4
    monkeypatch.setattr(tw.eng, "_uses_simulated_cash", lambda: False)
    monkeypatch.setattr(tw.eng, "_is_paper_broker", lambda: False)
    monkeypatch.setattr(tw.eng, "reconcile_positions", lambda: {})
    assert tw.eng._get_recent_unsettled_fill_cashflows_usd() == (0, -2)
    now = datetime.now(timezone.utc)
    day = next(tw_settlement.settlement_fills(tw.db, now))["settlement"].isoformat()
    for rows in ((), (BrokerSettlement(day, -2),), (BrokerSettlement(day, 0),)):
        bal = bank(before, rows)
        result = tw_settlement.combined_payable(tw.db, bal, now)
        assert result.recorded == result.statutory == 2
        assert result.net_for_reconcile == result.net_for_reconcile_statutory == -2
        synced = tw.eng._apply_verified_broker_balance_sync_locked(bal)
        assert synced["effective_broker_cash_usd"] == before - 2 == total_cash(tw)
    tw.eng.reverse_manual_fill(row.id, expected_revision=current(tw, row).review_revision())
    assert total_cash(tw) == before and tw.db.get_manual_position("SMH").shares == 1
    assert tw_settlement.combined_payable(tw.db, bank(before), now).net_for_reconcile == 0


@pytest.fixture
def basket(tw, monkeypatch):
    tw.etf = tw.db.save_custom_etf(CustomETF(id="wave", name="Wave 19", ticker="WAVE", constituents=[
        CustomETFConstituent(symbol=sym, target_weight_pct=50) for sym in ("2317", "2330")
    ]))
    tw.clock = datetime(2026, 12, 1, 2, tzinfo=timezone.utc)
    tw.calls = []
    tw.responses = []

    def place(request, **kw):
        tw.calls.append(request)
        status, message = tw.responses.pop(0) if tw.responses else ("submitted", "")
        return BrokerOrderResult(f"leg-{len(tw.calls)}", status, 100 if status == "filled" else None,
                                 0, 0, message=message)

    monkeypatch.setattr(tw.eng, "_now_utc", lambda: tw.clock)
    monkeypatch.setattr(tw.eng.broker, "place_order", place)
    tw.flush = lambda: tw.eng.process_compensation_queue(force_simulate_open=True)
    return tw


def enqueue(basket, qty, retries=0, idx=1, budget=125000):
    c = QueuedCompensationOrder(
        id=f"comp-r19-{idx}", source="custom_etf", bot_id="wave", leg_type="custom_etf",
        symbol="2317" if idx == 1 else "2330", etf_basket_id="r19", action="BUY",
        quantity=qty, tif="ROD", retry_count=retries, budget_cap_usd=125000, basket_budget_usd=budget,
        reason="Wave 19", original_trigger_price=100, created_at=basket.clock.isoformat(),
    )
    basket.db.save_compensation_order(c)
    return c


@pytest.mark.parametrize("opening,expected", [(100, 100.5), (100.5, 101)])
def test_h03_m11_tick_before_sizing_budget_persists_on_every_http_view(basket, http, opening, expected):
    b = basket
    resp = http.post("/api/custom-etfs/wave/trade", json=dict(
        action="BUY", budget_usd=201200, slippage_limit_pct=0.1, queue_for_open=True,
        tif="ROD", idempotency_key="r19-budget"))
    assert resp.status_code == 200, resp.text
    receipt = resp.json()
    assert receipt["queued_count"] == 2 and not b.calls
    assert receipt["working_shares"] == receipt["filled_shares"] == receipt["working_count"] == 0
    assert all(leg["working_shares"] == leg["filled_shares"] == 0 for leg in receipt["legs"])
    for view in (receipt["compensations"], http.get("/api/compensation").json(),
                 b.eng.get_dashboard_snapshot()["compensation_queue"]):
        assert len(view) == 2 and all(c["basket_budget_usd"] == 201200 for c in view)
    for symbol in ("2317", "2330"):
        b.md.set_override(symbol, opening)
    b.flush()
    assert len(b.calls) == 2
    total = 0
    for c in b.db.list_compensation_orders():
        orders = b.db.find_orders_by_comp_id(c.id)
        assert orders and orders[0].quantity >= 980
        assert all(o.limit_price == expected for o in orders)
        cost = sum(etf_execution.part_cost(b.eng, c, o.quantity, expected, 0) for o in orders)
        assert cost <= c.budget_cap_usd
        total += cost
    assert total <= 201200


def test_h03_unfilled_sibling_reserves_basket_budget(basket):
    b = basket
    enqueue(b, 1000, budget=105000)
    enqueue(b, 1000, idx=2, budget=105000)
    b.flush()
    assert len(b.calls) == 2 and 0 < b.calls[1].quantity < 50
    assert sum(o.notional_usd + o.fee_usd for o in b.db.list_orders()) <= 105000


@pytest.mark.parametrize("deferred,partial", [(False, 0), (True, 0), (True, 50)])
def test_m03_m09_permanent_second_rejection_is_never_retried(basket, deferred, partial):
    b = basket
    c = enqueue(b, 1200)
    b.responses = [("filled", ""), ("unknown" if deferred else "rejected", "insufficient funds")]
    b.flush()
    assert [req.quantity for req in b.calls] == [1000, 200]
    second = b.db.get_order_by_broker_id("leg-2")
    if deferred:
        upd = snapshot(ShioajiTWBroker, second, [(partial, 100)], "Rejected") if partial else submitted(second)
        send(b, replace(upd, status="rejected", message="insufficient funds"))
    b.flush()
    if partial:  # A rejection carrying fills is not a verified execution.
        assert current(b, second).status == "needs_review"
        assert current(b, second).filled_quantity == 0 and not b.db.list_order_fills(second.id)
    else:
        assert current(b, second).reject_category == "cash_or_quota_limit"
        assert current(b, second).filled_quantity == 0
    assert not b.db.get_compensation_order(c.id + "-rem")
    assert not b.db.get_compensation_order(c.id + "-retry")
    expected = "failed" if partial else "executed"
    assert len(b.calls) == 2 and b.db.get_compensation_order(c.id).status == expected


@pytest.mark.parametrize("deferred", [True, False])
@pytest.mark.parametrize("tries", [2, 3])
def test_m09_same_retry_cap_and_cooldown_for_immediate_or_reconciled_failure(basket, deferred, tries):
    b = basket
    enqueue(b, 1000, tries)
    b.responses = [("unknown" if deferred else "rejected", "rate limit")]
    b.flush()
    if deferred:
        row = b.db.get_order_by_broker_id("leg-1")
        send(b, replace(submitted(row), status="rejected", message="rate limit"))
    b.flush()
    pending = b.db.list_compensation_orders(status="queued")
    assert len(b.calls) == 1
    if tries == 3:
        assert not pending
        return
    assert len(pending) == 1 and pending[0].retry_count == 3
    assert datetime.fromisoformat(pending[0].next_retry_at) == b.clock + timedelta(seconds=60)
    b.clock += timedelta(seconds=61)
    b.flush()
    assert len(b.calls) == 2


def test_m03_m09_m11_only_retry_eligible_remainder_and_replay_once(basket):
    b = basket
    original = enqueue(b, 1200, 2)
    b.responses = [("submitted", ""), ("rejected", "rate limit")]
    b.flush()
    rem = b.db.get_compensation_order(original.id + "-rem")
    assert rem and rem.quantity == 200 and rem.retry_count == 3
    b.flush()
    assert len(b.calls) == 2
    b.clock += timedelta(seconds=61)
    b.flush()
    assert [r.quantity for r in b.calls] == [1000, 200, 200]
    row = b.db.find_orders_by_comp_id(rem.id)[0]
    send(b, snapshot(ShioajiTWBroker, row, [(50, 99)]))
    saved = dict(etf_basket_id="r19", action="BUY", legs=[dict(symbol="2317", action="BUY",
                                                               compensation_id=original.id)])
    replay = b.eng._build_custom_etf_queued_replay(b.etf, saved)
    assert replay["working_count"] == 2 and replay["submitted_count"] == 1
    assert replay["working_shares"] == 1150 and replay["filled_shares"] == 50
    assert replay["partially_filled_count"] == 1
    assert sum(l["working_shares"] for l in replay["legs"]) == 1150


def test_m14_unknown_leg_pauses_and_broker_confirmation_releases_sibling(basket):
    b = basket
    first = enqueue(b, 100)
    sibling = enqueue(b, 100, idx=2)
    b.responses = [("unknown", "pending confirmation")]
    b.flush()
    pending = b.db.get_compensation_order(sibling.id)
    assert pending.status == "queued" and pending.wait_code == "basket_reconcile"
    row = b.db.find_orders_by_comp_id(first.id)[0]
    send(b, replace(submitted(row), unproven_working=True))
    b.flush()
    assert len(b.calls) == 1
    send(b, submitted(row))
    b.flush()
    assert [r.symbol for r in b.calls] == ["2317", "2330"]
    assert all(c.status == "executed" for c in b.db.list_compensation_orders())


def test_m06_normal_spot_receipt_and_order_history_omit_absent_fields(rig, http):
    body = dict(symbol="SMH", action="BUY", quantity=1, order_type="LMT", limit_price=10,
                idempotency_key="r19-single")
    for _ in range(2):
        result = http.post("/api/spot/order", json=body)
        assert result.status_code == 200, result.text
        assert "execution_summary" not in result.json()
    clean = http.get("/api/orders").json()[0]
    assert {"review_kind", "pricing_requires_deals", "reject_category"}.isdisjoint(clean)
    row = order(rig, status="needs_review")
    row.review_kind = "deal_anomaly"
    rig.db.save_order(row)
    history = http.get("/api/orders").json()
    assert next(o for o in history if o["id"] == row.id)["review_kind"] == "deal_anomaly"


def test_m12_deferred_shares_cannot_be_reserved_twice(tw, http, monkeypatch):
    held(tw, monkeypatch, 1200, 1200)
    body = spot(idempotency_key="r19-all-tomorrow")
    assert http.post("/api/spot/order", json=body).status_code == 200
    again = http.post("/api/spot/preview", json=spot(quantity=1)).json()
    assert not again["sufficient_shares"] and again["reserved_sell_shares"] == 1200
    assert len(tw.db.list_compensation_orders()) == 1


def test_m11_live_trade_replay_distinguishes_partial_and_submitted(basket):
    b = basket
    req = TradeCustomETFRequest(action="BUY", budget_usd=100000, tif="ROD")
    first = b.eng.trade_custom_etf("wave", req, idempotency_key="r19-direct")
    assert first["working_count"] == first["submitted_count"] == 2
    leg = b.db.get_order_by_broker_id("leg-1")
    send(b, snapshot(ShioajiTWBroker, leg, [(50, 99)]))
    replay = b.eng.trade_custom_etf("wave", req, idempotency_key="r19-direct")
    assert replay["submitted_count"] == replay["partially_filled_count"] == 1
    assert replay["working_count"] == 2 and replay["filled_shares"] == 50
    assert replay["working_shares"] == first["working_shares"] - 50
    assert sum(l["working_shares"] for l in replay["legs"]) == replay["working_shares"]
    assert len(b.calls) == 2


def test_h04_distinct_settle_dates_and_order_ids_have_separate_minima():
    def fill(oid, day, stamp):
        return dict(order_id=oid, session_date=day, created_at=stamp, action="BUY", order_qty=1000,
                    notional_usd=100, fee_usd=0, delta_qty=1)
    rows = [
        fill("a", "2026-12-01", "2026-12-01T02:00:00Z"),
        fill("a", "2026-12-01", "2026-12-02T02:00:00Z"),
        fill("a", "2026-12-02", "2026-12-02T02:00:00Z"),
        fill("b", "2026-12-01", "2026-12-01T02:00:00Z"),
    ]
    db = SimpleNamespace(list_recent_order_fills=lambda since: rows)
    now = datetime(2026, 12, 2, 2, tzinfo=timezone.utc)
    totals = tw_settlement.combined_payable(db, bank(1000), now)
    assert totals.recorded == 400 and totals.statutory == 460


def test_m03_unattempted_quantity_is_still_queued(basket):
    b = basket
    c = enqueue(b, 1200)
    leg = order(b, qty=1000, limit=100, name="sent")
    leg.comp_id = c.id
    leg.bot_id, leg.leg_type, leg.symbol = c.bot_id, "custom_etf", c.symbol
    b.db.save_order(leg)
    b.eng._finalize_comp_with_existing_order(c, leg, b.clock.isoformat())
    rem = b.db.get_compensation_order(c.id + "-rem")
    assert rem.quantity == 200 and rem.status == "queued"
    # R19-21: child keeps actual remaining budget ($125,000 - $100,142 first common-lot reserve = $24,858).
    assert rem.retry_count == 0 and rem.budget_cap_usd == 24858.0


def test_m13_live_recovery_requires_the_matching_trading_day(rig, monkeypatch):
    row = order(rig, status="needs_review")
    row.effective_et_date = "2026-12-01"
    rig.db.save_order(row)
    monkeypatch.setattr(rig.eng, "_is_paper_broker", lambda: False)
    for day in ("", "2026-12-02", "invalid"):
        send(rig, replace(submitted(row), trade_date_ymd=day))
        assert current(rig, row).status == "needs_review"
    send(rig, replace(submitted(row), trade_date_ymd="2026-12-01"))
    assert current(rig, row).status == "submitted"


def test_m05_cancel_intent_survives_malformed_deals_and_partial_recovery(rig):
    row = order(rig, qty=10)
    row.user_cancel_requested = True
    rig.db.save_order(row)
    send(rig, replace(submitted(row), status="unknown", filled_qty=3, deal_conflict=True,
                      deal_data_anomaly=True, unverified_cancel=True))
    assert current(rig, row).model_dump()["review_kind"] == "cancel_unverified"
    assert rig.db.get_kv("unverified_cancel:" + row.id)
    send(rig, snapshot(ShioajiUSBroker, row, [(3, 9)]))
    assert current(rig, row).status == "needs_review" and current(rig, row).filled_quantity == 3


def test_m06_unknown_first_leg_preserves_http_outcome(tw, http, monkeypatch):
    monkeypatch.setattr(tw.eng.broker, "place_order", lambda req: BrokerOrderResult(
        "unconfirmed", "unknown", None, 0, 0, message="等待回報"))
    res = http.post("/api/spot/order", json=spot(action="BUY", idempotency_key="r19-no-ack"))
    assert res.status_code == 400 and res.headers["X-Order-Outcome"] == "unknown"
    assert "不明" in res.json()["detail"]
    assert res.json()["execution_summary"]["unsent_shares"] == 200
    assert len(tw.db.list_orders()) == 1


def test_m06_broker_unhealthy_first_leg_returns_503(tw, http, monkeypatch):
    held(tw, monkeypatch, 1200, 0)
    monkeypatch.setattr(tw.eng, "_is_paper_broker", lambda: False)
    monkeypatch.setattr(tw.eng, "_is_quote_tradable", lambda *a, **k: True)
    monkeypatch.setattr(tw.eng.broker, "is_healthy", lambda: False)
    res = http.post("/api/spot/order", json=spot(idempotency_key="r19-offline"))
    assert res.status_code == 503, res.text
    assert res.json()["blocked"][0]["block_code"] == "broker_unhealthy"
    assert res.json()["execution_summary"]["unsent_shares"] == 200
    assert not tw.db.list_orders()


@pytest.mark.parametrize("selling", [True, False])
def test_h05_due_day_bank_posting_must_not_count_signed_sell_twice(tw, selling):
    start = total_cash(tw)
    if selling:
        seed(tw, "spot", shares=1, cost=2)
    row = order(tw, "SELL" if selling else "BUY", qty=1, limit=2)
    row.effective_et_date = "2026-12-01"
    tw.db.save_order(row)
    report(tw, row, 1, 2, fee=4 if selling else 1)
    payable = 2 if selling else 3
    t0 = datetime(2026, 12, 3, 1, 0, tzinfo=timezone.utc)
    before = tw_settlement.combined_payable(tw.db, bank(start), t0)
    assert before.t0_unconfirmed and before.recorded == payable
    short = tw_settlement.combined_payable(tw.db, bank(start - 1), t0 + timedelta(hours=2))
    assert short.t0_unconfirmed and short.statutory == payable
    posted = tw_settlement.combined_payable(tw.db, bank(start - payable), t0 + timedelta(hours=3))
    assert not posted.t0_unconfirmed and posted.net_for_reconcile == 0 and posted.recorded == 0


def test_m14_undated_rejection_cannot_release_a_live_basket_or_retry(basket, monkeypatch):
    first = enqueue(basket, 100)
    second = enqueue(basket, 100, idx=2)
    basket.responses = [("unknown", "waiting")]
    basket.flush()
    row = basket.db.find_orders_by_comp_id(first.id)[0]
    rejection = snapshot(ShioajiTWBroker, row, [], "Rejected")
    with monkeypatch.context() as patch:
        patch.setattr(basket.eng, "_is_paper_broker", lambda: False)
        send(basket, replace(rejection, message="rate limit", trade_date_ymd=""))
    basket.flush()
    assert current(basket, row).status == "needs_review"
    assert basket.db.get_compensation_order(second.id).wait_code == "basket_reconcile"
    assert not basket.db.get_compensation_order(first.id + "-retry")
    assert len(basket.calls) == 1


def test_h05_foreign_or_malformed_settlements_cannot_overwrite_tw_cash(tw, monkeypatch):
    from backend.brokers.shioaji_tw import _settlement_row

    sample = dict(amount=-2, T=2, date="2026-12-03")
    assert _settlement_row(SimpleNamespace(**sample)).currency == "TWD"
    assert _settlement_row(SimpleNamespace(**sample, currency=SimpleNamespace(value="TWD"))).amount == -2
    with pytest.raises(ValueError, match="幣別"):
        _settlement_row(SimpleNamespace(**sample, currency="USD"))
    with pytest.raises(ValueError):
        _settlement_row(SimpleNamespace(amount=float("nan")))
    monkeypatch.setattr(tw.eng, "_uses_simulated_cash", lambda: False)
    initial = total_cash(tw)
    with pytest.raises(ValueError, match="未交割款明細"):
        tw.eng._apply_verified_broker_balance_sync_locked(bank(100, (BrokerSettlement(currency="USD"),)))
    assert total_cash(tw) == initial


def test_h01_sdk_missing_trade_day_keeps_cash_and_reservation(rig, monkeypatch):
    monkeypatch.setattr(rig.eng, "_is_paper_broker", lambda: False)
    row = order(rig, qty=10)
    original = total_cash(rig)
    economic = snapshot(ShioajiUSBroker, row, [(10, 9)], "Filled")
    send(rig, replace(economic, trade_date_ymd=""))
    assert current(rig, row).status == "needs_review" and total_cash(rig) == original
    send(rig, economic)
    assert current(rig, row).status == "filled" and total_cash(rig) == original - 90


def test_m08_h01_exact_prefix_survives_tentative_increment(rig):
    row = order(rig, qty=201)
    prefix = [(198, 10), (1, "9.99")]
    send(rig, snapshot(ShioajiUSBroker, row, prefix))
    send(rig, snapshot(ShioajiUSBroker, row, prefix + [(2, None)], "Filled"))
    assert current(rig, row).tentative_fill_price
    send(rig, snapshot(ShioajiUSBroker, row, prefix + [(2, 10)], "Filled"))
    done = current(rig, row)
    assert done.status == "filled" and not done.tentative_fill_price
    assert done.notional_usd == done.cum_filled_value_usd == 2009.99
    assert [f["notional_usd"] for f in rig.db.list_order_fills(row.id)] == [1989.99, 20]
