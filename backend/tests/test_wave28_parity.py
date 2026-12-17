"""R28 regressions against local SDK doubles and isolated SQLite ledgers."""
import time
from dataclasses import replace
from datetime import datetime, timedelta, timezone
from decimal import Decimal
from types import SimpleNamespace as NS

import pytest

from backend.brokers.base import BrokerOrderResult, BrokerOrderUpdate
from backend.brokers.shioaji_common import account_error, account_identity, owns_account, parse_execution, stage_snapshots
from backend.brokers.shioaji_tw import ShioajiTWBroker
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.database import Database
from backend.engine import etf_execution, order_evidence, strategy_engine
from backend.engine.etf_bot import MAX_GAP_RETRIES
from backend.models import AppSettings, BotETFConstituent, QueuedCompensationOrder, TradeCustomETFRequest, TrancheState
from backend.notifier import format_event_telegram_html
from backend.tests.test_custom_etf_bots import MON, Rig
from backend.tests.test_wave18_parity import order, report, rig, seed, total_cash
from backend.tests.test_wave19_parity import basket, current, enqueue, send, submitted, tw
from backend.tests.test_wave20_parity import DAY, install_poll
from backend.tests.test_wave21_parity import sdk_trade
from backend.tests.test_wave22_parity import deal, observe
from backend.tests.test_wave24_parity import inventory, other_symbol, settle


ADAPTERS = [(ShioajiTWBroker, "S", "_tw_account", "stock_account"),
            (ShioajiUSBroker, "H", "_us_account", "us_account")]


@pytest.mark.parametrize("cls,kind,attr,sdk", ADAPTERS)
def test_live_account_pin_and_order_binding_survive_session_reuse(rig, cls, kind, attr, sdk):
    broker = cls(AppSettings(shioaji_simulation=False), rig.md)
    acc = NS(account_type=kind, broker_id="", account_id="dummy", signed=True)
    assert not owns_account(acc, account_identity(acc), kind, require_branch=True)
    assert account_error(broker, acc, kind)
    acc.broker_id = "branch"
    for acc.signed in (None, False, 1):
        assert account_error(broker, acc, kind)
    acc.signed = True
    assert not account_error(broker, acc, kind)
    alien = NS(**{**vars(acc), "broker_id": "foreign"})
    setattr(broker, attr, acc)
    broker._pinned_account_identity = account_identity(acc)
    assert "漂移" in account_error(broker, alien, kind)
    broker._connected = True
    broker._api = NS(**{sdk: acc})
    row = order(rig)
    proof = replace(submitted(row), trade_date_ymd=DAY, account_identity=account_identity(acc))
    rig.eng.broker = broker
    send(rig, proof)
    assert rig.db.get_kv("order_acct:" + row.id)
    assert rig.eng._cancel_owned(row, proof)
    setattr(broker._api, sdk, alien)
    assert not broker.ensure_connected() and "漂移" in broker._last_error
    # Even after a process restart which selects a different valid account, the order cannot move.
    broker._connected = True
    setattr(broker, attr, alien)
    broker._pinned_account_identity = account_identity(alien)
    assert not rig.eng._cancel_owned(row, replace(proof, account_identity=account_identity(alien)))
    broker.cancel_order = lambda *a, **kw: pytest.fail("foreign cancel")
    assert not rig.eng._dispatch_cancel(row)[0]


@pytest.mark.parametrize("tif", ["IOC", "FOK", "ROD"])
@pytest.mark.parametrize("cancel", [None, 0, "bad"])
def test_tw_zero_wire_quantity_exception_only_for_immediate_orders(tif, cancel):
    wire = NS(status="Cancelled", order_quantity=0, cancel_quantity=cancel, deal_quantity=0)
    u = parse_execution(wire, order_id="wire", symbol="X", action="SELL", quantity=1000,
                        multiplier=1000, limit=10, order=NS(time_in_force=tif))
    allowed = tif in ("IOC", "FOK") and cancel != "bad"
    assert (u.status == "cancelled") == allowed
    assert u.unverified_cancel != allowed
    if allowed:
        assert u.cancel_conserved()


@pytest.mark.parametrize("status,qty", [("Cancelled", "N/A"), ("Cancelled", None), ("Expired", 0)])
def test_immediate_exception_requires_an_explicit_zero_and_cancellation(status, qty):
    u = parse_execution(NS(status=status, deal_quantity=0), order_id="wire", symbol="X", action="SELL",
                        quantity=0, multiplier=1, limit=10, order=NS(time_in_force="IOC", quantity=qty))
    assert not u.tw_auto_cancel and u.unverified_cancel and u.status == "unknown"


def test_rejection_and_exact_cancel_quantities():
    u = BrokerOrderUpdate("a", "X", "SELL", "cancelled", 10, 2, exact_filled_qty=2.25)
    assert not u.cancel_conserved()
    assert replace(u, cancel_quantity=Decimal("7.75")).cancel_conserved()
    assert not replace(u, cancel_quantity=Decimal("7.75000001")).cancel_conserved()
    assert not replace(u, status="rejected").cancel_conserved()
    assert replace(u, status="rejected", filled_qty=0, exact_filled_qty=None).cancel_conserved()
    wire = NS(status="Rejected", deal_quantity=1)
    assert parse_execution(wire, order_id="a", symbol="X", action="BUY", quantity=10, limit=10).unverified_cancel


def test_missing_cancel_locks_manual_and_auto_close_until_verified(rig, monkeypatch):
    row = order(rig, status="cancel_pending")
    u = replace(submitted(row), status="cancelled", trade_date_ymd=DAY)
    install_poll(rig, monkeypatch, lambda ids: {row.broker_order_id: u})
    monkeypatch.setattr(rig.eng, "_is_paper_broker", lambda: False)
    send(rig, u)
    assert current(rig, row).status == "needs_review"
    with pytest.raises(ValueError, match="圈存"):
        rig.eng.resolve_review_order(row.id, "mark_cancelled")
    send(rig, replace(u, cancel_quantity=row.quantity))
    assert current(rig, row).status == "cancelled" and not rig.db.list_reserved_orders()


@pytest.mark.parametrize("raw", ["2026-12-17 01:00:00", datetime(2026, 12, 17, 1)])
@pytest.mark.parametrize("us,day", [(True, "20261216"), (False, "20261217")])
def test_naive_sdk_time_is_taipei(raw, us, day):
    u = parse_execution(NS(status="Submitted", order_datetime=raw), order_id="a", symbol="X", action="BUY",
                        quantity=10, limit=10, us=us, order=NS(trade_date=day))
    assert u.trade_date_ymd.replace("-", "") == day and not u.identity_conflict


def test_us_snapshot_regular_time_open_and_halted_spike(rig, monkeypatch):
    broker = ShioajiUSBroker(AppSettings(), rig.md)
    now = datetime(2026, 12, 1, 14, 30, tzinfo=timezone.utc)
    monkeypatch.setattr(time, "time", lambda: now.timestamp())
    raw = NS(code="SMH", close=100, reference=100, ts=now.timestamp())
    assert not broker._parse_snapshot_quote("SMH", raw).rth_session_ready
    for raw.open in ("N/A", 0, -1, float("nan")):
        assert not broker._parse_snapshot_quote("SMH", raw).rth_session_ready
    raw.open = 100
    assert broker._parse_snapshot_quote("SMH", raw).rth_session_ready
    raw.ts -= 1
    assert not broker._parse_snapshot_quote("SMH", raw).rth_session_ready
    raw.close, raw.tradable_status = 65, 2
    q = broker._parse_snapshot_quote("SMH", raw)
    assert q.is_halted and not q.rth_session_ready and not broker._spike_candidates
    broker._on_us_tick(NS(code="SMH", open=100, close=100, reference=100, exchange_datetime=None, datetime=now))
    assert broker._snap_cache["SMH"][1].timestamp == now.isoformat()


@pytest.mark.parametrize("cls", [ShioajiUSBroker, ShioajiTWBroker])
def test_yahoo_halt_overlay_is_private(rig, monkeypatch, cls):
    b = cls(AppSettings(), rig.md)
    symbol = "2330" if cls is ShioajiTWBroker else "SMH"
    shared = rig.eng.broker.get_quote("SMH").model_copy(update={"is_halted": False, "rth_session_ready": True})
    monkeypatch.setattr(rig.md, "get_raw_quote_no_override", lambda s: shared)
    if cls is ShioajiTWBroker:
        b._tick_halt_tw_date[symbol] = (b._today_tw_date_str(), True)
    else:
        b._market_wide_halted = True
    q = b.get_quote(symbol)
    assert q.is_halted and not q.rth_session_ready
    assert not shared.is_halted and shared.rth_session_ready


@pytest.mark.parametrize("ask,bid,expected", [(1, 0, 100), (0, 999, 100), (90, 0, 90), (0, 110, 110)])
def test_only_official_locked_limit_can_replace_tw_price(rig, monkeypatch, ask, bid, expected):
    b = ShioajiTWBroker(AppSettings(), rig.md)
    b._contract_cache["2330"] = NS(code="2330", limit_down=90, limit_up=110)
    monkeypatch.setattr(b, "_contract_limits_fresh_today", lambda _: True)
    q = b._parse_snapshot_quote("2330", NS(code="2330", close=100, open=0, sell_price=ask, buy_price=bid))
    assert q.price == expected


@pytest.mark.parametrize("bad", [dict(trade_date_ymd="2026-11-30"), dict(symbol="OTHER"),
                                 dict(order_qty=3), dict(action="SELL"), dict(account_identity=("H", "b", "other"))])
def test_foreign_bad_cancel_does_not_poison_fill_floor(rig, bad):
    row = order(rig, status="cancel_pending")
    u = replace(submitted(row), status="cancelled", trade_date_ymd=DAY, account_identity=("H", "b", "test"))
    order_evidence.account_matches(rig.db, row.id, u.account_identity, bind=True)
    send(rig, replace(u, filled_qty=1, cancel_quantity=0, **bad))
    assert order_evidence.quantity_floor(rig.db, row) == 0
    send(rig, replace(u, cancel_quantity=row.quantity))
    assert current(rig, row).status == "cancelled"


def test_delayed_tw_snapshot_returns_newer_trade(rig, monkeypatch):
    b = ShioajiTWBroker(AppSettings(), rig.md)
    now = datetime.now(timezone.utc)
    b._on_tw_tick(NS(code="2330", open=100, close=100, datetime=now))
    cached = b._snap_cache["2330"]
    stale = NS(code="2330", open=100, close=91, datetime=now - timedelta(seconds=5))
    b._api, b._connected = NS(snapshots=lambda _: [stale]), True
    monkeypatch.setattr(b, "_get_tw_contract", lambda _: NS(code="2330"))
    assert b._get_quote_snapshot_locked("2330", time.monotonic()).price == 100
    assert b._snap_cache["2330"] == cached


@pytest.mark.parametrize("cls", [ShioajiUSBroker, ShioajiTWBroker])
def test_dirty_row_isolated_in_twenty_trade_poll(rig, cls):
    broker = cls(AppSettings(), rig.md)
    rows = [sdk_trade(cls, oid=str(i), deals=()) for i in range(20)]
    rows[7].order.price = "N/A"
    stage_snapshots(broker, rows)
    assert broker._cached_trade_updates["7"].identity_conflict
    assert len(broker._active_trades) == 19
    rows[7].status.deals = 123
    stage_snapshots(broker, rows)
    assert len(broker._active_trades) == 19


def test_notification_distinguishes_price_poll_and_cross_day():
    ev = dict(event="order_needs_review", order={}, reason="成交價暫有爭議，系統將自動重新核對")
    assert "委託成交價待自動核對" in format_event_telegram_html(ev)
    assert "跨日未決委託" in format_event_telegram_html({**ev, "reason": "跨日仍未確認"})


@pytest.mark.parametrize("sequence", [(2, 3, 1), (3, 2, 1), (1, 2, 3)])
def test_full_basket_historical_exit_preserves_basis_cash_and_cycles(rig, sequence):
    seed(rig, "basket", 10, 1000)
    bot = rig.db.get_bot("basket")
    bot.auto_reset_cycle = True
    bot.etf_constituents.append(BotETFConstituent(symbol="QQQ", target_weight_pct=0))
    rig.db.save_bot(bot)
    comp = QueuedCompensationOrder(id="old", bot_id="basket", source="bot", leg_type="tranche",
                                   symbol="SMH", action="BUY", quantity=1, reason="test", original_trigger_price=100)
    rig.db.save_compensation_order(comp)
    cash = total_cash(rig)
    orders = {}
    for i in sequence:
        trade = order(rig, "SELL" if i == 1 else "BUY", qty=1 if i == 3 else 10, limit=100, owner="basket", name=str(i))
        trade.limit_price = {1: 105, 2: 110, 3: 100}[i]
        trade.cycle_count = rig.db.get_bot("basket").cycle_count
        if i == 3:
            trade = other_symbol(rig, trade)
        orders[i] = rig.db.save_order(trade)
        u = observe(trade, deal(i, qty=trade.quantity, price=trade.limit_price))
        rig.eng._process_single_order_update(u, manual_fee_override=i)
    after = rig.db.get_bot("basket")
    assert [current(rig, orders[i]).cycle_count for i in (1, 2, 3)] == [1, 2, 2]
    assert after.cycle_count == 2 and after.realized_profit_usd == 49
    assert [(c.shares, c.total_cost_basis) for c in after.etf_constituents] == [(10, 1102), (1, 103)]
    assert after.total_cost_basis == 1205 and total_cash(rig) == cash - 156
    assert rig.db.get_compensation_order("old").status == "cancelled_user"
    settle(rig, orders[1], 1, 105)
    assert total_cash(rig) == cash - 156 and rig.db.get_bot("basket").cycle_count == 2


@pytest.mark.parametrize("owner", ["bot", "basket"])
def test_formal_sale_cannot_move_past_first_next_cycle_purchase(rig, monkeypatch, owner):
    seed(rig, owner, 10, 1000)
    rig.db.save_bot(rig.db.get_bot(owner).model_copy(update={"auto_reset_cycle": True}))
    sale = order(rig, "SELL", qty=10, limit=105, owner=owner, name="exit")
    monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: DAY + "T15:00:02+00:00")
    report(rig, sale, 10, 105, tentative=True)
    first = order(rig, qty=10, limit=110, owner=owner)
    first.cycle_count = 2
    rig.db.save_order(first)
    settle(rig, first, 3, 110)
    before = total_cash(rig), rig.db.list_order_fills(sale.id)
    settle(rig, sale, 4, 106)
    assert current(rig, sale).status == "needs_review"
    assert (total_cash(rig), rig.db.list_order_fills(sale.id)) == before
    settle(rig, sale, 1, 106)
    assert current(rig, sale).status == "filled"
    assert total_cash(rig) == before[0] + 10


def test_rejected_second_tw_leg_retry_keeps_working_sibling(tw, monkeypatch):
    seed(tw, "bot", 0, 0)
    tw.md.set_override("SMH", 100)
    bot = tw.db.get_bot("bot")
    bot.tranches = [TrancheState(index=1, weight_pct=100, drop_pct=0, trigger_price=100,
                                 allocated_usd=120000, planned_shares=1100)]
    tw.db.save_bot(bot)
    parent = QueuedCompensationOrder(id="split", source="bot", bot_id="bot", leg_type="tranche", leg_index=1,
                                     symbol="SMH", action="BUY", quantity=1100, tif="ROD",
                                     reason="test", original_trigger_price=100)
    tw.db.save_compensation_order(parent)
    calls = []

    def place(req, **kw):
        calls.append(req.quantity)
        return BrokerOrderResult(f"test-{len(calls)}", "submitted", None, 0, 0)

    monkeypatch.setattr(tw.eng.broker, "place_order", place)
    tw.eng.process_compensation_queue(force_simulate_open=True)
    assert calls == [1000, 100]
    odd = tw.db.get_order_by_broker_id("test-2")
    send(tw, replace(submitted(odd), status="rejected", message="rate limit", trade_date_ymd=DAY))
    retry = tw.db.get_compensation_order("split-retry")
    assert retry.quantity == 100
    due = datetime.fromisoformat(retry.next_retry_at) + timedelta(seconds=1)
    monkeypatch.setattr(tw.eng, "_now_utc", lambda: due)
    tw.eng.process_compensation_queue(force_simulate_open=True)
    assert calls == [1000, 100, 100] and tw.db.get_compensation_order(retry.id).status == "executed"


def test_tw_tomorrow_reservation_overlaps_locked_shares(tw, monkeypatch):
    seed(tw, "bot", 2000, 200000)
    bot = tw.db.get_bot("bot")
    monkeypatch.setattr(tw.eng, "_t0_locked", lambda **kw: 1000)
    q = QueuedCompensationOrder(id="future", source="bot", bot_id="bot", leg_type="manual_bot", symbol="SMH",
                                action="SELL", quantity=1000, original_trigger_price=100, reason="test",
                                target_et_date="2026-12-02")
    tw.db.save_compensation_order(q)
    tw.db.save_compensation_order(q.model_copy(update={"id": "now", "target_et_date": DAY}))
    assert tw.eng._get_free_bot_sell_shares(bot) == 0
    tw.eng.cancel_compensation_order("now")
    assert tw.eng._get_free_bot_sell_shares(bot) == 1000
    assert tw.eng._get_free_bot_sell_shares(bot, t1=False) == 1000


@pytest.mark.parametrize("action,held,price,required", [
    ("BUY", 1, 100, False), ("BUY", 0, 0, True), ("SELL", 1, 0, False),
    ("REBALANCE", 0, 100, False), ("REBALANCE", 1, 100, True), ("REBALANCE", 0, 0, True),
])
def test_zero_trade_quote_requirements(action, held, price, required):
    leg = dict(action="HOLD", planned_shares=0, held_shares=held, current_price=price)
    assert etf_execution.needs_quote(leg, action) is required
    assert etf_execution.needs_quote({**leg, "planned_shares": 1}, action)


def test_empty_stale_hold_does_not_veto_rebalance(basket, monkeypatch):
    inventory(basket, 100)
    basket.md.set_override("2330", 50000)
    eng = basket.eng
    get = eng.broker.get_quote
    monkeypatch.setattr(eng.broker, "get_quote", lambda s: get(s).model_copy(update={
        "is_stale": s == "2330", "is_override": False, "source": "shioaji_tw", "rth_session_ready": True}))
    monkeypatch.setattr(eng, "_is_paper_broker", lambda: False)
    monkeypatch.setattr(eng, "_uses_simulated_cash", lambda: True)
    req = TradeCustomETFRequest(action="REBALANCE", tif="ROD")
    plan = eng.preview_custom_etf_trade("wave", req)
    hold = next(r for r in plan["legs"] if r["symbol"] == "2330")
    assert not hold["planned_shares"] and not hold["held_shares"] and hold["current_price"] > 0
    assert not plan["has_untradable_quotes"]
    eng.trade_custom_etf("wave", req, "rebalance-test")
    assert [r.symbol for r in basket.calls] == ["2317"]


@pytest.mark.parametrize("status", ["submitted", "partially_filled", "filled", "rejected", "cancelled", "user"])
def test_unknown_tw_sale_recovers_exactly_one_deferred_plan_after_restart(tw, monkeypatch, tmp_path, status):
    seed(tw, "bot", 200, 20000)
    tw.md.set_override("SMH", 100)
    monkeypatch.setattr(tw.eng, "_t0_locked", lambda **kw: 100)

    def place(req, **kw):
        pending, = tw.db.list_reserved_orders()
        assert tw.db.get_kv("deferred_t1_plan:" + pending.id)
        assert not tw.db.list_compensation_orders()
        return BrokerOrderResult("sale", "unknown", None, 0, 0)

    monkeypatch.setattr(tw.eng.broker, "place_order", place)
    tw.eng.place_manual_bot_order("bot", "SELL", 200, "today")
    assert not tw.db.list_compensation_orders()
    db = Database(tmp_path / "test.db")
    eng = type(tw.eng)(db, tw.md, auto_connect=False)
    monkeypatch.setattr(eng, "get_market_session", tw.eng.get_market_session)
    row = db.get_order_by_broker_id("sale")
    if status == "user":
        row.user_cancel_requested = True
        db.save_order(row)
    qty = {"filled": 100, "partially_filled": 40}.get(status, 0)
    u = replace(submitted(row), status="submitted" if status == "user" else status, trade_date_ymd=DAY,
                filled_qty=qty, avg_fill_price=100 if qty else None, cancel_quantity=100 if status == "cancelled" else None)
    for _ in range(2):
        eng._process_single_order_update(u, manual_fee_override=0)
    assert not db.get_kv("deferred_t1_plan:" + row.id)
    if status in ("submitted", "partially_filled", "filled"):
        comp, = db.list_compensation_orders()
        assert comp.quantity == 100 and comp.target_et_date == "2026-12-02"
        assert db.get_idempotency_result("today|t1")["result"]["compensation"]["id"] == comp.id
        assert eng.place_manual_bot_order("bot", "SELL", 200, "today")["t1_compensation"]["id"] == comp.id
    else:
        assert not db.list_compensation_orders()


def test_unknown_remainder_control_count_and_idempotency(basket):
    item = enqueue(basket, 1100)
    basket.responses.append(("unknown", "timeout"))
    basket.flush()
    eng = basket.eng
    req = TradeCustomETFRequest(action="BUY", budget_usd=5000, tif="ROD")
    assert eng.list_custom_etfs()[0]["has_cancellable_remainder"]
    assert eng.preview_custom_etf_trade("wave", req)["has_cancellable_remainder"]
    result = eng.cancel_custom_etf_compensations("wave")
    assert result["cancelled"] == result["cancelled_remainder_count"] == 1
    assert not result["cancelled_count"] and basket.db.get_kv("comp_rem_cancelled:" + item.id)
    assert not eng.list_custom_etfs()[0]["has_cancellable_remainder"]
    assert eng.cancel_custom_etf_compensations("wave")["cancelled"] == 0
    assert basket.db.list_reserved_orders()


def test_cancelling_rebalance_sell_terminates_dependent_buys(basket):
    sell = enqueue(basket, 10)
    buy = enqueue(basket, 10, idx=2)
    sell.action = "SELL"
    for c in (sell, buy):
        c.etf_trade_action = "REBALANCE"
        basket.db.save_compensation_order(c)
    basket.eng.cancel_compensation_order(sell.id)
    assert basket.db.get_compensation_order(buy.id).status == "cancelled_user"
    basket.flush()
    assert not basket.calls


@pytest.mark.parametrize("guard", ["hold", "halt", "unclear", "during_quote"])
def test_gap_rechecks_live_leg_and_entire_basket(tmp_path, monkeypatch, guard):
    r = Rig(tmp_path)
    r.script["AVGO"] = "rejected"
    bot = r.eng.create_bot(r.req())
    gap, = r.gaps()
    r.script.clear()
    r.due_now()
    sent = len(r.sent)

    def block():
        fresh = r.bot(bot.id)
        tranche = fresh.tranches[0]
        leg = next(l for l in tranche.etf_legs if l.symbol == "AVGO")
        if guard == "halt":
            leg.halt_reason = "已停單"
        else:
            leg.user_hold_date = MON
        r.db.save_bot(fresh)

    if guard == "unclear":
        sibling = next(o for o in r.db.list_orders() if o.symbol == "AMD")
        sibling.status = "unknown"
        r.db.save_order(sibling)
    elif guard == "during_quote":
        get = r.eng.broker.get_quote

        def quote(sym):
            block()
            return get(sym)

        monkeypatch.setattr(r.eng.broker, "get_quote", quote)
    else:
        block()
    r.eng.process_compensation_queue(force_simulate_open=True)
    assert len(r.sent) == sent
    if guard == "unclear":
        assert r.db.get_compensation_order(gap.id).status == "queued"
        sibling.status = "filled"
        r.db.save_order(sibling)
        r.eng.process_compensation_queue(force_simulate_open=True)
        assert len(r.sent) == sent + 1
    else:
        assert r.db.get_compensation_order(gap.id).status == "cancelled_user"
        assert not r.eng._queue_etf_gaps(bot.id)
        r.tick()  # A new price evaluation must not rearm a held or stopped leg.
        assert len(r.sent) == sent and not r.gaps()


def test_unclear_sibling_prevents_creating_any_new_gap(tmp_path):
    r = Rig(tmp_path)
    r.script["AVGO"] = "unknown"
    bot = r.eng.create_bot(r.req())
    assert not r.gaps() and not r.eng._queue_etf_gaps(bot.id)
    assert r.shares(bot.id)["AMD"] == 0
    unclear, = r.db.list_needs_review_orders(bot.id)
    r.eng.resolve_review_order(unclear.id, "mark_filled", fill_price=50)
    r.tick()
    r.due_now()
    r.tick()
    assert r.shares(bot.id)["AMD"] > 0


def test_manual_next_tranche_returns_durable_queued_receipt(tmp_path):
    r = Rig(tmp_path)
    bot = r.eng.create_bot(r.req())
    r.script.update({sym: "rejected" for sym in r.basket})
    receipt = r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="manual-test")
    gaps = r.gaps()
    assert receipt["etf_basket"] and receipt["queued"] and not receipt["sent_quantity"]
    assert set(receipt["queued_comp_ids"]) == {g.id for g in gaps}
    assert receipt["queued_shares"] == sum(g.quantity for g in gaps) > 0
    assert "券商恢復後將自動補單" in receipt["message"] and "漲停" in receipt["message"]
    count = len(r.sent)
    replay = r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="manual-test")
    assert replay["idempotent_replay"] and replay["queued_comp_ids"] == receipt["queued_comp_ids"]
    assert len(r.sent) == count and "拒單待補" in format_event_telegram_html(receipt)


@pytest.mark.parametrize("mode", ["permanent", "cap"])
def test_ordinary_buy_gap_stops_and_does_not_rearm(tmp_path, monkeypatch, mode):
    r = Rig(tmp_path)
    r.script["AVGO"] = "rejected"
    bot = r.eng.create_bot(r.req())
    gap, = r.gaps()
    if mode == "permanent":
        monkeypatch.setattr(r.eng.broker, "place_order", lambda req: BrokerOrderResult(
            "", "rejected", None, 0, 0, message="憑證過期", error_code="ca_expired"))
    for _ in range(MAX_GAP_RETRIES + 1):
        r.due_now()
        r.tick()
    closed = r.db.get_compensation_order(gap.id)
    leg = next(l for l in r.bot(bot.id).tranches[0].etf_legs if l.symbol == "AVGO")
    assert not r.gaps() and closed.status == "failed"
    assert ("憑證過期" if mode == "permanent" else "上限") in leg.halt_reason
    assert leg.attempts == (2 if mode == "permanent" else MAX_GAP_RETRIES)
    leg.halt_reason = ""
    r.eng._record_etf_rejection(leg, "SELL", "券商拒單")
    assert not leg.halt_reason


def test_manual_sell_rejection_notification_does_not_promise_retry():
    event = dict(event="etf_bot_basket_sent", action="SELL", legs=[
        dict(status=s, symbol="X", quantity=10) for s in ("cancelled", "partially_filled", "rejected")])
    text = format_event_telegram_html(event)
    assert all(s in text for s in ("已撤銷", "部分成交", "券商拒單"))
    assert "拒單待補" not in text


@pytest.mark.parametrize("cls,kind,attr,sdk", ADAPTERS)
def test_reconnect_refuses_different_sdk_selection_and_recovers_original(rig, monkeypatch, cls, kind, attr, sdk):
    from backend.tests.test_phase19_p0_tw_shioaji import _tw_broker

    simulated, api, sj = _tw_broker(monkeypatch)
    simulated.disconnect()
    monkeypatch.setattr(cls, "_import_shioaji", staticmethod(lambda: sj))
    broker = cls(simulated.settings, rig.md)
    chosen = NS(account_type=kind, account_id="dummy", broker_id="initial", signed=True)
    setattr(api, sdk, chosen)
    assert broker.connect().connected
    original = broker._pinned_account_identity
    assert original == account_identity(chosen)
    broker.disconnect()
    setattr(api, sdk, NS(**{**vars(chosen), "broker_id": "other"}))
    assert not broker.ensure_connected() and "漂移" in broker._last_error
    assert broker._pinned_account_identity == original
    setattr(api, sdk, chosen)
    broker._next_reconnect_mono = 0
    assert broker.ensure_connected() and getattr(broker, attr) is chosen
    broker.disconnect()


@pytest.mark.parametrize("case", ["same_time", "earlier_short"])
def test_basket_ambiguous_boundary_rolls_back_every_write(rig, case):
    seed(rig, "basket", 10, 1000)
    bot = rig.db.get_bot("basket")
    bot.auto_reset_cycle = True
    bot.etf_constituents.append(BotETFConstituent(symbol="QQQ", target_weight_pct=0))
    rig.db.save_bot(bot)
    buy = order(rig, qty=10, limit=110, owner="basket", name="buy")
    settle(rig, buy, 2, 110)
    qty = 10 if case == "same_time" else 11
    sale = order(rig, "SELL", qty=qty, limit=105, owner="basket", name="sell")
    stamp = DAY + ("T15:00:02.123Z" if case == "same_time" else "T15:00:01.123Z")
    def balances():
        bot = rig.db.get_bot("basket")
        return (bot.cycle_count, bot.etf_constituents, bot.total_cost_basis, bot.total_shares,
                bot.realized_profit_usd, bot.fees_paid_usd, rig.db.get_pools(), rig.db.list_ledger())

    before = balances()
    send(rig, observe(sale, deal(1, time=stamp, qty=qty, price=105)))
    assert current(rig, sale).status == "needs_review"
    assert not rig.db.list_order_fills(sale.id) and current(rig, buy).cycle_count == 1
    assert balances() == before
