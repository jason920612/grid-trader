"""Round 19 parity at the SDK, SQLite settlement, dispatch and HTTP boundaries."""
from dataclasses import replace
from datetime import datetime, timezone
from decimal import Decimal
from types import SimpleNamespace

import pytest

from backend.brokers.base import BrokerOrderResult
from backend.brokers.shioaji_common import stage_snapshots
from backend.brokers.shioaji_tw import ShioajiTWBroker
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.engine import etf_execution, order_evidence, strategy_engine
from backend.engine.calculator import compute_order_fees
from backend.engine.etf_bot import LegSpec, plan_basket_buy
from backend.models import ManualPosition, SpotOrderRequest, TradeCustomETFRequest
from backend.tests.test_custom_etf import _frozen_session
from backend.tests.test_wave18_parity import order, rig, total_cash
from backend.tests.test_wave19_parity import (
    basket, current, enqueue, held, http, send, snapshot, spot, submitted, tw,
)
from backend.tests.test_wave20_parity import DAY, confirmed, install_poll, sdk, set_fees


def us_setup(rig, minimum=0):
    rig.db.save_settings(rig.db.get_settings().model_copy(update=dict(
        monthly_fee_cap_usd=50000, overflow_min_fee_usd=minimum, fee_rate_pct=0.08,
        overflow_fee_rate_pct=1.0)))
    from backend.database import utc_now_iso
    rig.db.require_new_order_fill("seed", "seed", "ABC", "BUY", 1, 1, 49000, 49000, 0,
                                  utc_now_iso()[:7] + "-01T00:00:00+00:00")


def book(rig, row, qty, price):
    rig.eng._process_single_order_update(replace(
        submitted(row), status="filled" if qty == row.quantity else "partially_filled",
        filled_qty=qty, avg_fill_price=price))
    return current(rig, row)


@pytest.mark.parametrize("minimum,final", [(0, 5.40), (10, 10)])
def test_interleaved_fills_use_the_original_tier_and_one_minimum(rig, minimum, final, monkeypatch):
    us_setup(rig, minimum)
    timestamp = strategy_engine.utc_now_iso()
    monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: timestamp)
    a = order(rig, qty=10, limit=100)
    b = order(rig, qty=5, limit=100, name="b")
    assert book(rig, a, 5, 100).booked_fee_usd == .40
    assert book(rig, b, 5, 100).booked_fee_usd == .40
    assert book(rig, a, 10, 100).booked_fee_usd == final
    assert [f["fee_usd"] for f in rig.db.list_order_fills(a.id)] == [.40, round(final - .4, 2)]
    rig.eng._apply_tentative_price_correction(current(rig, a), 99)
    assert current(rig, b).booked_fee_usd == .40
    assert [f["fee_usd"] for f in rig.db.list_order_fills(a.id)] == [.40, 9.60 if minimum else 4.90]


def test_late_us_price_replays_the_original_fill_and_cascades_once(rig):
    us_setup(rig)
    a = book(rig, order(rig, qty=10, limit=100), 10, 100)
    b = book(rig, order(rig, qty=5, limit=100, name="b"), 5, 100)
    assert a.booked_fee_usd == .8 and b.booked_fee_usd == 5
    cash = total_cash(rig)
    result = rig.eng._apply_tentative_price_correction(a, 99)
    assert result["cash_delta_usd"] == 10.01
    assert current(rig, a).booked_fee_usd == .79
    assert current(rig, b).booked_fee_usd == 4.91
    assert total_cash(rig) == round(cash + 10.10, 2)
    assert rig.db.get_manual_position("SMH").total_cost_basis == 1495.70
    rig.eng._apply_tentative_price_correction(a, 99)
    assert total_cash(rig) == round(cash + 10.10, 2)


def sdk_trade(adapter, *, oid="", day=DAY, lot="Common", action="BUY", symbol="2330",
              lots=2, deals=((1, 90), (1, None)), price=110):
    return SimpleNamespace(
        order=SimpleNamespace(id=oid, action=action, quantity=lots, price=price,
                              order_lot=lot if adapter is ShioajiTWBroker else None),
        contract=SimpleNamespace(code=symbol),
        status=SimpleNamespace(
            status="Filled" if deals else "Submitted", trade_date=day, deal_quantity=sum(q for q, _ in deals),
            deals=[SimpleNamespace(seq=i, quantity=q, price=p) for i, (q, p) in enumerate(deals)]))


@pytest.mark.parametrize("adapter", [ShioajiTWBroker, ShioajiUSBroker])
def test_idless_placement_cannot_be_settled_at_incomplete_average(request, rig, monkeypatch, adapter):
    if adapter is ShioajiTWBroker:
        request.getfixturevalue("tw")
        symbol, tif, unit = "2330", "ROD", 1
    else:
        symbol, tif, unit = "SMH", "DAY", 1000
        monkeypatch.setattr(rig.eng, "get_market_session", lambda: _frozen_session("rth", DAY))
        rig.md.set_override(symbol, 100)
        pools = rig.db.get_pools()
        pools.broker_cash_usd = 500000
        rig.db.save_pools(pools, confirm_balance=True)
    broker = adapter.__new__(adapter)
    broker._order_lot_mult_by_id = {}
    args = dict(symbol=symbol, lots=unit * 2, deals=((unit, 90), (unit, None)))
    u = broker._parse_trade_to_update(sdk_trade(adapter, **args), placement=True)
    assert not u.broker_order_id and u.filled_qty == 2000 and u.unpriced_deals_present
    result = BrokerOrderResult("", "unknown", None, 0, 0, initial_update=u)
    monkeypatch.setattr(rig.eng.broker, "place_order", lambda req: result)
    body = spot(symbol=symbol, action="BUY", quantity=2000, limit_price=110, tif=tif)
    rec = rig.eng.place_spot_order(SpotOrderRequest(**body))
    row = rig.db.get_order_by_id(rec["order"]["id"])
    assert row.status == "unknown" and not row.broker_order_id
    assert order_evidence.quantity_floor(rig.db, row) == 2000 and row.pricing_requires_deals
    old = order(rig, name="old")
    old.broker_order_id, old.submitted_et_date = "real", "2026-11-30"
    rig.db.save_order(old)
    aggregate = replace(sdk(row, [], qty=2000, state="Filled", avg_price=90), broker_order_id="real")
    ambiguous = replace(aggregate, broker_order_id="another", limit_price=row.limit_price - .5)
    monkeypatch.setattr(rig.eng.broker, "list_all_trades", lambda: [aggregate, ambiguous])
    rig.eng._reconcile_unknown_orders()
    assert not current(rig, row).broker_order_id
    monkeypatch.setattr(rig.eng.broker, "list_all_trades", lambda: [aggregate])
    rig.eng._reconcile_unknown_orders()
    bound = current(rig, row)
    assert bound.broker_order_id == "real" and bound.pricing_requires_deals and bound.tentative_fill_price
    assert bound.notional_usd != 180000
    args.update(oid="real", deals=((unit, 90), (unit, 100)))
    complete = broker._parse_trade_to_update(sdk_trade(adapter, **args))
    rig.eng._process_single_order_update(complete)
    assert current(rig, row).notional_usd == 190000
    assert not current(rig, row).pricing_requires_deals


@pytest.mark.parametrize("change", [
    dict(action="SELL"), dict(symbol="2317"), dict(order_qty=2001),
    dict(lot_multiplier=1), dict(trade_date_ymd=""), dict(trade_date_ymd="2026-11-30"),
])
def test_invalid_idless_identity_does_not_create_fill_floor(tw, change):
    row = order(tw, qty=2000, limit=110)
    row.symbol, row.broker_order_id, row.submitted_et_date = "2330", "", DAY
    broker = ShioajiTWBroker.__new__(ShioajiTWBroker)
    update = broker._parse_trade_to_update(sdk_trade(ShioajiTWBroker), placement=True)
    order_evidence.record_placement(tw.db, row, BrokerOrderResult(
        "", "unknown", None, 0, 0, initial_update=replace(update, **change)))
    assert not current(tw, row).pricing_requires_deals and not order_evidence.quantity_floor(tw.db, row)
    assert tw.db.get_kv("identity_conflict:" + row.id)


@pytest.mark.parametrize("interim", [False, True])
def test_clean_same_quantity_deals_resume_cancel_without_rebooking(rig, monkeypatch, interim):
    row = order(rig, qty=10, limit=100)
    clean = snapshot(ShioajiUSBroker, row, [(4, 100)])
    send(rig, clean)
    cash = total_cash(rig)
    booked = current(rig, row)
    booked.user_cancel_requested = True
    booked.status = "cancel_pending"
    rig.db.save_order(booked)
    bad = sdk(row, [dict(seq=1, quantity=4, price=100), dict(seq=2, quantity=4)])
    send(rig, bad)
    locked = current(rig, row)
    assert locked.pricing_requires_deals and not locked.tentative_fill_price
    if interim:
        send(rig, sdk(row, [], avg_price=100))
        send(rig, replace(clean, price_corroborated=False))
        locked = current(rig, row)
        assert locked.pricing_requires_deals and not locked.tentative_fill_price
    calls = []
    confirmed = replace(clean, price_corroborated=True)
    install_poll(rig, monkeypatch, lambda ids, **kw: {row.broker_order_id: confirmed})
    monkeypatch.setattr(rig.eng, "_is_paper_broker", lambda: False)
    monkeypatch.setattr(rig.eng, "_order_session_closed", lambda o: False)
    monkeypatch.setattr(rig.eng.broker, "cancel_order", lambda oid: (calls.append(oid) or True, "ok"))
    rig.eng.sync_broker_orders(periodic=True)
    after = current(rig, row)
    assert after.user_cancel_requested and not after.pricing_requires_deals
    assert after.status == "cancel_pending" and calls == [row.broker_order_id]
    assert not rig.db.get_kv("unverified_cancel:" + row.id)
    assert total_cash(rig) == cash and len(rig.db.list_order_fills(row.id)) == 1
    send(rig, replace(confirmed, status="cancelled", cancel_quantity=6))
    assert current(rig, row).status == "cancelled" and current(rig, row).filled_quantity == 4


@pytest.mark.parametrize("blocker", ["fraction", "reversed", "floor", "other_day", "aggregate"])
def test_same_price_cannot_resume_cancel_while_evidence_conflicts(rig, blocker):
    row = book(rig, order(rig, qty=10, limit=100), 4, 100)
    row.status = "needs_review"
    row.review_kind = "deal_anomaly"
    row.user_cancel_requested = True
    row.pricing_requires_deals = True
    row.manual_fill_reversed = blocker == "reversed"
    if blocker == "fraction":
        row.last_fractional_qty = 4.5
    if blocker == "floor":
        rig.db.set_kv("cancel_observed_qty:" + row.id, "5")
    rig.db.save_order(row)
    clean = snapshot(ShioajiUSBroker, row, [(4, 100)])
    if blocker == "aggregate":
        clean = sdk(row, [], avg_price=100)
    day = "2026-11-30" if blocker == "other_day" else DAY
    send(rig, replace(clean, price_corroborated=True, trade_date_ymd=day))
    after = current(rig, row)
    assert after.status == "needs_review" and after.pricing_requires_deals
    assert after.filled_quantity == 4 and after.user_cancel_requested


@pytest.mark.parametrize("fields", [
    dict(sdk_report=True), dict(exact_filled_qty=4), dict(deals_qty=4), dict(exact_cum_value=Decimal("400")),
    dict(exact_cum_gross=Decimal("400")), dict(deal_min_price=Decimal("100")),
])
def test_display_average_with_sdk_fields_is_never_direct(rig, fields):
    row = order(rig, qty=4, limit=110)
    send(rig, replace(submitted(row), status="filled", filled_qty=4, avg_fill_price=100, **fields))
    assert current(rig, row).tentative_fill_price and current(rig, row).notional_usd == 440


def test_periodic_filled_watch_rotates_and_bypasses_cache(rig, monkeypatch):
    first = book(rig, order(rig), 2, 10)
    with rig.db.atomic():
        for n in range(106):
            rig.db.save_order(first.model_copy(update=dict(id=str(n), broker_order_id=str(n))))
    pages = []

    def poll(ids, *, force):
        assert force
        pages.append(set(ids))
        return {}

    install_poll(rig, monkeypatch, poll)
    for _ in range(3):
        rig.eng.sync_broker_orders(periodic=True, run_background=False)
    assert list(map(len, pages)) == [100, 7, 100]
    assert pages[0].isdisjoint(pages[1]) and pages[2] == pages[0]


@pytest.mark.parametrize("change", [
    dict(trade_date_ymd="2026-11-30"), dict(trade_date_ymd=""), dict(symbol="ABC"),
    dict(action="SELL"), dict(order_qty=9), dict(floor=1), {},
])
def test_manual_dispatch_checks_latest_ownership_and_date_scoped_id(rig, monkeypatch, change):
    row = order(rig, qty=10, limit=100)
    old = row.model_copy(update=dict(id="old", submitted_et_date="2026-11-30", status="cancelled"))
    rig.db.save_order(old)
    good = replace(submitted(row), trade_date_ymd=DAY, sdk_report=True)
    later = replace(good, **({} if "floor" in change else change))
    calls = []
    monkeypatch.setattr(rig.eng, "_is_paper_broker", lambda: False)
    monkeypatch.setattr(rig.eng, "_closeout_on_cancel_request", lambda o: None)
    monkeypatch.setattr(rig.eng, "sync_broker_orders", lambda **kw: [])
    monkeypatch.setattr(rig.eng.broker, "sync_open_orders", lambda ids: {row.broker_order_id: later})
    monkeypatch.setattr(rig.eng.broker, "cancel_order", lambda oid: (calls.append(oid) or True, "ok"))
    if "floor" in change:
        rig.db.set_kv("cancel_observed_qty:" + row.id, "1")
    rig.eng.cancel_order_by_id(row.id)
    assert calls == ([] if change else [row.broker_order_id])
    assert current(rig, row).status == ("needs_review" if change else "cancel_pending")


def test_closeout_does_not_expire_the_previous_owner_of_a_recycled_id(rig, monkeypatch):
    row = order(rig)
    old = row.model_copy(update=dict(id="old", submitted_et_date="2026-11-30"))
    rig.db.save_order(old)
    good = replace(submitted(row), trade_date_ymd=DAY, sdk_report=True)
    install_poll(rig, monkeypatch, lambda ids, **kw: {row.broker_order_id: good})
    monkeypatch.setattr(rig.eng, "_is_paper_broker", lambda: False)
    monkeypatch.setattr(rig.eng, "_order_session_closed", lambda o, now: o.id == old.id)
    assert rig.eng._run_session_closeout() == []
    assert current(rig, old).status == old.status


@pytest.mark.parametrize("adapter", [ShioajiTWBroker, ShioajiUSBroker])
def test_sdk_cross_day_cancel_uses_only_the_fresh_trade_object(adapter):
    broker = adapter.__new__(adapter)
    broker._order_lot_mult_by_id = {}
    broker._connected = True
    calls = []
    broker._api = SimpleNamespace(cancel_order=lambda trade: calls.append(trade))
    old = sdk_trade(adapter, oid="same", deals=(), day="2026-11-30")
    today = sdk_trade(adapter, oid="same", deals=())
    stage_snapshots(broker, [today, old])
    latest = broker._cached_trade_updates["same"]
    assert latest.trade_date_ymd == DAY and not latest.identity_conflict
    broker.get_order_status = lambda oid: latest
    verify = lambda u: u is not None and u.trade_date_ymd == DAY
    broker._active_trades["same"] = old
    assert not broker.cancel_order("same", verify=verify)[0] and not calls
    broker._active_trades["same"] = today
    broker.cancel_order("same", verify=verify)
    assert calls == [today]


@pytest.mark.parametrize("qty,opening_cash", [(500, 50115), (600, 60129)])
def test_tw_local_only_charges_just_the_unabsorbed_difference(tw, monkeypatch, qty, opening_cash):
    set_fees(tw, strict_live_balance_check=False)
    pools = tw.db.get_pools()
    pools.broker_cash_usd = opening_cash
    tw.db.save_pools(pools, confirm_balance=True)
    row = order(tw, qty=qty, limit=100)
    row.symbol, row.submitted_et_date = "2330", DAY
    tw.db.save_order(row)
    book(tw, row, 500, 100)
    assert tw.db.get_pools().broker_cash_usd == opening_cash - 50014
    monkeypatch.setattr(tw.eng, "_now_utc", lambda: datetime(2026, 12, 1, 3, tzinfo=timezone.utc))
    monkeypatch.setattr(tw.eng, "_is_paper_broker", lambda: False)
    monkeypatch.setattr(tw.eng, "_get_live_broker_balance_cached", lambda **kw: (None, "unavailable"))
    gate = tw.eng._evaluate_buy_cash_gate(101, notify_on_block=False)
    assert gate["balance_source"] == "local_only" and gate["effective_free_cash_usd"] == 44
    assert not gate["allowed"]
    if qty > 500:
        assert tw.eng._get_buy_reservations()[0] == 10071
        return
    # A verified alignment can absorb part or all of the extra fee. Neither should change free cash.
    pools = tw.db.get_pools()
    for paid in (20, 37):
        before = pools.broker_cash_usd
        pools.broker_cash_usd -= paid
        tw.eng._save_aligned_cash(pools, before, True)
        assert tw.eng._evaluate_buy_cash_gate(101, notify_on_block=False)["effective_free_cash_usd"] == 44


def canonical(**overrides):
    return spot(**{**dict(expected_immediate_shares=1000, expected_deferred_shares=200,
                         expected_deferred_trade_date="2026-12-02", idempotency_key="r21-split"), **overrides})


@pytest.mark.parametrize("patch", [
    dict(expected_immediate_shares=None), dict(expected_deferred_shares=None),
    dict(expected_deferred_trade_date=None), dict(expected_target_et_date=DAY),
    dict(expected_immediate_quantity=999), dict(expected_t1_deferred_quantity=199),
])
def test_reject_partial_and_contradictory_split_fields(tw, http, monkeypatch, patch):
    held(tw, monkeypatch, 1200, 200)
    assert http.post("/api/spot/order", json=canonical(**patch)).status_code == 422
    assert not tw.db.list_orders() and not tw.db.list_compensation_orders()


def test_split_conflict_and_consistent_aliases(tw, http, monkeypatch):
    held(tw, monkeypatch, 1200, 200)
    res = http.post("/api/spot/order", json=canonical(expected_deferred_trade_date=DAY))
    assert res.status_code == 409 and res.json()["code"] == "split_plan_changed"
    assert not tw.db.list_compensation_orders()
    res = http.post("/api/spot/order", json={**canonical(), **confirmed()})
    assert res.status_code == 200 and res.json()["t1_deferred_quantity"] == 200


@pytest.mark.parametrize("phase", ["deferred", "pending"])
def test_session_closes_during_split_persistence(tw, http, monkeypatch, phase):
    held(tw, monkeypatch, 1200, 200)
    original = tw.db.save_compensation_order if phase == "deferred" else tw.db.save_order

    def persist(row):
        result = original(row)
        monkeypatch.setattr(tw.eng, "get_market_session", lambda: _frozen_session("after_hours", DAY))
        return result

    monkeypatch.setattr(tw.db, original.__name__, persist)
    monkeypatch.setattr(tw.eng.broker, "place_order", lambda req: pytest.fail("market closed"))
    for _ in range(2):
        result = http.post("/api/spot/order", json=canonical())
        assert result.status_code == 400 and result.json()["definitely_unsent"]
        assert result.json()["compensation"]["quantity"] == 200
    assert not tw.db.list_orders() and len(tw.db.list_compensation_orders()) == 1


def test_http_write_admission_signals(tw, http, monkeypatch):
    from backend import main
    monkeypatch.setattr(main, "_inflight_idem_keys", {("paper", "r21-split")})
    res = http.post("/api/spot/order", json=canonical())
    assert res.status_code == 409 and res.headers["x-idempotency-state"] == "processing"
    monkeypatch.setattr(main, "_http_write_inflight_counts", {"paper": main._HTTP_MAX_INFLIGHT_PER_ACCOUNT})
    res = http.post("/api/spot/order", json=canonical(idempotency_key="r21-busy"))
    assert res.status_code == 503 and res.headers["retry-after"] == "1"
    assert res.json()["definitely_unsent"] and not tw.db.list_orders()


def test_preview_signed_sale_and_statutory_reserve(tw, http):
    set_fees(tw)
    fees = compute_order_fees("SELL", 1, .01)
    assert fees.net_settlement_usd == fees.cash_delta_usd == -.01
    tw.db.save_manual_position(ManualPosition(symbol="2330", shares=10, avg_cost=90,
                                             total_cost_basis=910, pure_cost=900))
    selling = http.post("/api/spot/preview", json=spot(quantity=4)).json()
    assert selling["buy_cash_reserve_usd"] is None
    assert selling["estimated_realized_pnl_usd"] == selling["fees"]["cash_delta_usd"] - 364
    buying = http.post("/api/spot/preview", json=spot(action="BUY", quantity=500)).json()
    assert buying["buy_cash_reserve_usd"] == 50071 and buying["fees"]["net_settlement_usd"] == 50014


def test_tw_bot_leg_reserve_tracks_split_minima_and_queue_resize(tw):
    set_fees(tw, tw_common_lot_min_fee_twd=1)
    spec = LegSpec("2330", "", 1, 10, 10)
    legs = plan_basket_buy(10031, [spec], 0, 0, tw_settings=tw.db.get_settings())
    assert (legs[0].planned_shares, legs[0].est_cost_usd) == (1001, 10031)
    item = SimpleNamespace(action="BUY", symbol="2330", original_trigger_price=10,
                           slippage_limit_pct=0, tif="ROD")
    tw.eng._size_etf_comp(item, 1001)
    assert item.budget_cap_usd == 10031
    tw.eng._size_etf_comp(item, 1)
    assert item.quantity == 1 and item.budget_cap_usd == 11


def test_etf_plan_queue_and_trim_use_statutory_fees(basket):
    b = basket
    set_fees(b)
    req = TradeCustomETFRequest(action="BUY", budget_usd=100142, slippage_limit_pct=0,
                                tif="ROD", queue_for_open=True)
    plan = b.eng.preview_custom_etf_trade("wave", req)
    assert plan["effective_required_usd"] == 100142 and plan["total_buy_net_usd"] == 100028
    assert plan["buy_cash_reserve_usd"] == sum(leg["buy_cash_reserve_usd"] for leg in plan["legs"]) == 100142
    assert all(leg["net_settlement_usd"] == 50014 for leg in plan["legs"])
    trimmed = b.eng.preview_custom_etf_trade("wave", req.model_copy(update=dict(budget_usd=100141)))
    assert sum(leg["planned_shares"] for leg in trimmed["legs"]) == 999
    pools = b.db.get_pools()
    pools.broker_cash_usd = 100141
    b.db.save_pools(pools, confirm_balance=True)
    assert not b.eng.preview_custom_etf_trade("wave", req)["sufficient_funds"]
    pools.broker_cash_usd += 1
    b.db.save_pools(pools, confirm_balance=True)
    res = b.eng.trade_custom_etf("wave", req, "r21-queue")
    assert [c["budget_cap_usd"] for c in res["compensations"]] == [50071, 50071]


@pytest.mark.parametrize("retry", [False, True])
def test_tail_budget_keeps_last_odd_lot_minimum(basket, retry):
    b = basket
    parent = enqueue(b, 1001, budget=10031)
    parent.budget_cap_usd = 10031
    parent.original_trigger_price = 10
    b.db.save_compensation_order(parent)
    first = order(b, qty=1000)
    first.symbol, first.comp_id, first.bot_id = parent.symbol, parent.id, parent.bot_id
    first.leg_type, first.etf_basket_id = "custom_etf", parent.etf_basket_id
    b.db.save_order(first)
    if retry:
        parent.status = "executed"
        b.db.save_compensation_order(parent)
        tail = first.model_copy(update=dict(id="tail", broker_order_id="tail", quantity=1,
                                            status="rejected", reject_category="rate_limited"))
        b.db.save_order(tail)
        b.eng._reconcile_executed_rejection(tail)
    else:
        b.eng._finalize_comp_with_existing_order(parent, first, b.clock.isoformat())
    child = b.db.get_compensation_order(parent.id + ("-retry" if retry else "-rem"))
    assert child.quantity == 1 and child.budget_cap_usd == 11
    assert etf_execution.affordable(b.eng, child, 10, 0) == 1


def test_cash_skip_and_cleared_kill_generation_survive_restart(basket, monkeypatch, tmp_path):
    b = basket
    b.eng.set_emergency_kill_latch(True)
    assert b.eng.ensure_kill_latch_persisted()[0]
    b.eng.release_kill_switch_atomic()
    epoch = b.eng._kill_epoch
    assert epoch == b.db.kill_switch_generation() > 0
    req = TradeCustomETFRequest(action="BUY", budget_usd=100000, tif="ROD")
    real = b.eng._evaluate_buy_cash_gate

    def gate(*args, **kwargs):
        result = real(*args, **kwargs)
        if b.calls:
            result.update(allowed=False, block_code="insufficient_cash", reason="cash")
        return result

    monkeypatch.setattr(b.eng, "_evaluate_buy_cash_gate", gate)
    key = "r21-resume"
    result = b.eng.trade_custom_etf("wave", req, key)
    assert result["skipped_count"] == 1 and len(b.calls) == 1
    assert result["aborted_reason"] == "insufficient_cash"
    assert b.db.get_idempotency_result(key)["resume_from"] == 1
    db = type(b.db)(tmp_path / "test.db")
    restarted = type(b.eng)(db=db, market_data=b.md)
    assert restarted._kill_epoch == epoch
    for field in ("get_market_session", "_get_tw_price_limits", "_tw_today"):
        monkeypatch.setattr(restarted, field, getattr(b.eng, field))
    monkeypatch.setattr(restarted.broker, "place_order", b.eng.broker.place_order)
    restarted.trade_custom_etf("wave", req, key)
    assert [req.symbol for req in b.calls] == ["2317", "2330"]
    assert not db.pending_etf_resumes()


@pytest.mark.parametrize("kind,clock", [("MKT", "09:00"), ("LMT", "08:30")])
def test_holiday_roll_preserves_intent_clock(basket, kind, clock):
    comp = enqueue(basket, 1)
    comp.target_et_date = DAY
    comp.order_type = kind
    basket.db.save_compensation_order(comp)
    basket.eng._roll_forward_queued_reservations(datetime.fromisoformat(DAY).date())
    rolled = basket.db.get_compensation_order(comp.id)
    assert rolled.target_et_date == "2026-12-02"
    assert rolled.scheduled_open_tw == f"12/02 {clock}（休市順延）"


def test_us_manual_price_reversal_restores_downstream_fee_and_cash(rig):
    us_setup(rig)
    a = book(rig, order(rig, qty=10, limit=100), 10, 100)
    a.tentative_fill_price = True
    rig.db.save_order(a)
    b = book(rig, order(rig, qty=5, limit=100, name="b"), 5, 100)
    before = total_cash(rig)
    marked = rig.eng.resolve_review_order(
        a.id, "mark_filled", fill_price=99, expected_revision=a.review_revision(), idempotency_key="r21-price")
    assert current(rig, b).booked_fee_usd == 4.91
    rig.eng.reverse_manual_fill(a.id, expected_revision=marked["order"]["review_revision"])
    assert current(rig, b).booked_fee_usd == 5
    assert total_cash(rig) == before
    assert rig.db.get_manual_position("SMH").total_cost_basis == 1505.8


@pytest.mark.parametrize("lock", ["fee_manually_verified", "fee_only_manual", "manual_fill_reversed"])
def test_fee_cascade_preserves_verified_or_reversed_fees(rig, lock):
    us_setup(rig)
    a = book(rig, order(rig, qty=10, limit=100), 10, 100)
    b = book(rig, order(rig, qty=5, limit=100, name="b"), 5, 100)
    if lock == "fee_only_manual":
        b.manual_fill_snapshot_json = '{"fee_only_manual":true}'
    else:
        setattr(b, lock, True)
    rig.db.save_order(b)
    before = total_cash(rig)
    rig.eng._apply_tentative_price_correction(a, 99)
    assert current(rig, b).booked_fee_usd == 5
    assert total_cash(rig) == round(before + 10.01, 2)
