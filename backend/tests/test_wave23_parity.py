"""Round 21. Exercise the matching, settlement, review and order-entry boundaries in SQLite."""
import json
from dataclasses import replace

import pytest
from pydantic import ValidationError

from backend.brokers.base import BrokerOrderRequest, BrokerOrderResult
from backend.engine import spot_receipt
from backend.engine.calculator import seq_sort_key, us_fee_timeline
from backend.engine.order_review import ReviewConflict
from backend.models import QueuedCompensationOrder, SpotOrderRequest, TradeCustomETFRequest
from backend.tests.test_custom_etf import _frozen_session
from backend.tests.test_wave18_parity import order, rig, seed, total_cash
from backend.tests.test_wave19_parity import basket, current, held, spot, submitted, tw
from backend.tests.test_wave20_parity import DAY
from backend.tests.test_wave21_parity import book, us_setup
from backend.tests.test_wave22_parity import deal, fees, local_free, observe, offline_ledger, poll, slices


def unbind(rig, row):
    rig.db.save_order(row.model_copy(update={"broker_order_id": "", "status": "unknown"}))


@pytest.mark.parametrize("standalone", [False, True])
def test_recovered_trades_settle_in_one_interleaved_batch(rig, poll, monkeypatch, standalone):
    a = order(rig, qty=10, limit=100)
    b = order(rig, name="b", qty=5, limit=100)
    first = observe(a, deal(3), deal(1))
    middle = observe(b, deal(2))
    unbind(rig, b)
    if standalone:
        unbind(rig, a)
    monkeypatch.setattr(rig.eng.broker, "list_all_trades", lambda: [middle, first])
    cash = total_cash(rig)
    events = rig.eng._reconcile_unknown_orders() if standalone else poll(first)
    assert [e["order"]["id"] for e in events if "delta_qty" in e] == [a.id, b.id, a.id]
    assert slices(rig, a) == [.40, 9.60] and slices(rig, b) == [10]
    assert total_cash(rig) == cash - 1520


def test_recovered_broker_number_reused_across_trading_days(rig, poll, monkeypatch):
    early = order(rig, qty=5, limit=100)
    late = order(rig, name="b", qty=6, limit=100)
    early.submitted_et_date = "2026-11-30"
    first = replace(observe(early, deal(1, time="2026-11-30T15:00:00Z")), trade_date_ymd=early.submitted_et_date)
    last = replace(observe(late, deal(2, qty=6)), broker_order_id=first.broker_order_id)
    unbind(rig, early)
    unbind(rig, late)
    monkeypatch.setattr(rig.eng.broker, "list_all_trades", lambda: [last, first])
    events = poll()
    assert [e["order"]["id"] for e in events if "delta_qty" in e] == [early.id, late.id]
    assert slices(rig, early) == [.4] and slices(rig, late) == [10]


@pytest.mark.parametrize("sdk", [True, False])
def test_recovery_keeps_sdk_timestamp_guard_and_plain_average(rig, poll, monkeypatch, sdk):
    a = order(rig, qty=5, limit=100)
    b = order(rig, name="b", qty=6, limit=100)
    unbind(rig, b)

    def untimed(row):
        return replace(submitted(row), trade_date_ymd=DAY, sdk_report=sdk, avg_fill_price=100,
                       status="filled", filled_qty=row.quantity)

    monkeypatch.setattr(rig.eng.broker, "list_all_trades", lambda: [untimed(b)])
    cash = total_cash(rig)
    poll(untimed(a))
    if sdk:
        assert all(current(rig, row).status == "needs_review" and not slices(rig, row) for row in (a, b))
        assert total_cash(rig) == cash
        poll(observe(b, deal(2, qty=6)), observe(a, deal(1)))
        assert total_cash(rig) == round(cash - 1110.40, 2)
    else:
        assert all(current(rig, row).status == "filled" and not current(rig, row).tentative_fill_price
                   for row in (a, b))


def test_raw_sequences_missing_first_and_stable_reopen(rig, poll, tmp_path):
    stamp = DAY + "T15:01:02Z"
    keys = ["10", "02", "2", "xyz", "", "0", "２"]
    orders = [order(rig, name=str(i), qty=5, limit=100) for i in range(len(keys))]
    # Each new poll inserts a peer at the same time, sometimes ahead of previously priced rows.
    for row, seq in zip(orders, keys):
        poll(observe(row, deal(seq, time=stamp)))
    db = type(rig.db)(tmp_path / "test.db")
    assert [db.list_order_fills(o.id)[0]["deal_seq"] for o in orders] == [k or None for k in keys]
    expected = [None, "0", "02", "2", "10", "xyz", "２"]
    rows = db.us_fee_rows({DAY[:7]})
    assert [r["deal_seq"] for r in rows] == expected
    assert [r["deal_seq"] for r in db.owner_fills_chronological(orders[0])] == expected
    assert [r["order_id"] for r in rows] == list(us_fee_timeline(rows, db.get_settings()))
    assert [db.get_order_by_id(r["order_id"]).booked_fee_usd for r in rows] == [.4] + [10] * 6
    assert seq_sort_key(None) == seq_sort_key("") == (0, 0, "", "")
    assert seq_sort_key("9" * 5000) < seq_sort_key("1" + "0" * 5000) < seq_sort_key("２")


@pytest.mark.parametrize("initial", ["seed", "execution"])
def test_late_purchase_replays_intervening_sale_from_opening_inventory(rig, poll, initial):
    def settle(row, seq, px):
        u = observe(row, deal(seq, qty=row.quantity, price=px))
        for report, part, missing in rig.eng._ordered_sync_updates([u.broker_order_id], {u.broker_order_id: u}):
            assert part and not missing
            rig.eng._process_single_order_update(report, fill_slice=part, manual_fee_override=0)

    if initial == "seed":
        seed(rig, "spot", shares=10, cost=1000)
    else:
        settle(order(rig, qty=10, limit=100), 1, 100)
    sale = order(rig, "SELL", name="sale", qty=5, limit=130)
    settle(sale, 3, 130)
    opening = json.loads(rig.db.get_kv("spot_seed:SMH"))
    assert (opening or {}).get("shares", 0) == (10 if initial == "seed" else 0)
    assert rig.db.get_total_manual_realized_pnl_usd() == 150
    cash = total_cash(rig)
    settle(order(rig, name="late", qty=10, limit=120), 2, 120)
    pos = rig.db.get_manual_position("SMH")
    assert (pos.shares, pos.avg_cost, pos.pure_cost, pos.total_cost_basis) == (15, 110, 1650, 1650)
    assert pos.realized_pnl_usd == current(rig, sale).booked_realized_profit_usd == 100
    assert rig.db.get_total_manual_realized_pnl_usd() == 100 and total_cash(rig) == cash - 1200
    with rig.db.atomic() as conn:
        entry, = conn.execute("SELECT data FROM manual_realized_pnl WHERE order_id=?", (sale.id,))
        assert json.loads(entry[0])["avg_cost"] == 110


def test_late_callback_replays_both_sale_basis_and_displaced_fee(rig, poll):
    fees(rig, monthly_fee_cap_usd=2200, overflow_min_fee_usd=0)
    a = order(rig, qty=10, limit=100)
    b = order(rig, name="b", qty=10, limit=120)
    sale = order(rig, "SELL", name="sale", qty=5, limit=130)
    poll(observe(a, deal(1, qty=10)), observe(sale, deal(3, price=130)))
    assert current(rig, sale).booked_fee_usd == .52
    rig.eng._handle_broker_order_callback(observe(b, deal(2, qty=10, price=120)))
    pos = rig.db.get_manual_position("SMH")
    assert (pos.pure_cost, pos.total_cost_basis, pos.realized_pnl_usd) == (1650, 1651.32, 93.06)
    assert current(rig, sale).booked_fee_usd == 6.5
    assert current(rig, sale).booked_realized_profit_usd == rig.db.get_total_manual_realized_pnl_usd() == 93.06


@pytest.mark.parametrize("owner", ["spot", "bot", "etf", "legacy"])
def test_reverse_exact_downstream_after_rate_change(rig, owner):
    us_setup(rig)
    legacy = owner == "legacy"
    if legacy:
        owner = "spot"
    if owner != "spot":
        seed(rig, owner, shares=0, cost=0)
    a = book(rig, order(rig, qty=10, limit=100), 10, 100)
    a.tentative_fill_price = True
    rig.db.save_order(a)
    b = book(rig, order(rig, qty=5, limit=100, name="b", owner=owner), 5, 100)
    sale = book(rig, order(rig, "SELL", qty=2, limit=130, name="sale", owner=owner), 2, 130)
    if legacy:
        rig.db.delete_kv("spot_seed:SMH")
        with rig.db.atomic() as conn:
            conn.execute("UPDATE manual_realized_pnl SET id='old', data=json_set(data,'$.id','old')")
    cash = rig.db.get_pools()
    pnl = rig.db.get_total_manual_realized_pnl_usd()
    fills = rig.db.list_order_fills(b.id)
    pos = rig.db.get_manual_position("SMH")
    assert b.booked_fee_usd == 5
    marked = rig.eng.resolve_review_order(a.id, "mark_filled", fill_price=99, expected_revision=a.review_revision())
    snap = json.loads(current(rig, a).manual_fill_snapshot_json)
    assert snap["us_fee_settings"]["overflow_fee_rate_pct"] == 1
    assert snap["pre_downstream"][b.id]["order"]["booked_fee_usd"] == 5
    assert snap["post_downstream"][b.id]["order"]["booked_fee_usd"] == current(rig, b).booked_fee_usd == 4.91
    rig.db.save_settings(rig.db.get_settings().model_copy(update={"overflow_fee_rate_pct": 2.0}))
    rig.eng.reverse_manual_fill(a.id, expected_revision=marked["order"]["review_revision"])
    assert current(rig, b) == b and rig.db.list_order_fills(b.id) == fills
    assert current(rig, sale) == sale
    assert rig.db.get_total_manual_realized_pnl_usd() == pnl
    assert rig.db.get_pools().broker_cash_usd == cash.broker_cash_usd
    assert rig.db.get_pools().skimmed_cash_pool_usd == cash.skimmed_cash_pool_usd
    assert rig.db.get_manual_position("SMH").total_cost_basis == pos.total_cost_basis


@pytest.mark.parametrize("change", ["order", "execution", "related_sale", "sale_execution"])
def test_reversal_refuses_independent_downstream_edit_atomically(rig, change):
    us_setup(rig)
    a = book(rig, order(rig, qty=10, limit=100), 10, 100)
    a.tentative_fill_price = True
    rig.db.save_order(a)
    b = book(rig, order(rig, name="b", qty=5, limit=100), 5, 100)
    sale = book(rig, order(rig, "SELL", name="sale", qty=2, limit=130), 2, 130)
    rig.eng.resolve_review_order(a.id, "mark_filled", fill_price=99)
    edited = sale if "sale" in change else b
    if change in ("order", "related_sale"):
        rig.db.save_order(current(rig, edited).model_copy(update={"note": "independent change"}))
    else:
        with rig.db.atomic() as conn:
            conn.execute("UPDATE order_fills SET deal_seq='new' WHERE order_id=?", (edited.id,))

    def state():
        return (current(rig, a), current(rig, b), current(rig, sale), rig.db.list_order_fills(edited.id),
                total_cash(rig), rig.db.get_total_manual_realized_pnl_usd(), rig.db.get_manual_position("SMH"))

    before = state()
    with pytest.raises(ReviewConflict):
        rig.eng.reverse_manual_fill(a.id, expected_revision=before[0].review_revision())
    assert state() == before


@pytest.mark.parametrize("amount", [44, 43, 60])
def test_alert_tolerance_cannot_waive_rebate(tmp_path, monkeypatch, amount):
    db, eng, broker = offline_ledger(tmp_path, monkeypatch, amount=amount)
    db.save_settings(db.get_settings().model_copy(update={"cash_reconcile_tolerance_usd": 60}))
    result = eng.reconcile_positions()["cash"]
    if amount >= 44:
        assert result["fee_rebate_adjusted"] and db.get_pools().broker_cash_usd == amount
        assert json.loads(db.get_kv("tw_fee_rebate_absorbed")) == {DAY: 101 - amount}
    else:
        assert not result.get("fee_rebate_adjusted") and db.get_pools().broker_cash_usd == 101
        assert not db.get_kv("tw_fee_rebate_absorbed")
    assert local_free(eng) == 44


@pytest.mark.parametrize("kind", ["open", "queued", "candidate"])
def test_last_filler_reserve_includes_overflow_on_partial(rig, monkeypatch, kind):
    fees(rig, monthly_fee_cap_usd=1000, buy_cash_buffer_pct=0)
    a = book(rig, order(rig, qty=10, limit=100), 5, 100)
    assert a.booked_fee_usd == .4
    if kind == "candidate":
        pools = rig.db.get_pools()
        pools.broker_cash_usd = 1119.59
        rig.db.save_pools(pools, confirm_balance=True)
        rig.md.set_override("SMH", 100)
        monkeypatch.setattr(rig.eng, "get_market_session", lambda: _frozen_session("rth", DAY))
        req = SpotOrderRequest(symbol="SMH", action="BUY", quantity=6, limit_price=100)
        preview = rig.eng.preview_spot_order(req)
        assert not preview["sufficient_funds"] and preview["max_buyable_shares"] == 5
        assert preview["effective_required_usd"] == 619.20
        monkeypatch.setattr(rig.eng.broker, "place_order", lambda req: pytest.fail("underfunded dispatch"))
        with pytest.raises(ValueError):
            rig.eng._submit_order(BrokerOrderRequest("SMH", "BUY", 6, 100, "LMT", "DAY"))
        pools.broker_cash_usd = 1119.60
        rig.db.save_pools(pools, confirm_balance=True)
        assert rig.eng.preview_spot_order(req)["sufficient_funds"]
        return
    if kind == "open":
        order(rig, qty=6, limit=100, name="b")
    else:
        rig.db.save_compensation_order(QueuedCompensationOrder(
            id="queue", source="spot", symbol="SMH", action="BUY", quantity=6, leg_type="spot",
            original_trigger_price=100, reason="queue"))
    assert rig.eng._get_buy_reservations() == (1119.60, 610 if kind == "queued" else 0, 1100)
    fees(rig, monthly_fee_cap_usd=1600)
    assert rig.eng._get_buy_reservations()[0] == 1100.88
    fees(rig, monthly_fee_cap_usd=1000, overflow_min_fee_usd=0, overflow_fee_rate_pct=.08)
    assert rig.eng._get_buy_reservations()[0] == 1100.88


def test_differing_rates_still_reserve_the_per_order_rounding_cent(rig):
    fees(rig, monthly_fee_cap_usd=500, overflow_min_fee_usd=0)
    order(rig, qty=5, limit=100)
    order(rig, name="b", qty=1, limit=1)
    assert rig.eng._get_buy_reservations()[0] == 501.42


def closing():
    return replace(_frozen_session("rth", DAY), is_closing_auction=True, tw_time_str="13:26 TW")


@pytest.mark.parametrize("side", ["BUY", "SELL"])
def test_closing_auction_blocks_protective_market_only(tw, monkeypatch, side):
    held(tw, monkeypatch, 1000, 0)
    sent = []
    monkeypatch.setattr(tw.eng, "get_market_session", closing)
    monkeypatch.setattr(tw.eng.broker, "place_order", lambda req: sent.append(req) or
                        BrokerOrderResult("lmt", "submitted", None, 0, 0))
    with pytest.raises(ValueError, match="集合競價"):
        tw.eng.place_spot_order(SpotOrderRequest(**spot(action=side, quantity=100, order_type="MKT", limit_price=None)))
    assert not sent and not tw.db.list_orders()
    tw.eng.place_spot_order(SpotOrderRequest(**spot(action=side, quantity=100)))
    assert [(req.order_type, req.tif) for req in sent] == [("LMT", "ROD")]


@pytest.mark.parametrize("phase", ["before", "committed", "pending"])
def test_auction_transition_protects_original_market_split(tw, monkeypatch, phase):
    held(tw, monkeypatch, 1200, 200)
    monkeypatch.setattr(tw.eng, "_tw_protective_limit", lambda *a: 100)
    monkeypatch.setattr(tw.eng.broker, "place_order", lambda req: pytest.fail("auction dispatch"))
    body = SpotOrderRequest(**spot(order_type="MKT", limit_price=None, idempotency_key="auction"))
    if phase == "before":
        monkeypatch.setattr(tw.eng, "_ensure_disposition_sell_reserve", lambda *a: (
            monkeypatch.setattr(tw.eng, "get_market_session", closing) or True, ""))
        with pytest.raises(spot_receipt.OrderConflict):
            tw.eng.place_spot_order(body)
    else:
        save = tw.db.save_compensation_order if phase == "committed" else tw.db.save_order

        def enter_auction(row):
            result = save(row)
            monkeypatch.setattr(tw.eng, "get_market_session", closing)
            return result

        monkeypatch.setattr(tw.db, save.__name__, enter_auction)
        result = tw.eng.place_spot_order(body)
        assert result["compensation"]["quantity"] == 200
        assert result["execution_summary"]["blocked_shares"] == 1000
    assert not tw.db.list_orders() and len(tw.db.list_compensation_orders()) == int(phase != "before")


def preopen():
    return replace(_frozen_session("rth", DAY), is_preopen_auction=True, tw_time_str="08:45 TW",
                   next_rth_exec_tw="明日 08:30")


@pytest.mark.parametrize("source,leg", [("spot", "spot"), ("custom_etf", "custom_etf"), ("bot", "manual_bot"),
                                        ("bot", "tranche")])
@pytest.mark.parametrize("kind,expected", [("MKT", "今日 09:00"), ("LMT", "今日 08:30")])
def test_rollover_uses_target_day_and_eligibility(tw, source, leg, kind, expected):
    item = QueuedCompensationOrder(id="old", source=source, symbol="2330", action="BUY", quantity=100,
                                  leg_type=leg, order_type=kind, original_trigger_price=100,
                                  reason="roll", target_et_date="2026-11-30", scheduled_open_tw="明日 08:30")
    tw.db.save_compensation_order(item)
    tw.eng._roll_comp_forward(item, preopen())
    saved = tw.db.get_compensation_order(item.id)
    assert (saved.target_et_date, saved.scheduled_open_tw) == (DAY, expected)


def test_preopen_new_etf_queue_displays_today(basket, monkeypatch):
    monkeypatch.setattr(basket.eng, "get_market_session", preopen)
    req = TradeCustomETFRequest(action="BUY", budget_usd=201200, queue_for_open=True, tif="ROD")
    result = basket.eng.trade_custom_etf("wave", req, "r23-queue")
    assert result["scheduled_open_tw"] == "今日 08:30"
    assert [(c.target_et_date, c.scheduled_open_tw) for c in basket.db.list_compensation_orders()] == [
        (DAY, "今日 08:30"), (DAY, "今日 08:30")]


@pytest.mark.parametrize("field", ["expected_immediate_quantity", "expected_t1_deferred_quantity"])
@pytest.mark.parametrize("value", ["1000", 1000.0, True])
def test_legacy_split_quantities_are_strict(field, value):
    data = spot(expected_immediate_quantity=1000, expected_t1_deferred_quantity=200,
                expected_target_et_date="2026-12-02")
    data[field] = value
    with pytest.raises(ValidationError) as err:
        SpotOrderRequest(**data)
    assert err.value.errors()[0]["loc"] == (field,)
