"""R27 regressions using local SDK objects and isolated SQLite ledgers."""

import sqlite3
import time
from dataclasses import replace
from datetime import datetime, timedelta, timezone
from decimal import Decimal
from types import SimpleNamespace as NS

import pytest

from backend.brokers.base import BrokerOrderResult, BrokerOrderUpdate, QuoteLiveness
from backend.brokers.shioaji_common import parse_execution
from backend.brokers.shioaji_tw import ShioajiTWBroker
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.database import Database
from backend.engine import order_evidence, spot_receipt, strategy_engine
from backend.models import AppSettings, BotETFConstituent, QueuedCompensationOrder, TradeCustomETFRequest, TrancheState
from backend.tests.test_custom_etf import _frozen_session
from backend.tests.test_wave18_parity import order, position, report, rig, seed, total_cash
from backend.tests.test_wave19_parity import basket, current, enqueue, send, snapshot, submitted, tw
from backend.tests.test_wave20_parity import DAY, install_poll
from backend.tests.test_wave21_parity import sdk_trade
from backend.tests.test_wave22_parity import deal, observe, poll
from backend.tests.test_wave24_parity import inventory, other_symbol, settle


@pytest.mark.parametrize("adapter,kind", [(ShioajiTWBroker, "S"), (ShioajiUSBroker, "H")])
@pytest.mark.parametrize("change", [
    {"broker_id": "another"}, {"account_id": "another"}, {"account_type": "F"},
    {"account_id": ""}, {"broker_id": None}, {"account_type": None}, None,
])
def test_account_scoping_and_final_sdk_object(rig, adapter, kind, change):
    broker = adapter(AppSettings(), rig.md)
    broker._connected = True
    fields = dict(account_type=NS(value=kind), broker_id="branch", account_id="ours")
    setattr(broker, "_tw_account" if kind == "S" else "_us_account", NS(**fields))
    mine, foreign = [sdk_trade(adapter, oid="same", lot="IntradayOdd", lots=10, deals=()) for _ in range(2)]
    mine.order.account = NS(**fields)
    if change is not None:
        foreign.order.account = NS(**{**fields, **change})
    rows, calls = [foreign], []
    broker._api = NS(update_status=lambda account: None, list_trades=lambda: rows,
                     cancel_order=lambda trade: calls.append(trade))
    assert not broker.cancel_order("same")[0] and not calls
    assert broker._parse_trade_to_update(foreign).identity_conflict
    rows.append(mine)
    update = broker.get_order_status("same")
    assert update.account_identity == (kind, "branch", "ours")
    assert update.status == "submitted" and not update.identity_conflict
    assert broker.cancel_order("same")[0] and calls == [mine]
    # Switch the object after the poll. Even a permissive engine callback cannot authorize it.
    broker.get_order_status = lambda oid: update
    broker._active_trades["same"] = foreign
    assert not broker.cancel_order("same", verify=lambda _: True)[0]
    assert calls == [mine]


@pytest.mark.parametrize("mult,filled,cancel,valid", [
    (1, 0, 7, False), (1, 3, 8, False), (1, 3, 7, True), (1, 0, 10, True),
    (1, 0, None, False), (1, 0, "bad", False), (1000, 3, 7, True), (1000, 0, 7, False),
])
def test_cancel_conservation_in_shares(mult, filled, cancel, valid):
    status = NS(status="Cancelled", deal_quantity=filled, avg_price=10, cancel_quantity=cancel)
    u = parse_execution(status, order_id="id", symbol="X", action="BUY", quantity=10 * mult,
                        limit=10, multiplier=mult, us=mult == 1)
    assert u.status == ("cancelled" if valid else "unknown")
    assert u.unverified_cancel is not valid
    if valid and cancel is not None:
        assert u.cancel_quantity == cancel * mult


def test_cancel_shortfall_holds_until_reconciled_even_for_manual_close(rig, monkeypatch):
    row = order(rig, qty=10, status="cancel_pending")
    live = replace(submitted(row), trade_date_ymd=DAY, status="cancelled", cancel_quantity=7)
    install_poll(rig, monkeypatch, lambda ids: {row.broker_order_id: live})
    monkeypatch.setattr(rig.eng, "_is_paper_broker", lambda: False)
    send(rig, live)
    assert current(rig, row) in rig.db.list_reserved_orders()
    assert rig.db.get_kv("unverified_cancel:" + row.id)
    with pytest.raises(ValueError, match="圈存"):
        rig.eng.resolve_review_order(row.id, "mark_cancelled")
    live.cancel_quantity = 10
    assert rig.eng.resolve_review_order(row.id, "mark_cancelled")["broker_verified_unfilled"]
    assert not rig.db.list_reserved_orders()


@pytest.mark.parametrize("adapter", [ShioajiUSBroker, ShioajiTWBroker])
@pytest.mark.parametrize("field", ["order.trade_date", "order_ts", "order_datetime", "trade_date", "canonical_trade_date"])
def test_trade_day_sources_and_timezone_conflicts(adapter, field):
    broker = adapter(AppSettings(), None)
    tr = sdk_trade(adapter, oid="id", day="", deals=())
    stamp = datetime(2026, 12, 2, 1, tzinfo=timezone.utc) if adapter is ShioajiUSBroker else datetime(
        2026, 11, 30, 17, tzinfo=timezone.utc)
    if field == "order.trade_date":
        tr.order.trade_date = DAY
    else:
        setattr(tr.status, field, {"order_ts": int(stamp.timestamp()) * 10**9, "order_datetime": stamp}.get(field, DAY))
    assert broker._parse_trade_to_update(tr).trade_date_ymd == DAY
    tr.status.order_datetime = stamp
    tr.order.trade_date = DAY.replace("-", "")
    tr.status.canonical_trade_date = "bad"
    inferred = broker._parse_trade_to_update(tr)
    assert inferred.trade_date_ymd == DAY and not inferred.identity_conflict
    tr.status.canonical_trade_date = "2026-11-30"
    bad = broker._parse_trade_to_update(tr)
    assert bad.identity_conflict and bad.status == "unknown"


def test_us_premarket_and_exchange_replay_cannot_endorse_spike(rig, monkeypatch):
    broker = ShioajiUSBroker(AppSettings(), rig.md)
    now = datetime(2026, 12, 1, 14, 30, 2, tzinfo=timezone.utc)
    monkeypatch.setattr(time, "time", lambda: now.timestamp())
    raw = NS(code="SMH", session="PreMarket", open=100, close=94, reference=100,
             datetime=now, exchange_datetime=now - timedelta(seconds=3))
    broker._on_us_tick(raw)
    old = broker._snap_cache["SMH"]
    assert not old[1].rth_session_ready
    raw.session, raw.close = "Regular", 88
    raw.exchange_datetime = now - timedelta(seconds=1)
    broker._on_us_tick(raw)
    raw.datetime += timedelta(seconds=1)
    broker._on_us_tick(raw)
    raw.exchange_datetime = "invalid"
    broker._on_us_tick(raw)
    raw.exchange_datetime, raw.updates_last = now, False
    broker._on_us_tick(raw)
    assert broker._snap_cache["SMH"] == old
    raw.updates_last = True
    broker._on_us_tick(raw)
    q = broker._snap_cache["SMH"][1]
    assert q.rth_session_ready and q.price == 88 and q.timestamp == now.isoformat()


@pytest.mark.parametrize("age", [None, 901, 1200, 900])
def test_tw_source_age_and_locked_limit_exit(tw, monkeypatch, age):
    broker = ShioajiTWBroker(AppSettings(), tw.md)
    now = datetime(2026, 12, 1, 3, tzinfo=timezone.utc)
    monkeypatch.setattr(time, "time", lambda: now.timestamp())
    monkeypatch.setattr(tw.eng, "broker", broker)
    monkeypatch.setattr(tw.eng, "_is_paper_broker", lambda: False)
    monkeypatch.setattr(broker, "get_price_limits", lambda _: (90, 110))
    monkeypatch.setattr(broker, "quote_liveness", lambda _: QuoteLiveness(stream_alive=True, symbol_session_today=True))
    raw = NS(code="2330", close=92, open=100, datetime=now - timedelta(seconds=age) if age else None)
    q = broker._parse_snapshot_quote("2330", raw)
    broker._on_tw_tick(raw)
    tick = broker._snap_cache["2330"][1]
    assert q.is_stale == tick.is_stale == (age != 900)
    if not age:
        assert not q.timestamp and not tick.timestamp
    assert bool(broker._last_stream_mono) == (age == 900)
    assert tw.eng._is_quote_tradable(q.model_copy(update={"is_stale": False})) == (age == 900)
    broker._contract_cache["2330"] = NS(code="2330", limit_down=90, limit_up=110)
    monkeypatch.setattr(broker, "_contract_limits_fresh_today", lambda c: True)
    for px in (90, 92, 110):
        raw.open, raw.sell_price, raw.buy_price = 0, (px if px == 90 else 0), (px if px == 110 else 0)
        locked = broker._parse_snapshot_quote("2330", raw)
        assert tw.eng._is_quote_exit_tradable(locked) == (age == 900 and px != 92)


def test_cached_and_new_quotes_respect_stream_halts(rig):
    us = ShioajiUSBroker(AppSettings(), rig.md)
    raw = NS(code="SMH", open=100, close=100, reference=100, ts=time.time())
    for raw.code in ("SMH", "AMD"):
        us._on_us_tick(raw)
    us._on_us_halt(NS(scope="symbol", code="AMD", is_halted=True))
    us._on_us_halt(NS(scope="market", is_halted=True))
    assert len(us._snap_cache) == 2 and all(q.is_halted for _, q in us._snap_cache.values())
    raw.code = "QQQ"
    assert us._parse_snapshot_quote("QQQ", raw).is_halted
    us._on_us_halt(NS(scope="market", is_halted=False))
    raw.code = "AMD"
    assert us._parse_snapshot_quote("AMD", raw) is None  # pre-resume quote
    raw.ts = time.time() + 1
    assert us._parse_snapshot_quote("AMD", raw).is_halted
    assert not us._snap_cache["SMH"][1].is_halted
    tw_broker = ShioajiTWBroker(AppSettings(), rig.md)
    tick = NS(code="2330", close=100, open=100, suspend=True, datetime=datetime.now(timezone.utc))
    tw_broker._on_tw_tick(tick)
    tick.suspend = False
    assert tw_broker._parse_snapshot_quote("2330", tick).is_halted
    tick.datetime += timedelta(seconds=1)
    tw_broker._on_tw_tick(tick)
    assert not tw_broker._parse_snapshot_quote("2330", tick).is_halted


@pytest.mark.parametrize("change", [dict(trade_date_ymd="2026-11-30"), dict(trade_date_ymd=""),
                                    dict(action="SELL"), dict(symbol="X"), dict(order_qty=3)])
def test_kill_switch_only_skips_matching_terminal(rig, monkeypatch, change):
    row = order(rig, status="needs_review")
    terminal = replace(submitted(row), status="cancelled", trade_date_ymd=DAY, cancel_quantity=row.quantity)
    live = replace(terminal, **change)
    install_poll(rig, monkeypatch, lambda ids: {row.broker_order_id: live})
    assert row in rig.eng._list_cancellable_orders()
    live = terminal
    assert row not in rig.eng._list_cancellable_orders()


def test_alert_and_price_dispute_have_actionable_text(rig, monkeypatch):
    seed(rig, "bot")
    bot = rig.db.get_bot("bot")
    q = rig.eng.broker.get_quote("SMH").model_copy(update={"is_halted": True, "rth_session_ready": False})
    monkeypatch.setattr(rig.eng.broker, "get_quote", lambda _: q)
    monkeypatch.setattr(rig.eng, "get_market_session", lambda: _frozen_session("rth", DAY))
    rig.eng._untradable_rth_since[bot.id] = time.monotonic() - 360
    alert = next(e for e in rig.eng.evaluate_bot(bot) if e["event"] == "quote_untradable_alert")
    assert "自動恢復" in alert["reason"] and "券商" in alert["reason"]
    row = order(rig, qty=10, limit=110)
    update = snapshot(ShioajiUSBroker, row, [(3, 100)], avg_price=101)
    event = send(rig, replace(update, message="PartFilled"))
    assert "重新核對" in event["reason"]
    text = alert["reason"] + current(rig, row).note + update.message
    for token in ("rth_session_ready", "source=", "stale", "halted", "PartFilled"):
        assert token not in text


@pytest.mark.parametrize("b_before", [True, False])
@pytest.mark.parametrize("reacquire_a", [True, False])
def test_historical_basket_flat_depends_on_all_execution_times(rig, b_before, reacquire_a):
    seed(rig, "basket", 10, 1000)
    bot = rig.db.get_bot("basket")
    bot.auto_reset_cycle = True
    bot.etf_constituents.append(BotETFConstituent(symbol="QQQ", target_weight_pct=0))
    rig.db.save_bot(bot)
    late = order(rig, "SELL", qty=10, limit=105, owner="basket", name="sale")
    if reacquire_a:
        settle(rig, order(rig, qty=10, limit=110, owner="basket"), 2, 110)
    b = other_symbol(rig, order(rig, qty=1, limit=100, name="b", owner="basket"))
    settle(rig, b, 0 if b_before else 3, 100)
    assert current(rig, b).status == "filled"
    before = total_cash(rig)
    settle(rig, late, 1, 105)
    assert current(rig, late).status == "filled"
    bot = rig.db.get_bot("basket")
    assert bot.total_shares == 1 + 10 * reacquire_a
    assert bot.cycle_count == current(rig, b).cycle_count == (1 if b_before else 2)
    assert total_cash(rig) == before + 1050
    if not b_before:
        assert bot.total_cost_basis == 100 + 1100 * reacquire_a
        assert bot.realized_profit_usd == 50
        assert current(rig, late).cycle_count == 1


@pytest.mark.parametrize("owner", ["bot", "basket"])
def test_previous_cycle_formal_sale_updates_only_realized_and_cash(rig, monkeypatch, owner):
    seed(rig, owner, 10, 1000)
    rig.db.save_bot(rig.db.get_bot(owner).model_copy(update={"auto_reset_cycle": True}))
    sale = order(rig, "SELL", qty=10, limit=105, owner=owner, name="sell")
    monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: DAY + "T15:00:02+00:00")
    report(rig, sale, 10, 105, tentative=True, fee=2)
    assert rig.db.get_bot(owner).cycle_count == 2
    new = order(rig, qty=10, limit=110, owner=owner)
    new.cycle_count = 2
    rig.db.save_order(new)
    settle(rig, new, 3, 110)
    assert position(rig, owner).total_cost_basis == 1100
    cash = total_cash(rig)
    final = observe(sale, deal(1, qty=10, price=106))
    for _ in range(2):
        rig.eng._process_single_order_update(final, manual_fee_override=1)
    fixed = current(rig, sale)
    assert fixed.status == "filled" and not fixed.tentative_fill_price
    assert (fixed.fill_price, fixed.booked_fee_usd, fixed.booked_realized_profit_usd) == (106, 1, 59)
    assert rig.db.list_order_fills(sale.id)[0]["created_at"].startswith(DAY + "T15:00:01.")
    assert total_cash(rig) == pytest.approx(cash + 11)
    bot = rig.db.get_bot(owner)
    assert (bot.total_shares, bot.total_cost_basis, bot.realized_profit_usd, bot.cycle_count) == (10, 1100, 59, 2)


@pytest.mark.parametrize("resolution", ["manual", "poll", "retry"])
def test_user_cancel_survives_reconciliation_and_restart(basket, monkeypatch, tmp_path, resolution):
    item = enqueue(basket, 1100)
    basket.responses.append(("unknown", "timeout"))
    basket.flush()
    child, = basket.db.find_orders_by_comp_id(item.id)
    assert child.quantity == 1000 and child.etf_basket_id == item.etf_basket_id
    assert basket.db.get_compensation_order(item.id).wait_code == "unknown_reconcile"
    basket.eng.cancel_custom_etf_compensations("wave")
    db = Database(tmp_path / "test.db")
    eng = type(basket.eng)(db, basket.md, auto_connect=False)
    assert db.get_kv("comp_rem_cancelled:" + item.id)
    assert db.get_order_by_id(child.id) in db.list_reserved_orders()
    if resolution == "manual":
        u = replace(submitted(child), status="cancelled", trade_date_ymd=DAY, cancel_quantity=1000)
        monkeypatch.setattr(eng, "_is_paper_broker", lambda: False)
        monkeypatch.setattr(eng.broker, "sync_open_orders", lambda ids: {child.broker_order_id: u})
        assert eng.resolve_review_order(child.id, "mark_cancelled")["broker_verified_unfilled"]
    else:
        child.status = "rejected" if resolution == "retry" else "cancelled"
        if resolution == "retry":
            child.reject_category = "rate_limited"
        db.save_order(child)
    eng._reconcile_unknown_etf_comps()
    assert not db.get_compensation_order(item.id).wait_code
    assert not db.get_compensation_order(item.id + "-rem")
    assert not db.get_compensation_order(item.id + "-retry")


def test_compensation_children_keep_basket_id(basket):
    item = enqueue(basket, 1100)
    basket.flush()
    children = basket.db.find_orders_by_comp_id(item.id)
    assert sorted(c.quantity for c in children) == [100, 1000]
    assert all(c.etf_basket_id == "r19" and c.comp_id == item.id for c in children)


@pytest.mark.parametrize("tentative", [False, True])
def test_us_fractional_deals_book_whole_boundaries_at_latest_time(rig, tentative):
    row = order(rig, qty=4, limit=110)
    if tentative:
        report(rig, row, 4, 110, tentative=True)
    u = observe(row, deal(3, qty=1, price=101), deal(1, qty=.5, price=99), deal(2, qty=2.5, price=100))
    send(rig, u)
    assert current(rig, row).status == "filled" and not current(rig, row).tentative_fill_price
    rows = rig.db.list_order_fills(row.id)
    assert [(f["delta_qty"], f["notional_usd"], f["deal_seq"]) for f in rows] == [(3, 299.5, "2"), (1, 101, "3")]
    assert rows[0]["created_at"].startswith(DAY + "T15:00:02.")
    assert current(rig, row).cum_filled_value_usd == 400.5
    assert rig.db.booked_fills_match(current(rig, row))


def test_fractional_groups_in_poll_and_noninteger_rejection(rig, poll):
    row = order(rig, qty=3, limit=110)
    first = deal(1, qty=Decimal(".5"), price=98)
    assert not order_evidence.fill_slices(row, observe(row, first))
    u = observe(row, first, deal(3, qty=Decimal("2.5"), price=100))
    other = other_symbol(rig, order(rig, qty=1, limit=105, name="other"))
    poll(u, observe(other, deal(2, qty=1, price=101)))
    assert current(rig, row).status == "filled" and current(rig, row).notional_usd == 299
    assert [f["deal_seq"] for f in rig.db.us_fee_rows({DAY[:7]})] == ["2", "3"]


def test_only_legacy_fill_schemas_install_nonnegative_fee_triggers(tmp_path):
    fresh = Database(tmp_path / "new.sqlite")
    query = "SELECT name FROM sqlite_master WHERE type='trigger' AND name LIKE 'trg_order_fills_fee_nonneg_%'"
    with fresh.atomic() as conn:
        ddl = conn.execute("SELECT sql FROM sqlite_master WHERE name='order_fills'").fetchone()[0]
        assert "CHECK (fee_usd >= 0)" in ddl and not conn.execute(query).fetchall()
    path = tmp_path / "old.sqlite"
    with sqlite3.connect(tmp_path / "old_paper.sqlite") as conn:
        conn.execute(ddl.replace("CHECK (fee_usd >= 0)", ""))
    Database(path)
    old = Database(path)
    with old.atomic() as conn:
        assert {r[0] for r in conn.execute(query)} == {
            "trg_order_fills_fee_nonneg_ins", "trg_order_fills_fee_nonneg_upd"}
        insert = """INSERT INTO order_fills(id,order_id,broker_order_id,symbol,action,delta_qty,
                    cum_filled_qty,fill_price,notional_usd,fee_usd,created_at)
                    VALUES('f','o','b','X','BUY',1,1,10,10,?,?)"""
        with pytest.raises(sqlite3.IntegrityError, match="fee_usd"):
            conn.execute(insert, (-.01, DAY))
        conn.execute(insert, (0, DAY))
        with pytest.raises(sqlite3.IntegrityError, match="fee_usd"):
            conn.execute("UPDATE order_fills SET fee_usd=-1")


@pytest.mark.parametrize("error", ["rate_limited", "system_maintenance"])
@pytest.mark.parametrize("leg", ["manual_bot", "tranche"])
def test_tw_bot_split_retries_only_the_rejected_remainder(tw, monkeypatch, error, leg):
    seed(tw, "bot", 0, 0)
    tw.md.set_override("SMH", 100)
    if leg == "tranche":
        bot = tw.db.get_bot("bot")
        bot.tranches = [TrancheState(index=1, weight_pct=100, drop_pct=0, trigger_price=100,
                                     allocated_usd=120000, planned_shares=1100)]
        tw.db.save_bot(bot)
    parent = QueuedCompensationOrder(id="split", source="bot", bot_id="bot", leg_type=leg, leg_index=1,
                                     symbol="SMH", action="BUY", quantity=1100, tif="ROD",
                                     reason="test", original_trigger_price=100)
    tw.db.save_compensation_order(parent)
    calls = []

    def place(req, **kw):
        calls.append(req.quantity)
        if len(calls) == 2:
            return BrokerOrderResult("", "rejected", None, 0, 0, error_code=error)
        return BrokerOrderResult(str(len(calls)), "submitted", None, 0, 0)

    monkeypatch.setattr(tw.eng.broker, "place_order", place)
    tw.eng.process_compensation_queue(force_simulate_open=True)
    assert calls == [1000, 100]
    assert tw.db.get_compensation_order("split").status == "executed"
    rem = tw.db.get_compensation_order("split-rem")
    assert rem.quantity == 100 and rem.status == "queued" and rem.wait_code == "reject_wait"
    assert rem.retry_count == 1 and rem.next_retry_at
    tw.eng.process_compensation_queue(force_simulate_open=True)
    assert calls == [1000, 100]
    due = datetime.fromisoformat(rem.next_retry_at) + timedelta(seconds=1)
    monkeypatch.setattr(tw.eng, "_now_utc", lambda: due)
    tw.eng.process_compensation_queue(force_simulate_open=True)
    assert calls == [1000, 100, 100]
    assert tw.db.get_compensation_order("split-rem").status == "executed"
    assert sum(o.quantity for o in tw.db.list_reserved_orders()) == 1100


@pytest.mark.parametrize("status", ["needs_review", "unknown", "pending_submit"])
def test_unresolved_split_is_not_a_failed_submission(tw, status):
    row = order(tw, qty=100, status=status)
    leg = dict(event="order_" + status, order=row.model_dump())
    receipt = tw.eng._manual_split_receipt([leg], 100)
    assert receipt["failed_quantity"] == 0 and receipt["uncertain_quantity"] == 100
    assert receipt["unknown"] and not receipt["sent_quantity"]
    assert spot_receipt.summarize(tw.eng, [row], 100)["failed_quantity"] == 0


@pytest.mark.parametrize("result", ["submitted", "filled", "rejected", "unknown"])
def test_manual_tw_sell_commits_today_before_scheduling_tomorrow(tw, monkeypatch, result):
    seed(tw, "bot", 200, 20000)
    tw.md.set_override("SMH", 100)
    monkeypatch.setattr(tw.eng, "_t0_locked", lambda **kw: 100)
    calls = []

    def place(req, **kw):
        calls.append(req.quantity)
        assert not tw.db.list_compensation_orders()
        return BrokerOrderResult("sale", result, 100 if result == "filled" else None, 0, 0)

    monkeypatch.setattr(tw.eng.broker, "place_order", place)
    receipt = tw.eng.place_manual_bot_order("bot", "SELL", 200, "today")
    assert calls == [100]
    if result in ("rejected", "unknown"):
        assert not tw.db.list_compensation_orders() and "t1_compensation" not in receipt
    else:
        comp, = tw.db.list_compensation_orders()
        assert comp.quantity == receipt["t1_queued_quantity"] == 100
        assert comp.id == receipt["t1_compensation"]["id"] and comp.target_et_date > DAY
        replay = tw.eng.place_manual_bot_order("bot", "SELL", 200, "today")
        assert replay["t1_compensation"]["id"] == comp.id and calls == [100]


def bot_basket(basket, qty, other=0):
    seed(basket, "basket", qty, 100 * qty)
    bot = basket.db.get_bot("basket")
    bot.custom_etf_id = "wave"
    bot.symbol = "WAVE"
    bot.etf_constituents[0].symbol = "2317"
    bot.etf_constituents.append(BotETFConstituent(symbol="2330", target_weight_pct=0, shares=other,
                                                avg_cost=100 if other else 0, total_cost_basis=other * 100))
    bot.total_shares += other
    bot.total_cost_basis += other * 100
    return basket.db.save_bot(bot)


def test_etf_bot_split_preserves_both_exchange_orders(basket):
    bot_basket(basket, 1100)
    basket.responses.extend([("submitted", ""), ("rejected", "券商拒單")])
    receipt = basket.eng.place_manual_bot_order("basket", "SELL", idempotency_key="split")
    assert [(l["status"], l["quantity"]) for l in receipt["legs"]] == [("submitted", 1000), ("rejected", 100)]
    assert receipt["sent_quantity"] == 1000 and receipt["partial_failure"]
    assert receipt["submitted_count"] == receipt["rejected_count"] == 1
    assert len(basket.db.list_reserved_orders()) == 1
    assert basket.eng.place_manual_bot_order("basket", "SELL", idempotency_key="split")["idempotent_replay"]
    assert len(basket.calls) == 2


@pytest.mark.parametrize("other", [0, 100, 200])
def test_etf_bot_manual_exit_uses_only_held_healthy_quotes(basket, monkeypatch, other):
    bot_basket(basket, 100, other)
    get = basket.eng.broker.get_quote

    def quote(symbol):
        if symbol == "2330":
            assert other > 0
            if other == 200:
                raise TimeoutError
            return get(symbol).model_copy(update={"is_halted": True, "is_stale": True})
        return get(symbol)

    monkeypatch.setattr(basket.eng.broker, "get_quote", quote)
    receipt = basket.eng.place_manual_bot_order("basket", "SELL", sell_ratio_pct=100)
    assert receipt["submitted_count"] == 1
    assert [req.symbol for req in basket.calls] == ["2317"]


def test_etf_bot_initial_cancel_is_terminal(basket, monkeypatch):
    bot_basket(basket, 100)

    def place(req, **kw):
        u = BrokerOrderUpdate("sale", req.symbol, "SELL", "cancelled", req.quantity,
                              trade_date_ymd=DAY, cancel_quantity=req.quantity)
        return BrokerOrderResult("sale", "submitted", None, 0, 0, initial_update=u)

    monkeypatch.setattr(basket.eng.broker, "place_order", place)
    monkeypatch.setattr(basket.eng, "_order_session_closed", lambda *_: False)
    receipt = basket.eng.place_manual_bot_order("basket", "SELL")
    assert receipt["cancelled_count"] == 1 and receipt["submitted_count"] == 0
    assert receipt["legs"][0]["status"] == "cancelled"
    assert basket.db.get_order_by_broker_id("sale").status == "cancelled"
    assert not basket.db.list_reserved_orders()


@pytest.mark.parametrize("action", ["BUY", "SELL"])
def test_zero_size_etf_legs_never_veto_live_preview_or_submission(basket, monkeypatch, action):
    if action == "SELL":
        inventory(basket, 20)
        etf = basket.db.get_custom_etf("wave")
        etf.constituents[1].shares = 5
        basket.db.save_custom_etf(etf)
        monkeypatch.setattr(basket.eng, "_t0_locked", lambda **kw: 5 if kw.get("symbol") == "2330" else 0)
    else:
        basket.md.set_override("2330", 50000)
    eng = basket.eng
    get = eng.broker.get_quote
    monkeypatch.setattr(eng.broker, "get_quote", lambda s: get(s).model_copy(update={
        "is_stale": s == "2330", "is_override": False, "source": "shioaji_tw", "rth_session_ready": True}))
    monkeypatch.setattr(eng, "_is_paper_broker", lambda: False)
    monkeypatch.setattr(eng, "_uses_simulated_cash", lambda: True)
    args = dict(budget_usd=5000) if action == "BUY" else dict(sell_ratio_pct=100)
    req = TradeCustomETFRequest(action=action, tif="ROD", **args)
    plan = eng.preview_custom_etf_trade("wave", req)
    assert plan["executable_legs_count"] == 1 and not plan["has_untradable_quotes"]
    assert not next(r for r in plan["legs"] if r["symbol"] == "2330")["planned_shares"]
    eng.trade_custom_etf("wave", req, "zero-leg")
    assert [r.symbol for r in basket.calls] == ["2317"]
