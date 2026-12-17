"""Wave R22 parity across SDK observations, SQLite accounting, reservations and receipts."""
import json
from dataclasses import replace
from datetime import datetime, timezone
from decimal import Decimal
from types import SimpleNamespace

import pytest

from backend.brokers.base import BrokerAccountBalance, BrokerDeal, BrokerOrderResult
from backend.brokers.shioaji_common import parse_execution
from backend.engine import etf_execution, spot_receipt, strategy_engine
from backend.engine.calculator import us_fee_timeline
from backend.engine.price_correction import next_fill_fee
from backend.models import AppSettings, SpotOrderRequest, TradeCustomETFRequest
from backend.tests.test_tw_monthly_fee_reconcile import _make_tw_live_engine
from backend.tests.test_wave18_parity import order, rig, seed, total_cash
from backend.tests.test_wave19_parity import basket, current, enqueue, held, spot, tw
from backend.tests.test_wave20_parity import DAY, install_poll, sdk, set_fees
from backend.tests.test_wave21_parity import book


@pytest.mark.parametrize("wire,us,expected", [
    (1_700_000_000, True, 1_700_000_000_000),
    ("1700000000123", True, 1_700_000_000_123),
    (1_700_000_000_123_456, False, 1_700_000_000_123),
    ("1700000000123999999", True, 1_700_000_000_123),
    ("2023-11-14T22:13:20.123999999Z", True, 1_700_000_000_123),
    ("2023-11-14T17:13:20.123-0500", True, 1_700_000_000_123),
    ("2023-11-15 06:13:20,123", False, 1_700_000_000_123),
    ("2023-11-14T22:13:20", True, None),
    (True, True, None), (0, False, None), (4_102_444_801, True, None),
    (1_700_000_000.0, True, None), ("bad", False, None),
])
def test_r20_01_deal_wire_time_and_lot_conversion(wire, us, expected):
    status = SimpleNamespace(status="Filled", deals=[dict(seqno=0, quantity=1, price="10.125", ts=wire)])
    unit = 1 if us else 1000
    u = parse_execution(status, order_id="1", symbol="SMH" if us else "2330",
                        action="BUY", quantity=unit, limit=11, us=us, multiplier=unit)
    assert u.deals == (BrokerDeal(Decimal(unit), Decimal("10.125"), "0", expected, 0),)


def test_r20_01_sdk_sorts_backfill_and_retains_first_index(rig):
    a = order(rig, qty=3, limit=101)
    ts = 1_700_000_000_123
    u = sdk(a, [dict(seq=10, quantity=1, price=100, ts=ts),
                dict(seq=2, quantity=1, price=None),
                dict(seqno=2, quantity=1, price=101, ts=ts),
                dict(seq=11, quantity=1, price=99, ts=ts - 1)], qty=3, state="Filled")
    assert [(d.seq, d.orig_idx, d.ts_utc_ms) for d in u.deals] == [
        ("11", 3, ts - 1), ("2", 1, ts), ("10", 0, ts)]
    assert u.filled_qty == 3 and u.exact_cum_gross == 300


def fees(rig, **changes):
    rates = dict(monthly_fee_cap_usd=500, fee_rate_pct=.08, overflow_fee_rate_pct=1,
                 overflow_min_fee_usd=10, taf_fee_per_share_usd=0, sec_fee_rate_per_million=0)
    rig.db.save_settings(rig.db.get_settings().model_copy(update={**rates, **changes}))


def deal(seq, *, time=None, qty=5, price=100):
    return dict(seq=seq, quantity=qty, price=price, ts=time or f"{DAY}T15:00:0{seq}.123Z")


def observe(row, *deals, state=None):
    n = sum(d["quantity"] for d in deals)
    return sdk(row, list(deals), qty=n, state=state or ("Filled" if n == row.quantity else "PartFilled"))


@pytest.fixture
def poll(rig, monkeypatch):
    reports = {}
    install_poll(rig, monkeypatch, lambda ids, **kwargs: reports.copy())
    monkeypatch.setattr(rig.eng, "_is_paper_broker", lambda: False)
    monkeypatch.setattr(rig.eng, "_order_session_closed", lambda o: False)
    fees(rig)

    def sync(*updates):
        reports.clear()
        reports.update((u.broker_order_id, u) for u in updates)
        return rig.eng.sync_broker_orders(run_background=False)
    return sync


def slices(rig, row):
    return [r["fee_usd"] for r in rig.db.list_order_fills(row.id)]


@pytest.mark.parametrize("mode", ["together", "separate", "late", "missing_then_late"])
def test_r20_01_interleaved_fees_cash_and_basis_are_poll_independent(rig, poll, mode):
    b = order(rig, name="b", qty=5, limit=100)
    a = order(rig, qty=10, limit=100)
    first, middle, last = deal(1), deal(2), deal(3)
    ua, ub = observe(a, last, first), observe(b, middle)
    cash = total_cash(rig)
    if mode == "together":
        events = poll(ub, ua)
        assert [(e["order"]["id"], e["order"]["filled_quantity"]) for e in events if "delta_qty" in e] == [
            (a.id, 5), (b.id, 5), (a.id, 10)]
    elif mode == "separate":
        poll(observe(a, first))
        poll(ub)
        poll(ua)
    else:
        if mode == "missing_then_late":
            poll(observe(a, first, dict(last, ts=None)), ub)
            assert current(rig, a).status == "needs_review"
            assert not rig.db.list_order_fills(a.id)
            poll(observe(a, first, dict(last, ts=None)))  # The lock survives a single-order poll.
            assert not rig.db.list_order_fills(a.id)
        else:
            poll(ub)
        assert current(rig, b).booked_fee_usd == .40
        poll(ua)
    poll(ub, ua)  # Duplicate cumulative reports must be harmless.
    assert [current(rig, row).booked_fee_usd for row in (a, b)] == [10, 10]
    assert slices(rig, a) == [.4, 9.6] and slices(rig, b) == [10]
    assert total_cash(rig) == round(cash - 1520, 2)
    assert rig.db.get_manual_position("SMH").total_cost_basis == 1520
    rows = rig.db.us_fee_rows({DAY[:7]})
    assert [r["order_id"] for r in rows] == [a.id, b.id, a.id]
    assert [datetime.fromisoformat(r["created_at"]) for r in rows] == [
        datetime.fromisoformat(d["ts"].replace("Z", "+00:00")) for d in (first, middle, last)]


@pytest.mark.parametrize("late", [False, True])
def test_r20_01_equal_timestamp_numeric_sequences_and_cancelled_remainder(rig, poll, late):
    a = order(rig, qty=12, limit=110, name="z")
    b = order(rig, qty=5, limit=100, name="b")
    ts = f"{DAY}T15:01:02Z"
    ua = sdk(a, [deal(20, time=ts, price=110), deal(2, time=ts)], qty=10, state="Cancelled", cancel_quantity=2)
    ub = observe(b, deal(10, time=ts))
    if late:
        poll(ub)
        poll(ua)
    else:
        poll(ub, ua)
    final = current(rig, a)
    assert (final.status, final.filled_quantity, final.fill_price) == ("cancelled", 10, 105)
    assert [r["fill_price"] for r in rig.db.list_order_fills(a.id)] == [100, 110]
    assert [r["order_id"] for r in rig.db.us_fee_rows({DAY[:7]})] == [a.id, b.id, a.id]
    assert slices(rig, a) == [.4, 9.6] and slices(rig, b) == [10]


@pytest.mark.parametrize("kind", ["missing", "zero", "straddles", "aggregate"])
def test_r20_01_two_unorderable_advances_stay_reserved_until_proven(rig, poll, kind):
    a = order(rig, qty=10, limit=100)
    b = order(rig, name="b", qty=5, limit=100)
    poll(observe(a, deal(1)))
    cash = total_cash(rig)
    if kind == "straddles":
        ua = observe(a, deal(3, qty=10))
    elif kind == "aggregate":
        ua = sdk(a, [], qty=10, state="Filled", avg_price=100)
    else:
        ua = observe(a, deal(1), dict(deal(3), ts=0 if kind == "zero" else None))
    poll(ua, observe(b, dict(deal(2), ts=None)))
    assert all(current(rig, row).status == "needs_review" for row in (a, b))
    assert total_cash(rig) == cash and not slices(rig, b) and slices(rig, a) == [.4]
    poll(observe(a, deal(1), deal(3)), observe(b, deal(2)))
    assert current(rig, a).status == current(rig, b).status == "filled"
    assert slices(rig, a) == [.4, 9.6] and slices(rig, b) == [10]


@pytest.mark.parametrize("kind", ["paper", "no_cap", "one_rate", "only_one_advances"])
def test_r20_01_untimed_reports_that_do_not_need_ordering(rig, poll, monkeypatch, kind):
    a = order(rig, qty=5, limit=100)
    b = order(rig, name="b", qty=5, limit=100)
    if kind == "paper":
        monkeypatch.setattr(rig.eng, "_is_paper_broker", lambda: True)
    elif kind == "no_cap":
        fees(rig, monthly_fee_cap_usd=0)
    elif kind == "one_rate":
        fees(rig, fee_rate_pct=1, overflow_min_fee_usd=0)
    ub = observe(b, dict(deal(2), ts=None))
    if kind == "only_one_advances":
        poll(ub)
    poll(observe(a, dict(deal(1), ts=None)), ub)
    assert current(rig, a).status == current(rig, b).status == "filled"


def test_r20_01_operator_can_confirm_untimed_fill_and_fee(rig, poll):
    fees(rig, fee_rate_pct=1, overflow_fee_rate_pct=1, overflow_min_fee_usd=10)
    a = order(rig, qty=5, limit=100)
    b = order(rig, name="b", qty=5, limit=100)
    poll(observe(a, dict(deal(1), ts=None)), observe(b, dict(deal(2), ts=None)))
    locked = current(rig, a)
    assert locked.status == "needs_review"
    rig.eng.resolve_review_order(a.id, "mark_filled", fill_price=100, fee_usd=5,
                                 expected_revision=locked.review_revision(), idempotency_key="r22-operator")
    assert current(rig, a).status == "filled" and slices(rig, a) == [5]
    assert not rig.db.get_kv("evidence_pending:" + a.id)
    assert current(rig, b).status == "needs_review" and not slices(rig, b)


def test_r20_01_callback_during_poll_does_not_create_a_second_advance(rig, poll, monkeypatch):
    a = order(rig, qty=5, limit=100)
    b = order(rig, name="b", qty=5, limit=100)
    ua, ub = (observe(row, dict(deal(1), ts=None)) for row in (a, b))

    def concurrent(ids, **kwargs):
        rig.eng._handle_broker_order_callback(ua)
        return {a.broker_order_id: ua, b.broker_order_id: ub}

    monkeypatch.setattr(rig.eng.broker, "sync_open_orders", concurrent)
    rig.eng.sync_broker_orders(run_background=False)
    assert slices(rig, a) == [.4] and slices(rig, b) == [10]


def test_r20_01_invalid_identity_cannot_block_healthy_order_or_book_a_prefix(rig, poll):
    a = order(rig, qty=10, limit=100)
    b = order(rig, name="b", qty=5, limit=100)
    poll(replace(observe(a, deal(1), deal(3)), symbol="QQQ"), observe(b, dict(deal(2), ts=None)))
    assert current(rig, a).status == "needs_review" and not slices(rig, a)
    assert slices(rig, b) == [.4]


def test_r20_02_equal_total_reallocation_replays_sale_basis_realized_and_skim(rig):
    fees(rig, monthly_fee_cap_usd=1000)
    seed(rig, "bot", shares=0, cost=0)
    source = book(rig, order(rig, qty=10, limit=100), 10, 100)
    b = book(rig, order(rig, name="b", owner="bot", qty=10, limit=100), 5, 100)
    sell = book(rig, order(rig, "SELL", name="sale", owner="bot", qty=2, limit=120), 2, 120)
    b = book(rig, b, 10, 100)
    assert b.booked_fee_usd == 10 and slices(rig, b) == [10, 0]
    before = rig.db.get_bot("bot")
    assert (before.total_cost_basis, before.realized_profit_usd, before.skimmed_profit_usd) == (806, 26, 13)
    cash = total_cash(rig)
    rig.eng._apply_tentative_price_correction(source, 50)
    assert current(rig, b).booked_fee_usd == 10 and slices(rig, b) == [.4, 9.6]
    after = rig.db.get_bot("bot")
    assert (after.total_cost_basis, after.realized_profit_usd, after.skimmed_profit_usd) == (809.84, 29.84, 14.92)
    assert current(rig, sell).booked_realized_profit_usd == 29.84
    assert current(rig, sell).booked_skimmed_profit_usd == 14.92
    assert rig.db.get_pools().skimmed_cash_pool_usd == 14.92
    assert total_cash(rig) == round(cash + 500.4, 2)


def test_r20_03_reversal_preserves_snapshot_after_rate_change(rig):
    fees(rig, monthly_fee_cap_usd=50000)
    a = book(rig, order(rig, qty=10, limit=100), 5, 100)
    a.status = "needs_review"
    rig.db.save_order(a)
    before = rig.db.list_order_fills(a.id)
    cash = total_cash(rig)
    result = rig.eng.resolve_review_order(a.id, "mark_filled", fill_price=100, idempotency_key="r22-reverse",
                                          expected_revision=a.review_revision())
    fees(rig, monthly_fee_cap_usd=50000, fee_rate_pct=2)
    rig.eng.reverse_manual_fill(a.id, expected_revision=result["order"]["review_revision"])
    restored = current(rig, a)
    assert restored.filled_quantity == 5 and restored.booked_fee_usd == .4
    assert rig.db.list_order_fills(a.id) == before
    assert total_cash(rig) == cash and rig.db.get_manual_position("SMH").total_cost_basis == 500.4


def bank(amount, **kwargs):
    return BrokerAccountBalance(currency="TWD", available_cash_usd=amount, total_cash_usd=amount, **kwargs)


def offline_ledger(tmp_path, monkeypatch, amount=44, *, day=4):
    db, eng, broker = _make_tw_live_engine(tmp_path, bank(amount))
    db.save_settings(db.get_settings().model_copy(update=dict(strict_live_balance_check=False, buy_cash_buffer_pct=0)))
    pools = db.get_pools()
    pools.broker_cash_usd = 101
    db.save_pools(pools, confirm_balance=True)
    db.require_new_order_fill("buy", "buy", "2330", "BUY", 500, 500, 100, 50000, 14, DAY + "T02:00:00+00:00")
    monkeypatch.setattr(eng, "_now_utc", lambda: datetime(2026, 12, day, 4, tzinfo=timezone.utc))
    monkeypatch.setattr(eng, "_get_live_broker_balance_cached", lambda **kw: (None, "unavailable"))
    return db, eng, broker


def local_free(engine):
    gate = engine._evaluate_buy_cash_gate(45, notify_on_block=False)
    assert gate["balance_source"] == "local_only"
    return gate["effective_free_cash_usd"]


@pytest.mark.parametrize("past", [datetime(2026, 12, 4, 3, tzinfo=timezone.utc),
                                   datetime(2027, 1, 15, 3, tzinfo=timezone.utc)])
def test_r20_04_outage_restart_and_exact_shortfall(tmp_path, monkeypatch, past):
    db, eng, broker = offline_ledger(tmp_path, monkeypatch)
    assert local_free(eng) == 44
    db = type(db)(tmp_path / "grid_trader.db", fixed_mode="shioaji_tw_live")
    eng = type(eng)(db, eng.market_data, auto_connect=False)
    eng.broker = broker
    monkeypatch.setattr(eng, "_now_utc", lambda: past)
    monkeypatch.setattr(eng, "_get_live_broker_balance_cached", lambda **kw: (None, "unavailable"))
    assert local_free(eng) == 44
    broker._balance = bank(43)  # Past dates have no extra rounding dollar.
    assert eng.reconcile_positions()["cash"]["status"] == "mismatch"
    assert db.get_pools().broker_cash_usd == 101
    broker._balance = bank(44)
    rec = eng.reconcile_positions()
    assert rec["status"] == "matched" and rec["cash"]["fee_rebate_adjusted"]
    assert rec["cash"]["status"] == "synced" and db.get_pools().broker_cash_usd == 44
    assert json.loads(db.get_kv("tw_fee_rebate_absorbed")) == {DAY: 57}
    assert local_free(eng) == 44 and eng.reconcile_positions()["cash"]["status"] == "matched"
    broker._balance = bank(40)
    assert eng.reconcile_positions()["cash"]["status"] == "mismatch"


def test_r20_04_verified_match_closes_only_strictly_past_dates(tmp_path, monkeypatch):
    db, eng, broker = offline_ledger(tmp_path, monkeypatch, amount=101)
    db.set_kv("tw_fee_rebate_absorbed", json.dumps({"2026-10-01": 7, DAY: 12}))
    assert local_free(eng) == 56
    broker._balance = bank(101, settlement_verified=False)
    assert eng.reconcile_positions()["cash"]["status"] == "unverified"
    assert local_free(eng) == 56
    broker._balance = bank(101)
    broker._balance.settlement_fallback = True
    eng.reconcile_positions()
    assert local_free(eng) == 56
    # A fill on Wednesday settles today (Friday). Its recorded payable is included in the bank.
    db.require_new_order_fill("today", "today", "2330", "BUY", 250, 250, 100, 25000, 7,
                              "2026-12-02T02:00:00+00:00")
    broker._balance = bank(25108)
    # Before the T+0 bank debit, neither today's nor yesterday's gap has been verified.
    monkeypatch.setattr(eng, "_now_utc", lambda: datetime(2026, 12, 4, 1, tzinfo=timezone.utc))
    assert eng.reconcile_positions()["cash"]["status"] == "matched"
    assert json.loads(db.get_kv("tw_fee_rebate_absorbed"))[DAY] == 12
    db.set_kv("tw_t0_confirmed_dates", json.dumps(["2026-12-04"]))
    broker._balance = bank(101)
    monkeypatch.setattr(eng, "_now_utc", lambda: datetime(2026, 12, 4, 4, tzinfo=timezone.utc))
    assert eng.reconcile_positions()["cash"]["status"] == "matched"
    assert json.loads(db.get_kv("tw_fee_rebate_absorbed")) == {"2026-10-01": 7, DAY: 57}
    assert db.get_pools().broker_cash_usd == 101 and local_free(eng) == 73
    monkeypatch.setattr(eng, "_now_utc", lambda: datetime(2026, 12, 5, 1, tzinfo=timezone.utc))
    assert eng.reconcile_positions()["cash"]["status"] == "matched"
    assert local_free(eng) == 101


@pytest.mark.parametrize("amounts,expected", [
    ([100, 200], [0, .01]), ([90, 110, 95], [0, .01, 0]), ([100, 100], [.01, 0]),
])
@pytest.mark.parametrize("side", ["BUY", "SELL"])
def test_r20_07_zero_rate_commission_matches_chunk_notional(amounts, expected, side):
    s = AppSettings(fee_rate_pct=0, overflow_fee_rate_pct=0, overflow_min_fee_usd=0,
                    taf_fee_per_share_usd=0, sec_fee_rate_per_million=0)
    rows = [dict(id=str(i), order_id="a", created_at=DAY, action=side, delta_qty=1, notional_usd=g)
            for i, g in enumerate(amounts)]
    total, parts = us_fee_timeline(rows, s)["a"]
    assert total == .01 and list(parts.values()) == expected
    if side == "SELL":
        s.taf_fee_per_share_usd = .001
        total, parts = us_fee_timeline(rows, s)["a"]
        assert total == .02 and parts["0"] == .02


def test_r20_07_new_larger_execution_moves_the_minimum_in_sqlite(rig):
    fees(rig, fee_rate_pct=0, overflow_fee_rate_pct=0, overflow_min_fee_usd=0)
    a = book(rig, order(rig, qty=3, limit=100), 1, 100)
    assert slices(rig, a) == [.01]
    a = book(rig, a, 3, 100)
    assert slices(rig, a) == [0, .01]
    assert a.booked_fee_usd == .01 and rig.db.get_manual_position("SMH").total_cost_basis == 300.01


@pytest.mark.parametrize("side", ["BUY", "SELL"])
def test_r20_08_preserve_promotional_prefix_when_quoting_remainder(rig, side):
    fees(rig, monthly_fee_cap_usd=1000, overflow_min_fee_usd=0)
    if side == "SELL":
        seed(rig, "spot", shares=10, cost=900)
    a = book(rig, order(rig, side, qty=10, limit=100), 5, 100)
    assert a.booked_fee_usd == .4
    assert next_fill_fee(rig.eng, a, 5, 100, 500) == .4
    assert next_fill_fee(rig.eng, a, 5, 100, 500, extra_monthly_vol=500) == 5
    book(rig, order(rig, name="b", qty=5, limit=100), 5, 100)
    assert spot_receipt.estimated_remaining(rig.eng, a) == (505 if side == "BUY" else 495)
    if side == "BUY":
        assert rig.eng._get_buy_reservations() == (505, 0, 500)
    assert book(rig, a, 10, 100).booked_fee_usd == 5.40


def test_r20_08_already_paid_overflow_minimum_is_not_reserved_again(rig):
    fees(rig, monthly_fee_cap_usd=0)
    a = book(rig, order(rig, qty=10, limit=100), 5, 100)
    assert a.booked_fee_usd == 10
    assert spot_receipt.estimated_remaining(rig.eng, a) == 500
    assert rig.eng._get_buy_reservations() == (500, 0, 500)
    assert book(rig, a, 10, 100).booked_fee_usd == 10


def test_r20_08_imported_partial_retains_minimum_without_materializing_fills(rig):
    fees(rig, monthly_fee_cap_usd=0)
    row = order(rig, qty=10, limit=100, status="partially_filled")
    row.filled_quantity, row.notional_usd, row.booked_fee_usd = 5, 500, 10
    row.legacy_without_fills = True
    rig.db.save_order(row)
    assert spot_receipt.estimated_remaining(rig.eng, row) == 500
    assert rig.eng._get_buy_reservations() == (500, 0, 500)
    assert not rig.db.list_order_fills(row.id)


def test_r20_08_prior_month_promo_and_current_month_extra_volume(rig, poll, monkeypatch):
    fees(rig, overflow_min_fee_usd=0)
    a = order(rig, qty=10, limit=100)
    poll(observe(a, deal(1)))
    monkeypatch.setattr(rig.eng, "_now_utc", lambda: datetime(2027, 1, 1, tzinfo=timezone.utc))
    a = current(rig, a)
    assert next_fill_fee(rig.eng, a, 5, 100, 500) == .4
    assert rig.eng._remaining_us_buy_reserve(a, extra_monthly_vol=500) == 505


@pytest.mark.parametrize("us_rate", [0, 5])
def test_r20_09_tw_initial_principal_sizing_and_statutory_trim(basket, us_rate):
    set_fees(basket, fee_rate_pct=us_rate)
    req = TradeCustomETFRequest(action="BUY", budget_usd=100142, slippage_limit_pct=0, tif="ROD")
    plan = basket.eng.preview_custom_etf_trade("wave", req)
    assert [leg["planned_shares"] for leg in plan["legs"]] == [500, 500]
    assert plan["buy_cash_reserve_usd"] == 100142
    trimmed = basket.eng.preview_custom_etf_trade("wave", req.model_copy(update=dict(budget_usd=100141)))
    assert sum(leg["planned_shares"] for leg in trimmed["legs"]) == 999
    assert trimmed["buy_cash_reserve_usd"] <= 100141


@pytest.mark.parametrize("tif", ["IOC", "FOK"])
def test_r20_10_immediate_buy_sizing_searches_only_board_lots(basket, tif):
    set_fees(basket)
    item = enqueue(basket, 2000, budget=100142)
    item.tif = tif
    item.budget_cap_usd = 100142
    basket.db.save_compensation_order(item)
    assert etf_execution.affordable(basket.eng, item, 100, 0) == 1000
    assert basket.eng._calc_max_buyable_shares(100, 199999, symbol=item.symbol, tif=tif) == 1000
    assert basket.eng._calc_max_buyable_shares(100, 100141, symbol=item.symbol, tif=tif) == 0
    item.budget_cap_usd = 100141
    assert etf_execution.affordable(basket.eng, item, 100, 0) == 0
    item.budget_cap_usd = 100142
    item.slippage_limit_pct = 0
    basket.db.save_compensation_order(item)
    basket.flush()
    assert [(c.quantity, c.tif) for c in basket.calls] == [(1000, tif)]


@pytest.mark.parametrize("tif", ["IOC", "FOK"])
def test_r20_10_basket_trim_keeps_board_lot_step(basket, tif):
    set_fees(basket)
    req = TradeCustomETFRequest(action="BUY", budget_usd=200284, slippage_limit_pct=0, tif=tif)
    plan = basket.eng.preview_custom_etf_trade("wave", req)
    assert [leg["planned_shares"] for leg in plan["legs"]] == [1000, 1000]
    trimmed = basket.eng.preview_custom_etf_trade("wave", req.model_copy(update=dict(budget_usd=200283)))
    assert sorted(leg["planned_shares"] for leg in trimmed["legs"]) == [0, 1000]


@pytest.mark.parametrize("state", ["confirmed", "post_snapshot", "needs_review"])
def test_r20_12_open_partial_buy_overlap_in_both_bank_bounds(tw, monkeypatch, state):
    set_fees(tw)
    pools = tw.db.get_pools()
    pools.broker_cash_usd = 50115
    tw.db.save_pools(pools, confirm_balance=True)
    a = order(tw, qty=500, limit=100)
    a.symbol, a.submitted_et_date = "2330", DAY
    tw.db.save_order(a)
    now = datetime(2026, 12, 1, 3, tzinfo=timezone.utc)
    monkeypatch.setattr(strategy_engine, "utc_now_iso", now.isoformat)
    monkeypatch.setattr(tw.eng, "_now_utc", lambda: now)
    a = book(tw, a, 250, 100)
    assert a.booked_fee_usd == 7
    monkeypatch.setattr(tw.eng, "_is_paper_broker", lambda: False)
    monkeypatch.setattr(tw.eng, "_uses_simulated_cash", lambda: False)
    if state == "post_snapshot":
        tw.eng._post_bal_snap_buy_orders[a.id] = {"closed_pending_drop": False}
    elif state == "needs_review":
        a.status = "needs_review"
        tw.db.save_order(a)
    all_res, unconfirmed, _ = tw.eng._get_buy_reservations()
    assert all_res == 25064 and unconfirmed == (0 if state == "confirmed" else 25064)
    balance = bank(50115)
    monkeypatch.setattr(tw.eng, "_get_live_broker_balance_cached", lambda **kw: (balance, "live"))
    gate = tw.eng._evaluate_buy_cash_gate(44, notify_on_block=False)
    assert gate["allowed"] and gate["effective_free_cash_usd"] == 44
    assert not tw.eng._evaluate_buy_cash_gate(45, notify_on_block=False)["allowed"]
    assert tw.eng._get_buy_reservations()[0] == 25064


@pytest.mark.parametrize("state", ["submitted", "unknown"])
def test_r20_18_market_sell_unpriced_placement_and_replay(tw, monkeypatch, state):
    held(tw, monkeypatch, 1000, 0)
    requests = []

    def place(request):
        requests.append(request)
        return BrokerOrderResult("mkt", state, None, 0, 0)

    monkeypatch.setattr(tw.eng.broker, "place_order", place)
    req = SpotOrderRequest(**spot(quantity=1000, order_type="MKT", limit_price=None, idempotency_key="r22-mkt"))
    first = tw.eng.place_spot_order(req)
    replay = tw.eng.place_spot_order(req)
    assert len(requests) == 1 and requests[0].order_type == "MKT"
    for result in (first, replay):
        assert "fees" not in result
        assert not result["order"]["limit_price"] and not result["order"]["fill_price"]
        assert result["order"]["notional_usd"] == result["order"]["fee_usd"] == 0
        summary = result["execution_summary"]
        assert summary["estimate_unavailable"] is True and summary["estimated_remaining_settlement_usd"] == 0
        assert summary.get("unknown_shares", 0) == (1000 if state == "unknown" else 0)
        assert summary["remaining_quantity"] == (1000 if state == "submitted" else 0)


def test_r20_18_priced_single_leg_preserves_the_fee_breakdown(tw, monkeypatch):
    held(tw, monkeypatch, 1000, 0)
    monkeypatch.setattr(tw.eng.broker, "place_order", lambda req: BrokerOrderResult("lmt", "submitted", None, 0, 0))
    result = tw.eng.place_spot_order(SpotOrderRequest(**spot(quantity=1000)))
    assert "execution_summary" not in result
    assert result["fees"]["action"] == "SELL" and result["fees"]["gross_order_value_usd"] == 100000


@pytest.mark.parametrize("state", ["cancel_pending", "pending_submit", "needs_review", "partially_filled"])
def test_r20_18_summary_marks_unpriced_live_sales_only(rig, state):
    row = order(rig, "SELL", qty=2, limit=0)
    row.status, row.order_type = state, "MKT"
    result = spot_receipt.summarize(rig.eng, [row], 2)
    assert result["execution_summary"]["estimate_unavailable"] is True
    row.fill_price = 100
    assert "estimate_unavailable" not in spot_receipt.summarize(rig.eng, [row], 2, force_summary=True)["execution_summary"]
    row.fill_price, row.status = None, "cancelled"
    assert "execution_summary" not in spot_receipt.summarize(rig.eng, [row], 2)
