"""Wave R26. Use isolated SQLite ledgers and local SDK observations only."""
import json
import time
from dataclasses import replace
from datetime import datetime, timezone
from types import SimpleNamespace

import pytest

from backend.brokers.base import BrokerOrderResult, BrokerOrderUpdate, BrokerSettlement
from backend.brokers.shioaji_common import stage_snapshots
from backend.brokers.shioaji_tw import ShioajiTWBroker, _settlement_row
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.engine import etf_execution, order_evidence, spot_receipt, strategy_engine, tw_settlement
from backend.engine.fill_accounting import InconsistentFill, valid_attribution
from backend.engine.order_review import ReviewConflict, fee_versions
from backend.models import AppSettings, QueuedCompensationOrder
from backend.tests.test_custom_etf import _frozen_session
from backend.tests.test_tw_monthly_fee_reconcile import _make_tw_live_engine
from backend.tests.test_wave18_parity import order, report, rig, seed, total_cash
from backend.tests.test_wave19_parity import basket, current, enqueue, http, send, snapshot, submitted, tw
from backend.tests.test_wave20_parity import DAY
from backend.tests.test_wave21_parity import book, sdk_trade
from backend.tests.test_wave22_parity import bank, deal, fees, observe, poll, slices
from backend.tests.test_wave24_parity import manual_buy, other_symbol
from backend.tests.test_wave25_parity import pause_basket, tw_report


@pytest.mark.parametrize("adapter", [ShioajiTWBroker, ShioajiUSBroker])
@pytest.mark.parametrize("intent", ["kill", "retry", "background", "ordinary"])
def test_p0_01_price_dispute_lock_survives_real_adapter_cancel(rig, monkeypatch, adapter, intent):
    row = order(rig, qty=10, limit=110)
    send(rig, snapshot(adapter, row, [(3, 100)]))
    before = total_cash(rig)
    trade = sdk_trade(adapter, oid=row.broker_order_id, symbol=row.symbol, lot="IntradayOdd",
                      lots=10, deals=((3, 100),))
    trade.status.status = "PartFilled"
    trade.status.avg_price = 101
    calls = []
    broker = adapter(AppSettings(), rig.md)
    broker._connected = True
    broker._api = SimpleNamespace(cancel_order=lambda arg: calls.append(arg))
    broker.is_healthy = lambda: True

    def refresh():
        stage_snapshots(broker, [trade])
        return True, [trade]

    broker._refresh_broker_trades = refresh
    monkeypatch.setattr(rig.eng, "broker", broker)
    monkeypatch.setattr(rig.eng, "get_market_session", lambda: _frozen_session("rth", DAY))
    monkeypatch.setattr(rig.eng, "_run_session_closeout", lambda: [])
    monkeypatch.setattr(rig.eng, "_order_session_closed", lambda o: False)
    update = broker.get_order_status(row.broker_order_id)
    assert update.price_conflict and update.price_conflict_working and not update.deal_conflict
    send(rig, update)
    assert current(rig, row).status == "needs_review"
    if intent == "kill":
        rig.eng.emergency_cancel_all_open_orders("急停")
    elif intent == "retry":
        rig.eng.cancel_order_by_id(row.id)
    elif intent == "background":
        rig.db.save_order(current(rig, row).model_copy(update={"user_cancel_requested": True}))
        rig.eng.sync_broker_orders()
    else:
        rig.eng._request_cancel_order(current(rig, row), "一般撤單")
    assert calls == ([] if intent == "ordinary" else [trade])
    assert current(rig, row).tentative_fill_price and total_cash(rig) == before
    assert rig.db.get_kv("price_conflict:" + row.id) == "corroboration"
    assert current(rig, row) in rig.db.list_reserved_orders()


@pytest.mark.parametrize("bad", [
    dict(symbol="QQQ"), dict(trade_date_ymd=""), dict(order_qty=20), dict(deal_conflict=True),
    dict(deal_data_anomaly=True), dict(identity_conflict=True), dict(status="cancelled"),
    dict(status="filled"), dict(unverified_cancel=True), dict(filled_qty=10), dict(has_fractional_fill=True),
])
def test_p0_01_no_waiver_for_unproven_or_terminal_report(rig, bad):
    row = order(rig, qty=10, limit=110)
    update = snapshot(ShioajiUSBroker, row, [(3, 100)], avg_price=101)
    send(rig, update)
    locked = current(rig, row)
    assert rig.eng._cancel_owned(locked, update, force_through_price_conflict=True)
    assert not rig.eng._cancel_owned(locked, replace(update, **bad), force_through_price_conflict=True)


@pytest.mark.parametrize("side", ["BUY", "SELL"])
@pytest.mark.parametrize("branch", ["off_hours", "disposition", "regular"])
def test_p0_02_restart_recovers_split_before_any_new_scheduling(tw, tmp_path, monkeypatch, side, branch):
    seed(tw, "bot", 1100, 110000)
    child = order(tw, side, qty=1000, owner="bot", limit=100)
    child.idempotency_key = "key_one|twleg|0"
    tw.db.save_order(child)
    report(tw, child, 1000, 100)
    db = type(tw.db)(tmp_path / "test.db")
    engine = type(tw.eng)(db, tw.md, auto_connect=False)
    monkeypatch.setattr(engine, "_must_queue_for_rth", lambda *a: branch == "off_hours")
    monkeypatch.setattr(engine, "_disposition_blocks_buy", lambda *a: branch == "disposition")
    monkeypatch.setattr(engine.broker, "place_order", lambda *a, **kw: pytest.fail("duplicate dispatch"))
    result = engine.place_manual_bot_order("bot", side, 1100, "key_one")
    assert result["idempotent_replay"] and result["sent_quantity"] == 1000
    assert result["failed_quantity"] == 100 and result["split_orders"][0]["id"] == child.id
    assert not db.list_compensation_orders() and len(db.list_orders()) == 1


@pytest.mark.parametrize("suffix", ["", "|t1"])
def test_p0_02_receipt_precedes_offhours_after_restart(tw, suffix):
    tw.db.save_idempotency_result("r26-parent" + suffix, {"kind": "manual_bot", "result": {"queued": True}})
    assert tw.eng.place_manual_bot_order("bot", "SELL", 100, "r26-parent") == {
        "queued": True, "idempotent_replay": True}
    assert not tw.db.list_compensation_orders()


@pytest.mark.parametrize("offset", [None, -1, 6, 1.5, True, "bad"])
def test_p0_03_no_double_credit_when_settlement_cannot_be_dated(tw, monkeypatch, offset):
    broker = ShioajiTWBroker(AppSettings(shioaji_simulation=False), tw.md)
    broker._connected = True
    broker._tw_account = SimpleNamespace(account_type="S", broker_id="test", account_id="mock", signed=True)
    raw = SimpleNamespace(amount=50000, T=offset, date="2026-02-30")
    broker._api = SimpleNamespace(account_balance=lambda _: SimpleNamespace(acc_balance=200000),
                                  settlements=lambda _: [raw])
    balance = broker.get_account_balance()
    assert balance is not None and not balance.settlement_verified
    monkeypatch.setattr(tw.eng, "_uses_simulated_cash", lambda: False)
    cash = total_cash(tw)
    with pytest.raises(ValueError, match="未交割款"):
        tw.eng._apply_verified_broker_balance_sync_locked(balance)
    with pytest.raises(ValueError, match="日期"):
        tw_settlement.combined_payable(tw.db, bank(200000, settlement_rows=(
            BrokerSettlement(amount=50000, t_day=offset),)), tw.eng._now_utc())
    assert total_cash(tw) == cash
    raw.T = 1
    assert broker.get_account_balance().settlement_verified


@pytest.mark.parametrize("values", [dict(amount=1, T=0), dict(amount=-1, T="5"),
                                    dict(amount=1, date="2026/12/01"), dict(amount=0)])
def test_p0_03_valid_settlement_keys_and_undated_zero(values):
    assert _settlement_row(SimpleNamespace(**values)).amount == values["amount"]


@pytest.mark.parametrize("label", ["2026-12-03", ""])
def test_p1_02_zero_placeholder_preserves_t1_debit(tmp_path, monkeypatch, label):
    balance = bank(200000, settlement_rows=(BrokerSettlement(label, 0, 1),))
    db, eng, broker = _make_tw_live_engine(tmp_path, balance)
    db.require_new_order_fill("buy", "buy", "2330", "BUY", 500, 500, 100, 50000, 0, DAY + "T02:00:00+00:00")
    monkeypatch.setattr(eng, "_now_utc", lambda: datetime(2026, 12, 2, 4, tzinfo=timezone.utc))
    monkeypatch.setattr(eng, "reconcile_positions", lambda: {})
    result = tw_settlement.combined_payable(db, balance, eng._now_utc())
    assert result.recorded == 50000 and result.net_for_reconcile == -50000
    assert eng.apply_broker_cash_sync()["new_broker_cash_usd"] == 150000
    assert db.get_pools().broker_cash_usd == 150000


@pytest.mark.parametrize("schema", ["python", "cpp", "mixed"])
def test_p0_04_p1_14_late_fill_never_refunds_lower_rate(rig, poll, schema):
    fees(rig, monthly_fee_cap_usd=10, overflow_fee_rate_pct=2, overflow_min_fee_usd=0)
    b = order(rig, name="b", qty=6, limit=100)
    first = deal(2, qty=5)
    poll(observe(b, first))
    fees(rig, monthly_fee_cap_usd=10, overflow_fee_rate_pct=1, overflow_min_fee_usd=0)
    poll(observe(b, first, deal(3, qty=1)))
    assert slices(rig, b) == [9.81, 0]
    before = total_cash(rig)
    if schema != "python":
        for i, row in enumerate(rig.db.list_order_fills(b.id)):
            key = "us_fee_settings:" + row["id"]
            data = rig.db.get_kv(key)
            if i == 0:
                rig.db.set_kv("order_us_fee_settings:" + b.id, data)
            if i or schema == "cpp":
                rig.db.set_kv("fill_us_fee_settings:" + row["id"], data)
            rig.db.delete_kv(key)
    a = other_symbol(rig, order(rig, name="a", qty=1, limit=10))
    poll(observe(a, deal(1, qty=1, price=10)))
    assert slices(rig, b) == [10, 0] and current(rig, b).booked_fee_usd == 10
    assert total_cash(rig) == round(before - 10.01 - .19, 2)
    assert rig.db.booked_fills_match(current(rig, b))
    rates = fee_versions(rig.db.us_fee_rows({"2026-12"}), required={b.id})
    assert [v.overflow_fee_rate_pct for v in rates.values()] == [2, 1]


def test_p0_04_p1_14_reversal_restores_nonnegative_cpp_fee_slices(rig, monkeypatch):
    monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: DAY + "T15:00:01+00:00")
    fees(rig, monthly_fee_cap_usd=1000, overflow_min_fee_usd=0, overflow_fee_rate_pct=2)
    a = book(rig, order(rig, qty=10, limit=100), 10, 100)
    a.tentative_fill_price = True
    rig.db.save_order(a)
    marked = rig.eng.resolve_review_order(a.id, "mark_filled", fill_price=99)
    b = other_symbol(rig, order(rig, name="b", qty=6, limit=100))
    monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: DAY + "T15:00:02+00:00")
    book(rig, b, 5, 100)
    fees(rig, monthly_fee_cap_usd=1000, overflow_min_fee_usd=0, overflow_fee_rate_pct=1)
    book(rig, b, 6, 100)
    for i, f in enumerate(rig.db.list_order_fills(b.id)):
        key = "us_fee_settings:" + f["id"]
        if not i:
            rig.db.set_kv("order_us_fee_settings:" + b.id, rig.db.get_kv(key))
        rig.db.set_kv("fill_us_fee_settings:" + f["id"], rig.db.get_kv(key))
        rig.db.delete_kv(key)
    assert slices(rig, b) == [9.81, 0]
    rig.eng.reverse_manual_fill(a.id, expected_revision=marked["order"]["review_revision"])
    assert slices(rig, b) == [10, 0] and rig.db.get_manual_position("QQQ").total_cost_basis == 610


@pytest.mark.parametrize("bad", [-.01, float("inf"), float("nan")])
def test_p0_04_database_and_owner_replay_reject_bad_fees(rig, bad):
    row = order(rig)
    with pytest.raises(InconsistentFill):
        rig.db.record_order_fill(row.id, "a", row.symbol, "BUY", 1, 1, 10, 10, bad)
    report(rig, row, 2, 10)
    f = rig.db.list_order_fills(row.id)[0]
    assert not valid_attribution({**f, "fee_usd": bad})
    with pytest.raises(InconsistentFill):
        rig.db.adjust_order_fills_for_price_correction(row.id, 10, 20, 0, slice_fees={f["id"]: bad})
    assert rig.db.list_order_fills(row.id) == [f]
    with pytest.raises(InconsistentFill):
        rig.db.save_order(row.model_copy(update={"booked_fee_usd": bad}))


@pytest.mark.parametrize("bad", [None, dict(status="submitted"), dict(status="filled"), dict(filled_qty=1),
                                 dict(symbol="QQQ"), dict(trade_date_ymd=""), dict(deal_conflict=True),
                                 dict(unverified_cancel=True), dict(exact_cum_gross=10)])
def test_p1_01_mark_cancelled_requires_fresh_owned_zero_http(rig, http, monkeypatch, bad):
    row = order(rig, status="cancel_pending")
    live = replace(submitted(row), status="cancelled", trade_date_ymd=DAY, sdk_report=True, cancel_quantity=row.quantity)
    poll_result = {} if bad is None else {row.broker_order_id: replace(live, **bad)}
    monkeypatch.setattr(rig.eng, "_is_paper_broker", lambda: False)
    monkeypatch.setattr(rig.eng.broker, "sync_open_orders", lambda ids: poll_result)
    url = f"/api/orders/{row.id}/resolve-review"
    first = http.post(url, json={"action": "mark_cancelled"})
    assert first.status_code == 400 and row in rig.db.list_reserved_orders()
    assert not rig.db.get_kv("broker_verified_unfilled_cancel:" + row.id)
    poll_result[row.broker_order_id] = live
    accepted = http.post(url, json={"action": "mark_cancelled"})
    assert accepted.status_code == 200 and accepted.json()["broker_verified_unfilled"]
    assert rig.db.get_kv("broker_verified_unfilled_cancel:" + row.id) == row.broker_order_id
    assert not rig.db.list_reserved_orders()


def test_p1_03_initial_zero_cancel_counts_whole_dispatch_live_and_on_recovery(tw, monkeypatch):
    seed(tw, "bot", 1100, 110000)
    bot = tw.db.get_bot("bot")
    tw.md.set_override("SMH", 100)
    item = QueuedCompensationOrder(id="split", bot_id=bot.id, source="bot", leg_type="manual_bot",
                                   symbol=bot.symbol, action="SELL", quantity=1100, tif="ROD",
                                   reason="test", original_trigger_price=100)
    tw.db.save_compensation_order(item)
    calls = []

    def place(req, **kwargs):
        calls.append(req.quantity)
        if len(calls) == 1:
            return BrokerOrderResult("full", "filled", 100, 0, 0)
        u = BrokerOrderUpdate("odd", req.symbol, "SELL", "cancelled", req.quantity, trade_date_ymd=DAY, cancel_quantity=req.quantity)
        return BrokerOrderResult("odd", "submitted", None, 0, 0, initial_update=u)

    monkeypatch.setattr(tw.eng.broker, "place_order", place)
    monkeypatch.setattr(tw.eng, "_order_session_closed", lambda *a: False)
    events = tw.eng.process_compensation_queue(force_simulate_open=True)
    assert calls == [1000, 100]
    result = next(e["result"] for e in events if e["event"] == "compensation_executed")
    assert result["event"] == "order_cancelled" and spot_receipt.dispatched_total(result) == 1100
    assert not tw.db.get_compensation_order("split-rem")
    odd = tw.db.get_order_by_broker_id("odd")
    assert odd.status == "cancelled" and not odd.reject_category and not odd.filled_quantity
    assert spot_receipt.dispatched_quantity(odd.model_copy(update={"reject_category": "market_closed"})) == 0
    item.status = "processing"
    tw.db.save_compensation_order(item)
    tw.eng._finalize_comp_with_existing_order(item, odd, DAY)
    assert not tw.db.get_compensation_order("split-rem")
    assert tw.db.get_compensation_order("split").status == "executed"


def test_p1_05_us_spike_requires_advancing_source_time_and_freshness(rig, monkeypatch):
    broker = ShioajiUSBroker(AppSettings(), rig.md)
    now = time.time()
    def quote(price, stamp, **values):
        raw = SimpleNamespace(close=price, code="SMH", ts=stamp, reference=100, open=100, session="Regular", **values)
        return broker._parse_snapshot_quote("SMH", raw)

    for ts in (None, 0, "bad", now - 61, now + 61):
        assert quote(100, ts) is None
    assert quote(90, now - 3) is None
    assert quote(90, now - 3) is None
    assert quote(90, now - 5) is None
    assert quote(90, now - 4) is None
    q = quote(89, now - 2)
    assert q and q.price == 89
    assert datetime.fromisoformat(q.timestamp).timestamp() == pytest.approx(now - 2, abs=.00001)
    broker._snap_cache["SMH"] = (time.monotonic(), q)
    monkeypatch.setattr(time, "time", lambda: now + 60)
    assert broker._effective_snap_ttl("SMH") == 0
    monkeypatch.setattr(rig.eng, "broker", broker)
    assert not rig.eng._is_quote_tradable(q)
    assert not rig.eng._is_quote_exit_tradable(q, _frozen_session("rth", DAY))


def test_p1_05_no_undated_tick_or_snapshot_self_confirmation(rig):
    broker = ShioajiUSBroker(AppSettings(), rig.md)
    raw = SimpleNamespace(code="SMH", close=90, open=100, reference=100, session="Regular")
    broker._on_us_tick(raw)
    assert "SMH" not in broker._snap_cache
    raw.ts = int(time.time() - 3) * 10**9
    assert broker._parse_snapshot_quote("SMH", raw) is None
    broker._on_us_tick(raw)
    assert "SMH" not in broker._snap_cache
    raw.ts += 10**9
    broker._on_us_tick(raw)
    assert broker._snap_cache["SMH"][1].price == 90


@pytest.mark.parametrize("price", [89, 90, 110, 120])
def test_p1_06_tw_limits_apply_after_positive_open(tw, price):
    broker = ShioajiTWBroker(AppSettings(), tw.md)
    broker._contract_cache["2330"] = SimpleNamespace(
        code="2330", reference=100, limit_down=90, limit_up=110, update_date=broker._today_tw_date_str())
    raw = SimpleNamespace(code="2330", open=100, close=price)
    q = broker._parse_snapshot_quote("2330", raw)
    assert (q is not None) == (90 <= price <= 110)
    broker._on_tw_tick(raw)
    assert ("2330" in broker._snap_cache) == (90 <= price <= 110)


@pytest.mark.parametrize("adapter,code", [(ShioajiTWBroker, "2330"), (ShioajiUSBroker, "SMH")])
@pytest.mark.parametrize("field", ["contract", "snapshot", "missing"])
def test_p1_09_single_quote_checks_both_symbols(rig, adapter, code, field, monkeypatch):
    broker = adapter(AppSettings(), rig.md)
    broker._connected = True
    raw = SimpleNamespace(code="" if field == "missing" else "OTHER" if field == "snapshot" else code,
                          close=100, open=100, ts=time.time(), reference=100)
    contract = SimpleNamespace(code="OTHER" if field == "contract" else code)
    broker._api = SimpleNamespace(snapshots=lambda _: [raw])
    getter = "_get_tw_contract" if adapter is ShioajiTWBroker else "_get_us_contract"
    monkeypatch.setattr(broker, getter, lambda *a, **kw: contract)
    fallback = object()
    monkeypatch.setattr(rig.md, "get_raw_quote_no_override", lambda sym: fallback)
    assert broker._get_quote_snapshot_locked(code, time.monotonic()) is fallback
    assert code not in broker._snap_cache


@pytest.mark.parametrize("side", ["BUY", "SELL"])
def test_p1_11_preserve_both_deal_times_before_middle_fill_arrives(rig, poll, side, monkeypatch):
    fees(rig, monthly_fee_cap_usd=100)
    if side == "SELL":
        seed(rig, "spot", 3, 180)
    a = order(rig, side, qty=2, limit=110 if side == "BUY" else 70)
    monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: DAY + "T15:00:00+00:00")
    report(rig, a, 2, 90, tentative=True)
    poll(observe(a, deal(3, qty=1, price=110), deal(1, qty=1, price=70)))
    rows = rig.db.list_order_fills(a.id)
    assert [(f["deal_seq"], f["notional_usd"]) for f in rows] == [("1", 70), ("3", 110)]
    assert [f["created_at"][11:19] for f in rows] == ["15:00:01", "15:00:03"]
    b = other_symbol(rig, order(rig, name="b", qty=1, limit=20))
    poll(observe(b, deal(2, qty=1, price=20)))
    assert slices(rig, b) == [.02]
    assert rig.db.booked_fills_match(current(rig, a))


@pytest.mark.parametrize("market,wrong,right", [
    ("US", "2026-12-01T02:00:00Z", "2026-12-02T00:00:00Z"),
    ("US", "2026-11-30T15:02:00Z", "2026-12-01T15:02:00Z"),
    ("TW", "2026-12-01T16:00:00Z", "2026-12-01T02:00:00Z"),
])
def test_p1_12_each_deal_must_belong_to_the_market_day(rig, monkeypatch, market, wrong, right):
    monkeypatch.setattr(type(rig.eng), "market", property(lambda self: market))
    row = order(rig, qty=2, limit=110)
    report_fn = tw_report if market == "TW" else observe
    first = deal(1, qty=1, time=right)
    bad = report_fn(row, first, deal(2, qty=1, time=wrong))
    assert not order_evidence.fill_slices(row, bad)
    before = total_cash(rig)
    send(rig, bad)
    assert current(rig, row).status == "needs_review" and not rig.db.list_order_fills(row.id)
    assert total_cash(rig) == before
    send(rig, report_fn(row, first, deal(2, qty=1, time=right)))
    assert current(rig, row).status == "filled" and len(rig.db.list_order_fills(row.id)) == 2


@pytest.mark.parametrize("last", [dict(event="order_needs_review"), dict(event="order_unknown"),
                                   dict(order={"status": "needs_review"}), dict(order={"status": "unknown"}),
                                   dict(status="unknown")])
def test_p1_17_http_scans_every_leg_even_with_clean_parent(rig, http, monkeypatch, last):
    receipt = dict(event="order_submitted", order=dict(status="submitted"),
                   split_results=[dict(event="order_submitted"), last])
    monkeypatch.setattr(rig.eng, "place_manual_bot_order", lambda *a, **kw: receipt)
    res = http.post("/api/bots/bot/manual-order", json=dict(action="BUY", quantity=1100, idempotency_key="r26-multi"))
    assert res.status_code == 400 and res.headers["X-Order-Outcome"] == "unknown"
    assert res.json()["unknown"] and res.json()["split_results"] == receipt["split_results"]


def test_p1_17_split_replay_recovers_after_bad_price_is_resolved(tw, http):
    rows = []
    for i, status in enumerate(("submitted", "needs_review")):
        row = order(tw, qty=100 if i else 1000, owner="bot", status=status, name=str(i))
        row.idempotency_key = f"r26-manual|twleg|{i}"
        rows.append(tw.db.save_order(row))
    tw.db.save_idempotency_result("r26-manual", dict(kind="manual_bot", result=dict(unknown=True)))
    body = dict(action="BUY", quantity=1100, idempotency_key="r26-manual")
    reply = http.post("/api/bots/bot/manual-order", json=body)
    assert reply.status_code == 400 and reply.json()["split_results"][1]["order"]["status"] == "needs_review"
    send(tw, replace(submitted(rows[1]), trade_date_ymd=DAY))
    recovered = http.post("/api/bots/bot/manual-order", json=body)
    assert recovered.status_code == 200 and not recovered.json()["unknown"]
    assert recovered.json()["sent_quantity"] == 1100 and len(tw.db.list_orders()) == 2


@pytest.mark.parametrize("queue", [False, True])
def test_p1_18_p1_19_p2_04_cancel_only_unsent_legs_even_while_unknown(basket, queue):
    req, first = pause_basket(basket)
    if queue:
        enqueue(basket, 100)
    result = basket.eng.cancel_custom_etf_compensations("wave")
    assert result["resume_cancelled"] and result["cancelled_count"] == int(queue)
    assert not basket.db.pending_etf_resumes()
    again = basket.eng.cancel_custom_etf_compensations("wave")
    assert not again["resume_cancelled"] and again["cancelled_count"] == 0
    cached = basket.db.get_idempotency_result("w25-original")
    assert not cached["cancelled"] and not cached["resumable"]
    replay = basket.eng.trade_custom_etf("wave", req, "w25-original")
    for receipt in (cached["result"], replay):
        assert not receipt["cancelled"] and receipt["unknown"] and not receipt["resumable"]
        assert receipt["cancelled_count"] == 1 and receipt["legs"][1]["status"] == "cancelled"
        assert receipt["event"] == "custom_etf_traded"
    send(basket, replace(submitted(first), trade_date_ymd=DAY))
    basket.eng._resume_pending_baskets()
    replay = basket.eng.trade_custom_etf("wave", req, "w25-original")
    assert replay["cancelled"] and not replay["unknown"] and len(basket.calls) == 1


def test_p1_18_rebalance_cancelled_buy_does_not_hide_queued_sell(basket):
    a = enqueue(basket, 10)
    a.status = "cancelled_user"
    basket.db.save_compensation_order(a)
    c = enqueue(basket, 20, idx=2)
    c.action = "SELL"
    basket.db.save_compensation_order(c)
    saved = dict(action="REBALANCE", etf_basket_id="r19", aborted_reason="rebalance_sell_failed",
                 legs=[dict(compensation_id=row.id, action=row.action, symbol=row.symbol) for row in (a, c)])
    result = basket.eng._build_custom_etf_queued_replay(basket.etf, saved)
    assert result["queued_count"] == result["cancelled_count"] == 1
    assert result["queued"] and not result["cancelled"] and result["event"] == "custom_etf_queued"
    assert result["legs"][1]["status"] == "queued"
    assert basket.eng.cancel_custom_etf_compensations("wave")["cancelled_count"] == 1
    assert basket.eng._build_custom_etf_queued_replay(basket.etf, saved)["cancelled"]


def test_p1_21_cpp_cancel_marker_releases_only_the_matching_failed_comp(basket):
    item = enqueue(basket, 100)
    basket.responses.append(("unknown", "timeout"))
    basket.flush()
    row = basket.db.get_order_by_broker_id("leg-1")
    row.status, row.user_cancel_requested, row.cancel_attempts = "cancelled", True, 1
    basket.db.save_order(row)
    basket.db.set_kv("review_closed:" + row.id, "1")
    key = "broker_verified_unfilled_cancel:" + row.id
    basket.db.set_kv(key, "not-this-order")
    basket.eng._reconcile_unknown_etf_comps()
    assert basket.eng._etf_order_flags("wave", [])["has_unclear_orders"]
    basket.db.set_kv(key, row.broker_order_id)
    assert etf_execution.confirmed_leg(basket.db, row)
    assert not basket.eng._etf_order_flags("wave", [])["has_unclear_orders"]
    basket.eng._reconcile_unknown_etf_comps()
    saved = basket.db.get_compensation_order(item.id)
    assert saved.status == "executed" and not saved.wait_code and len(basket.calls) == 1


@pytest.mark.parametrize("method", ["apply_broker_cash_sync", "sync_broker_balance_to_pools", "reconcile_positions"])
@pytest.mark.parametrize("side", ["BUY", "SELL"])
def test_p1_22_healthy_resting_orders_allow_sync_after_fresh_poll(tmp_path, monkeypatch, method, side):
    db, eng, broker = _make_tw_live_engine(tmp_path, bank(100000))
    db.save_settings(db.get_settings().model_copy(update={"auto_sync_broker_cash": method == "reconcile_positions"}))
    row = order(SimpleNamespace(db=db), side, qty=100)
    row.broker_type, row.symbol = "shioaji_tw_live", "2330"
    db.save_order(row)
    calls = []
    monkeypatch.setattr(broker, "is_healthy", lambda: True)
    monkeypatch.setattr(broker, "get_account_balance", lambda: calls.append("bank") or bank(100000))
    monkeypatch.setattr(broker, "sync_open_orders", lambda ids: calls.append("poll") or {
        row.broker_order_id: replace(submitted(row), trade_date_ymd=DAY, sdk_report=True,
                                     account_identity=broker.order_account_identity())})
    getattr(eng, method)()
    assert calls[:2] == ["bank", "poll"]
    assert db.get_pools().broker_cash_usd == 100000
    assert db.list_reserved_orders() == [row]


@pytest.mark.parametrize("kind", ["unhealthy", "cancel_pending", "unknown", "pending_submit", "needs_review",
                                   "changed", "missing", "filled", "undated", "processing"])
def test_p1_22_unresolved_or_changed_orders_keep_old_cash(tmp_path, monkeypatch, kind):
    db, eng, broker = _make_tw_live_engine(tmp_path, bank(100000))
    row = order(SimpleNamespace(db=db), status=kind if kind in (
        "cancel_pending", "unknown", "pending_submit", "needs_review") else "submitted")
    if kind == "processing":
        db.save_compensation_order(QueuedCompensationOrder(
            id="working", source="spot", leg_type="spot", symbol="SMH", action="BUY", quantity=10,
            status="processing", reason="test", original_trigger_price=100))
    monkeypatch.setattr(broker, "is_healthy", lambda: kind != "unhealthy")

    def refresh(ids):
        if kind == "changed":
            eng._invalidate_live_balance_cache()
        if kind == "missing":
            return {}
        update = replace(submitted(row), trade_date_ymd="" if kind == "undated" else DAY,
                         account_identity=broker.order_account_identity(),
                         status="filled" if kind == "filled" else "submitted")
        return {row.broker_order_id: update}

    monkeypatch.setattr(broker, "sync_open_orders", refresh)
    before = db.get_pools()
    with pytest.raises(ValueError):
        eng.apply_broker_cash_sync()
    assert db.get_pools() == before


@pytest.mark.parametrize("link", ["linked_order_ids", "linked_comp_id", "order_id", "comp_id"])
@pytest.mark.parametrize("target", [4, 5])
def test_p2_01_triggered_protection_preserves_only_uncovered_quantity(rig, link, target):
    seed(rig, "spot", 4, 400)
    a = manual_buy(rig)
    child = order(rig, "SELL", qty=2, limit=101, name="linked")
    child.comp_id = "linked-comp"
    rig.db.save_order(child)
    guard = dict(status="triggered", target_shares=target, filled_shares=0)
    guard[link] = ([child.id, child.broker_order_id] if link == "linked_order_ids"
                   else child.id if link == "order_id" else child.comp_id)
    rig.db.set_kv("pos_prot:SMH", json.dumps({"rules": [guard]}))
    if target > 4:
        with pytest.raises(ReviewConflict, match="圈存"):
            rig.eng.reverse_manual_fill(a.id, expected_revision=a.review_revision())
    else:
        rig.eng.reverse_manual_fill(a.id, expected_revision=a.review_revision())
        assert rig.db.get_manual_position("SMH").shares == 4
