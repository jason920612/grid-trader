"""R22 regressions through SDK parsing, SQLite settlement, reversal and TW dispatch."""
import json

import pytest
from pydantic import ValidationError

from backend.brokers.base import BrokerOrderRequest
from backend.engine import strategy_engine
from backend.engine.calculator import cents
from backend.engine.order_review import ReviewConflict
from backend.models import QueuedCompensationOrder, SpotOrderRequest, TradeCustomETFRequest
from backend.tests.test_custom_etf import _frozen_session
from backend.tests.test_wave18_parity import order, position, report, rig, seed, total_cash
from backend.tests.test_wave19_parity import basket, current, enqueue, spot, tw
from backend.tests.test_wave20_parity import DAY, sdk
from backend.tests.test_wave21_parity import book
from backend.tests.test_wave22_parity import deal, fees, observe, offline_ledger, poll, slices
from backend.tests.test_wave23_parity import preopen, unbind


STAMP = DAY + "T15:00:01.123Z"


def other_symbol(rig, row):
    row.symbol = "QQQ"
    return rig.db.save_order(row)


def settle(rig, row, seq, price):
    update = observe(row, deal(seq, qty=row.quantity, price=price))
    return rig.eng._process_single_order_update(update, manual_fee_override=0)


@pytest.mark.parametrize("late", [True, False])
def test_sdk_mixed_prices_missing_sequence_preserves_960(rig, poll, late):
    a = order(rig, qty=5, limit=102)
    b = order(rig, name="b", qty=6, limit=100)
    early = observe(a, deal("2", qty=3, price=102, time=STAMP), deal(None, qty=2, price=97, time=STAMP))
    later = observe(b, deal("10", qty=6, time=STAMP))
    assert [(d.seq, d.quantity, d.price) for d in early.deals] == [("", 2, 97), ("2", 3, 102)]
    assert early.exact_cum_gross == 500
    cash = total_cash(rig)
    if late:
        poll(later)
        poll(early)
    else:
        poll(later, early)
    poll(early, later)
    assert [r["deal_seq"] for r in rig.db.us_fee_rows({DAY[:7]})] == [None, "2", "10"]
    assert [r["notional_usd"] for r in rig.db.list_order_fills(a.id)] == [194, 306]
    assert current(rig, a).booked_fee_usd == .40 and slices(rig, b) == [10]
    assert cents(20, -.40, -10) == 9.60
    assert total_cash(rig) == cents(cash, -1110.40)
    assert position(rig, "spot").total_cost_basis == 1110.40


def test_sdk_arbitrary_ascii_sequence_order(rig):
    keys = [None, "0", "02", "2", "10", "9" * 5000, "1" + "0" * 5000, "Z", "２"]
    row = order(rig, qty=len(keys), limit=100)
    u = observe(row, *(deal(seq, qty=1, time=STAMP) for seq in reversed(keys)))
    assert [d.seq or None for d in u.deals] == keys


@pytest.mark.parametrize("case", ["missing", "all_missing", "conflict", "anonymous"])
def test_single_sdk_poll_cannot_invent_execution_time(rig, poll, case):
    row = order(rig, qty=5, limit=102)
    first = deal(None, qty=2, price=97, time=STAMP)
    last = dict(deal("2", qty=3, price=102), ts=None)
    if case == "all_missing":
        first["ts"] = None
    if case == "conflict":
        first = deal(1, qty=5)
        last = dict(first, ts=deal(2)["ts"])
    if case == "anonymous":
        first, last = dict(deal(1), seq=None, ts=None), None
    u = sdk(row, [first, last] if last else [first], qty=5, state="Filled")
    cash = total_cash(rig)
    poll(u)
    assert current(rig, row).status == "needs_review"
    assert not slices(rig, row) and total_cash(rig) == cash


@pytest.mark.parametrize("append", [False, True])
def test_tentative_deals_restore_999_intermediate_fee(rig, poll, monkeypatch, append):
    fees(rig, monthly_fee_cap_usd=100)
    a = order(rig, qty=3 if append else 2, limit=110)
    b = other_symbol(rig, order(rig, name="b", qty=1, limit=10))
    cash = total_cash(rig)
    for qty in (1, 2):
        monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: DAY + f"T15:00:0{2 * qty - 1}+00:00")
        report(rig, a, qty, 100, tentative=True)
    poll(observe(b, deal(2, qty=1, price=10)))
    assert slices(rig, b) == [10]
    confirmed = [deal(3, qty=1, price=110), deal(1, qty=1, price=90)]
    if append:
        confirmed.append(deal(6, qty=1, price=100))
    poll(observe(a, *confirmed))
    fills = rig.db.list_order_fills(a.id)
    assert [r["notional_usd"] for r in fills] == [90, 110] + ([100] if append else [])
    assert [r["fill_price"] for r in fills] == [r["notional_usd"] for r in fills]
    assert [r["deal_seq"] for r in fills] == ["1", "3"] + (["6"] if append else [])
    assert fills[0]["created_at"] == DAY + "T15:00:01.123000+00:00"
    assert slices(rig, b) == [.01] and cents(10, -slices(rig, b)[0]) == 9.99
    assert slices(rig, a) == [.07, 9.93] + ([0] if append else [])
    assert total_cash(rig) == cents(cash, -220.01, -100 if append else 0)
    poll(observe(a, *confirmed))
    assert rig.db.list_order_fills(a.id) == fills


@pytest.mark.parametrize("owner", ["spot", "bot", "etf", "basket"])
def test_tentative_deals_replay_intervening_sale_and_five_dollar_delta(rig, owner, monkeypatch):
    seed(rig, owner, shares=1, cost=100)
    a = order(rig, qty=2, limit=110, owner=owner)
    sale = order(rig, "SELL", qty=1, limit=130, name="sale", owner=owner)
    for seq in [1, 2, 3]:
        monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: DAY + f"T15:00:0{seq}+00:00")
        if seq == 2:
            report(rig, sale, 1, 130)
        else:
            report(rig, a, 1 if seq == 1 else 2, 100, tentative=True)
    assert current(rig, sale).booked_realized_profit_usd == 30
    u = observe(a, deal(3, qty=1, price=110), deal(1, qty=1, price=90))
    rig.eng._process_single_order_update(u, manual_fee_override=0)
    held = position(rig, owner)
    assert (held.pure_cost, held.total_cost_basis) == (205, 205)
    assert current(rig, sale).booked_realized_profit_usd == 35


@pytest.mark.parametrize("owner", ["bot", "etf", "basket"])
@pytest.mark.parametrize("opening", [False, True])
def test_late_buy_replays_nonspot_even_at_zero_fee(rig, owner, opening):
    seed(rig, owner, shares=10 if opening else 0, cost=1000 if opening else 0)
    if not opening:
        settle(rig, order(rig, qty=10, limit=100, owner=owner), 1, 100)
    sale = order(rig, "SELL", name="sale", qty=5, limit=130, owner=owner)
    late = order(rig, name="late", qty=10, limit=120, owner=owner)
    settle(rig, sale, 3, 130)
    assert current(rig, sale).booked_realized_profit_usd == 150
    cash = total_cash(rig)
    settle(rig, late, 2, 120)
    settle(rig, late, 2, 120)
    held = position(rig, owner)
    assert (held.pure_cost, held.total_cost_basis, held.avg_cost) == (1650, 1650, 110)
    assert (held.total_shares if owner == "bot" else held.shares) == 15
    assert current(rig, sale).booked_realized_profit_usd == 100
    assert total_cash(rig) == cents(cash, -1200)
    if owner == "etf":
        assert held.realized_pnl_usd == rig.db.get_custom_etf("etf").realized_pnl_usd == 100
    else:
        bot = rig.db.get_bot(owner)
        assert (bot.total_cost_basis, bot.realized_profit_usd, bot.skimmed_profit_usd) == (1650, 100, 50)
        assert rig.db.get_pools().skimmed_cash_pool_usd == current(rig, sale).booked_skimmed_profit_usd == 50
    assert cents(*(r.realized_profit_usd for r in rig.db.list_ledger())) == 100


def test_default_cycle_roll_never_reassigns_older_buy(rig):
    seed(rig, "bot", 0, 0)
    bot = rig.db.get_bot("bot")
    bot.auto_reset_cycle = type(bot).model_fields["auto_reset_cycle"].default
    assert bot.auto_reset_cycle
    rig.db.save_bot(bot)
    settle(rig, order(rig, qty=10, limit=100, owner="bot"), 1, 100)
    late = order(rig, name="late", qty=10, limit=120, owner="bot")
    settle(rig, order(rig, "SELL", name="sale", qty=10, limit=130, owner="bot"), 3, 130)
    rolled, pools = rig.db.get_bot("bot"), rig.db.get_pools()
    assert rolled.cycle_count == 2
    settle(rig, late, 2, 120)
    assert current(rig, late).status == "needs_review" and current(rig, late).cycle_count == 1
    assert not slices(rig, late) and rig.db.get_pools() == pools and rig.db.get_bot("bot") == rolled


@pytest.mark.parametrize("rate,initial,final", [(1, 4.91, 5), (2, 9.81, 10)])
@pytest.mark.parametrize("existing", [False, True])
def test_reversal_uses_booked_rates_across_restart(rig, tmp_path, rate, initial, final, existing):
    fees(rig, monthly_fee_cap_usd=1000, overflow_min_fee_usd=0, taf_max_fee_usd=7.23)
    cash = total_cash(rig)
    a = book(rig, order(rig, qty=10, limit=100), 10, 100)
    a.tentative_fill_price = True
    rig.db.save_order(a)
    b = other_symbol(rig, order(rig, name="b", qty=5, limit=100))
    if existing:
        book(rig, b, 5, 100)
    marked = rig.eng.resolve_review_order(a.id, "mark_filled", fill_price=99)
    snap = json.loads(current(rig, a).manual_fill_snapshot_json)
    assert snap["us_fee_settings"]["taf_max_fee_usd"] == 7.23
    if not existing:
        rig.db.save_settings(rig.db.get_settings().model_copy(update={"overflow_fee_rate_pct": rate}))
        book(rig, b, 5, 100)
    assert current(rig, b).booked_fee_usd == (4.91 if existing else initial)
    rig.db.save_settings(rig.db.get_settings().model_copy(update={"overflow_fee_rate_pct": 3}))
    db = type(rig.db)(tmp_path / "test.db")
    eng = type(rig.eng)(db, rig.md, auto_connect=False)
    eng.reverse_manual_fill(a.id, expected_revision=marked["order"]["review_revision"])
    due = 5 if existing else final
    assert db.get_order_by_id(b.id).booked_fee_usd == db.list_order_fills(b.id)[0]["fee_usd"] == due
    assert db.get_manual_position("QQQ").total_cost_basis == 500 + due
    assert db.get_manual_position("SMH").total_cost_basis == 1000.80
    assert db.get_pools().broker_cash_usd == cents(cash, -1500.80, -due)


def manual_buy(rig):
    a = order(rig, qty=10, limit=100, status="needs_review")
    rig.eng.resolve_review_order(a.id, "mark_filled", fill_price=100, filled_quantity=10)
    return current(rig, a)


@pytest.mark.parametrize("missing", [False, True])
def test_reversal_removes_entire_manual_fill_or_refuses_missing_rates(rig, missing):
    fees(rig, monthly_fee_cap_usd=1000, overflow_min_fee_usd=0)
    cash = total_cash(rig)
    a = manual_buy(rig)
    b = book(rig, other_symbol(rig, order(rig, name="b", qty=10, limit=100)), 10, 100)
    assert b.booked_fee_usd == 10
    if missing:
        rig.db.delete_kv("us_fee_settings:" + rig.db.list_order_fills(b.id)[0]["id"])
        before = rig.db.get_pools()
        with pytest.raises(ReviewConflict, match="費率"):
            rig.eng.reverse_manual_fill(a.id, expected_revision=a.review_revision())
        assert before == rig.db.get_pools() and current(rig, a) == a and current(rig, b) == b
        assert rig.db.get_manual_position("SMH").shares == 10 and slices(rig, b) == [10]
        return
    rig.eng.reverse_manual_fill(a.id, expected_revision=a.review_revision())
    assert not rig.db.list_order_fills(a.id) and rig.db.get_manual_position("SMH") is None
    assert slices(rig, b) == [.8] and total_cash(rig) == cents(cash, -1000.80)


@pytest.mark.parametrize("kind", ["order", "queued", "processing", "resting_limit", "protection"])
def test_spot_reversal_rechecks_all_sell_commitments(rig, kind):
    a = manual_buy(rig)
    if kind == "order":
        order(rig, "SELL", qty=10, limit=101, name="sell")
    elif kind == "protection":
        rig.db.set_kv("spot_protection:guard", json.dumps(dict(symbol="SMH", status="triggered", quantity=10)))
    else:
        rig.db.save_compensation_order(QueuedCompensationOrder(
            id="guard", source="spot", symbol="SMH", action="SELL", quantity=10, leg_type="spot",
            original_trigger_price=101, reason="guard", status=kind, is_trailing_stop=True))
    before = rig.db.get_pools(), rig.db.list_order_fills(a.id), position(rig, "spot")
    with pytest.raises(ReviewConflict, match="圈存"):
        rig.eng.reverse_manual_fill(a.id, expected_revision=a.review_revision())
    assert current(rig, a) == a
    assert before == (rig.db.get_pools(), rig.db.list_order_fills(a.id), position(rig, "spot"))


def test_spot_reversal_can_leave_exact_reserved_floor(rig):
    seed(rig, "spot", 10, 1000)
    a = manual_buy(rig)
    order(rig, "SELL", qty=10, limit=101, name="sell")
    rig.eng.reverse_manual_fill(a.id, expected_revision=a.review_revision())
    assert position(rig, "spot").shares == 10


def test_rpc_failure_keeps_recovered_identity_only(rig, poll, monkeypatch):
    seed(rig, "bot", 0, 0)
    row = order(rig, owner="bot", qty=5, limit=100)
    order(rig, name="other", qty=6, limit=100)
    unbind(rig, row)
    changes = []
    monkeypatch.setattr(rig.eng, "_set_bot_leg_status", lambda *a, **kw: changes.append(a))
    monkeypatch.setattr(rig.eng.broker, "list_all_trades", lambda: [observe(row, deal(1))])

    def fail(*args, **kwargs):
        raise TimeoutError("batch incomplete")

    monkeypatch.setattr(rig.eng.broker, "sync_open_orders", fail)
    with pytest.raises(TimeoutError):
        rig.eng.sync_broker_orders(run_background=False)
    saved = current(rig, row)
    assert saved.status == "unknown" and saved.broker_order_id == row.broker_order_id
    assert not changes and not slices(rig, row)


@pytest.mark.parametrize("encoded", ["000000000012", "0000000001:2"])
def test_untagged_length_prefix_requires_confirmation_but_raw_ids_survive(rig, poll, tmp_path, encoded):
    a = order(rig, qty=5, limit=100)
    b = order(rig, name="b", qty=5, limit=100)
    poll(observe(a, deal(2)), observe(b, deal(encoded, time=STAMP)))
    with rig.db.atomic() as conn:
        conn.execute("UPDATE order_fills SET deal_seq=? WHERE order_id=?", (encoded, a.id))
    db = type(rig.db)(tmp_path / "test.db")
    assert db.get_order_by_id(a.id).status == "needs_review"
    assert db.get_order_by_id(b.id).status == "filled" and db.list_order_fills(b.id)[0]["deal_seq"] == encoded


def test_one_cent_taiwan_shortfall_debits_before_absorption(tmp_path, monkeypatch):
    db, eng, broker = offline_ledger(tmp_path, monkeypatch, amount=100.99)
    db.save_settings(db.get_settings().model_copy(update={"cash_reconcile_tolerance_usd": 60}))
    assert eng.reconcile_positions()["cash"]["fee_rebate_adjusted"]
    assert db.get_pools().broker_cash_usd == 100.99
    assert json.loads(db.get_kv("tw_fee_rebate_absorbed")) == {DAY: .01}


def test_interleaved_buy_upper_bound_and_sufficient_cap(rig):
    fees(rig, monthly_fee_cap_usd=40, overflow_min_fee_usd=0)
    order(rig, qty=2, limit=20)
    order(rig, name="b", qty=2, limit=20)
    assert rig.eng._get_buy_reservations() == (80.44, 0, 80)
    fees(rig, monthly_fee_cap_usd=80, overflow_min_fee_usd=0)
    assert rig.eng._get_buy_reservations() == (80.06, 0, 80)


@pytest.mark.parametrize("kind,tif,original", [("LMT", "ROD", "MKT"), ("MKT", "ROD", None),
                                              ("LMT", "IOC", None), ("LMT", "FOK", None)])
def test_auction_lookup_failure_blocks_last_gateway(tw, monkeypatch, kind, tif, original):
    def unavailable():
        raise TimeoutError("session")

    monkeypatch.setattr(tw.eng, "get_market_session", unavailable)
    monkeypatch.setattr(tw.eng.broker, "place_order", lambda req: pytest.fail("unverified dispatch"))
    result = tw.eng._submit_order(BrokerOrderRequest("2330", "SELL", 1000, 100, kind, tif),
                                  orig_order_type=original)
    assert result.status == "rejected" and "未送出" in result.message


def inventory(basket, qty):
    etf = basket.db.get_custom_etf("wave")
    c = etf.constituents[0]
    c.shares, c.avg_cost = qty, 100
    c.pure_cost = c.total_cost_basis = 100 * qty
    basket.db.save_custom_etf(etf)


@pytest.mark.parametrize("tif", ["IOC", "FOK"])
def test_tw_etf_sell_preview_and_inventory_trim_use_board_lots(basket, tif):
    inventory(basket, 1500)
    req = TradeCustomETFRequest(action="SELL", sell_ratio_pct=100, slippage_limit_pct=0, tif=tif)
    plan = basket.eng.preview_custom_etf_trade("wave", req)
    assert [r["planned_shares"] for r in plan["legs"] if r["planned_shares"]] == [1000]
    item = enqueue(basket, 2000)
    item.tif, item.action, item.slippage_limit_pct = tif, "SELL", 0
    basket.db.save_compensation_order(item)
    basket.flush()
    assert [(r.quantity, r.tif) for r in basket.calls] == [(1000, tif)]


@pytest.mark.parametrize("tif", ["IOC", "FOK"])
@pytest.mark.parametrize("qty,buy", [(3000, 1000), (2004, 1000), (2002, 0)])
def test_tw_rebalance_principal_and_statutory_charge_independent_of_us_rate(basket, tif, qty, buy):
    inventory(basket, qty)
    req = TradeCustomETFRequest(action="REBALANCE", tif=tif, slippage_limit_pct=0)
    for rate in (.08, 1, 5):
        basket.db.save_settings(basket.db.get_settings().model_copy(update={"fee_rate_pct": rate}))
        plan = basket.eng.preview_custom_etf_trade("wave", req)
        quantities = {r["symbol"]: r["planned_shares"] for r in plan["legs"]}
        assert quantities == {"2317": 1000, "2330": buy}
        if buy:
            assert plan["buy_cash_reserve_usd"] == 100142


@pytest.mark.parametrize("tif", ["IOC", "FOK"])
def test_tw_etf_preopen_wait_receipt_and_actual_send(basket, monkeypatch, tif):
    monkeypatch.setattr(basket.eng, "get_market_session", preopen)
    req = TradeCustomETFRequest(action="BUY", budget_usd=201200, queue_for_open=True, tif=tif,
                                slippage_limit_pct=0)
    assert basket.eng.preview_custom_etf_trade("wave", req)["scheduled_open_tw"] == "今日 09:00"
    result = basket.eng.trade_custom_etf("wave", req, "r24-" + tif)
    assert result["scheduled_open_tw"] == "今日 09:00"
    assert "今日 09:00" in result["message"] and tif in result["message"] and "ROD" not in result["message"]
    basket.eng.process_compensation_queue()
    assert not basket.calls
    queue = basket.db.list_compensation_orders()
    assert len(queue) == 2 and all(c.status == "queued" and c.scheduled_open_tw == "今日 09:00" for c in queue)
    monkeypatch.setattr(basket.eng, "get_market_session", lambda: _frozen_session("rth", DAY))
    basket.flush()
    assert [(r.quantity, r.tif) for r in basket.calls] == [(1000, tif), (1000, tif)]


@pytest.mark.parametrize("locked,expected", [(False, "今日 09:00"), (True, "明日 09:00")])
def test_one_tap_sell_waits_for_real_price(tw, monkeypatch, locked, expected):
    seed(tw, "bot", 1000, 100000)
    bot = tw.db.get_bot("bot")
    bot.symbol = "2330"
    tw.db.save_bot(bot)
    monkeypatch.setattr(tw.eng, "get_market_session", preopen)
    receipt = tw.eng._queue_manual_bot_order(bot, "SELL", 1000, None, t1_locked=locked)
    assert receipt["compensation"]["scheduled_open_tw"] == expected and expected in receipt["message"]
    item = tw.db.list_compensation_orders()[0]
    tw.eng._roll_comp_forward(item, preopen())
    assert item.scheduled_open_tw == expected and not item.min_sell_floor_price


@pytest.mark.parametrize("side", ["BUY", "SELL"])
@pytest.mark.parametrize("key", ["expected_immediate_shares", "expected_deferred_shares",
                                  "expected_immediate_quantity", "expected_t1_deferred_quantity"])
@pytest.mark.parametrize("value", [True, 1000.0, "1000"])
def test_split_confirmation_is_strict_on_both_sides(side, key, value):
    data = spot(action=side, expected_immediate_shares=1000, expected_deferred_shares=0)
    assert SpotOrderRequest(**data).expected_immediate_quantity == 1000
    data[key] = value
    with pytest.raises(ValidationError) as error:
        SpotOrderRequest(**data)
    assert error.value.errors()[0]["loc"] == (key,)


def test_unknown_etf_leg_stays_bound_across_a_day(basket, monkeypatch):
    basket.responses.append(("unknown", "pending"))
    req = TradeCustomETFRequest(action="BUY", budget_usd=201200, tif="ROD")
    key = "wave24-unknown"
    receipt = basket.eng.trade_custom_etf("wave", req, key)
    assert len(basket.calls) == 1 and receipt["skipped_count"] == 1
    assert any(leg["status"] == "skipped_unknown_order" for leg in receipt["legs"])
    assert basket.db.get_idempotency_result(key)["resume_from"] == 1
    monkeypatch.setattr(basket.eng, "get_market_session", lambda: _frozen_session("rth", "2026-12-02"))
    basket.eng.trade_custom_etf("wave", req, key)
    assert len(basket.calls) == 1 and len(basket.db.list_orders()) == 1
    assert basket.db.list_orders()[0].status == "unknown"


def test_single_untimed_advance_cannot_displace_an_existing_timed_order(rig, poll):
    b = order(rig, name="b", qty=6, limit=100)
    a = order(rig, qty=5, limit=100)
    poll(observe(b, deal(3, qty=6)))
    cash = total_cash(rig)
    poll(observe(a, dict(deal(1), ts=None)))
    assert current(rig, a).status == "needs_review" and not slices(rig, a)
    assert total_cash(rig) == cash
    poll(observe(a, deal(1)))
    assert slices(rig, a) == [.4] and slices(rig, b) == [10]


def test_one_tentative_chunk_straddling_another_order(rig, poll, monkeypatch):
    fees(rig, monthly_fee_cap_usd=100)
    a = order(rig, qty=2, limit=110)
    b = other_symbol(rig, order(rig, name="b", qty=1, limit=10))
    monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: DAY + "T15:00:00+00:00")
    report(rig, a, 2, 100, tentative=True)
    prior_id = rig.db.list_order_fills(a.id)[0]["id"]
    poll(observe(b, deal(2, qty=1, price=10)))
    assert slices(rig, b) == [10]
    poll(observe(a, deal(3, qty=1, price=110), deal(1, qty=1, price=90)))
    rows = rig.db.list_order_fills(a.id)
    assert rows[-1]["id"] == prior_id
    assert [f["notional_usd"] for f in rows] == [90, 110]
    assert slices(rig, b) == [.01] and rig.db.booked_fills_match(current(rig, a))


def test_existing_downstream_keeps_own_rates_during_edit_and_undo(rig):
    fees(rig, monthly_fee_cap_usd=1000, overflow_min_fee_usd=0)
    a = book(rig, order(rig, qty=10, limit=100), 10, 100)
    a.tentative_fill_price = True
    rig.db.save_order(a)
    fees(rig, monthly_fee_cap_usd=1000, overflow_min_fee_usd=0, overflow_fee_rate_pct=2)
    b = book(rig, other_symbol(rig, order(rig, name="b", qty=5, limit=100)), 5, 100)
    assert slices(rig, b) == [10]
    fees(rig, monthly_fee_cap_usd=1000, overflow_min_fee_usd=0)
    edited = rig.eng.resolve_review_order(a.id, "mark_filled", fill_price=99)
    assert slices(rig, b) == [9.81]
    rig.eng.reverse_manual_fill(a.id, expected_revision=edited["order"]["review_revision"])
    assert slices(rig, b) == [10] and current(rig, b) == b


def test_unsent_remainder_still_reserved_during_split(rig):
    seed(rig, "spot", 1000, 100000)
    a = manual_buy(rig)
    rig.db.save_compensation_order(QueuedCompensationOrder(
        id="split", source="spot", symbol="SMH", action="SELL", quantity=1010, leg_type="spot",
        original_trigger_price=100, reason="split", status="processing"))
    child = order(rig, "SELL", qty=1000, limit=100, name="child")
    child.comp_id = "split"
    rig.db.save_order(child)
    with pytest.raises(ReviewConflict, match="圈存"):
        rig.eng.reverse_manual_fill(a.id, expected_revision=a.review_revision())
    assert position(rig, "spot").shares == 1010


@pytest.mark.parametrize("broker", ["shioaji_live", "shioaji_sim"])
def test_single_shioaji_deal_without_a_timestamp_never_books_at_poll_time(rig, poll, broker):
    row = order(rig, qty=5, limit=100)
    row.broker_type = broker
    rig.db.save_order(row)
    cash = total_cash(rig)
    poll(observe(row, dict(deal(1), ts=None)))
    assert current(rig, row).status == "needs_review" and not slices(rig, row)
    assert total_cash(rig) == cash
    poll(observe(row, deal(1)))
    assert slices(rig, row) == [.40] and current(rig, row).status == "filled"


def test_sdk_consolidated_fill_slices_at_the_tentative_boundary(rig, poll):
    a = order(rig, qty=3, limit=100)
    cash = total_cash(rig)
    report(rig, a, 1, 100, tentative=True)
    poll(observe(a, deal(2, qty=3, price=90)))
    rows = rig.db.list_order_fills(a.id)
    assert [(r["cum_filled_qty"], r["notional_usd"], r["deal_seq"]) for r in rows] == [
        (1, 90, "2"), (3, 180, "2")]
    assert slices(rig, a) == [.07, .15] and total_cash(rig) == cents(cash, -270.22)
