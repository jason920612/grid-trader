"""R29 regressions. All broker observations are synthetic and all ledgers are temporary."""
import json
import time
from dataclasses import replace
from datetime import date, datetime, timedelta, timezone
from types import SimpleNamespace as NS

import pytest

from backend.brokers.base import BrokerOrderRequest, BrokerOrderResult, BrokerOrderUpdate, QuoteLiveness
from backend.brokers.shioaji_common import account_digest, account_identity, parse_execution
from backend.brokers.shioaji_tw import ShioajiTWBroker
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.database import Database
from backend.engine import order_evidence, spot_receipt, strategy_engine
from backend.models import AppSettings, BotETFConstituent, QueuedCompensationOrder, TradeCustomETFRequest, TrancheState
from backend.notifier import format_event_telegram_html
from backend.tests.test_custom_etf import _frozen_session
from backend.tests.test_custom_etf_bots import MON, Rig
from backend.tests.test_wave18_parity import order, report, rig, seed, total_cash
from backend.tests.test_wave19_parity import basket, current, enqueue, send, submitted, tw
from backend.tests.test_wave20_parity import DAY
from backend.tests.test_wave21_parity import sdk_trade
from backend.tests.test_wave22_parity import deal, observe
from backend.tests.test_wave24_parity import inventory, settle
from backend.tests.test_wave28_parity import ADAPTERS


def session_broker(eng, cls, kind, attr, sdk, label):
    broker = eng._build_broker(eng.db.get_settings())
    assert isinstance(broker, cls)
    synthetic = NS(account_type=kind, signed=True, broker_id="test-branch", account_id="fixture-" + label)
    setattr(broker, attr, synthetic)
    broker._api = NS(**{sdk: synthetic})
    broker._connected = True
    eng.broker = broker
    return broker, account_identity(synthetic)


@pytest.mark.parametrize("cls,kind,attr,sdk", ADAPTERS)
def test_01_pin_is_durable_and_an_unbound_live_order_cannot_be_adopted(
        tmp_path, rig, cls, kind, attr, sdk):
    mode = "shioaji_tw_live" if kind == "S" else "shioaji_live"
    path = tmp_path / "live.db"

    def reopen(label):
        db = Database(path, fixed_mode=mode)
        eng = type(rig.eng)(db, rig.md, auto_connect=False)
        broker, identity = session_broker(eng, cls, kind, attr, sdk, label)
        return NS(db=db, eng=eng, broker=broker, identity=identity)

    original = reopen("original")
    assert original.broker.is_healthy()
    key = "broker_pinned_acct:" + mode
    assert original.db.get_kv(key) == account_digest(original.identity)
    row = order(original)
    row.broker_type = mode
    original.db.save_order(row)
    alien = reopen("other")
    assert not alien.broker.is_healthy()
    assert not alien.broker.sync_open_orders([row.broker_order_id])
    assert not alien.eng._dispatch_cancel(row)[0]
    req = BrokerOrderRequest(symbol=row.symbol, action="SELL", quantity=1, limit_price=100)
    alien.broker.place_order = lambda *a, **kw: pytest.fail("foreign dispatch")
    assert alien.eng._submit_order(req, order_id=row.id).status == "rejected"
    assert not order_evidence.account_matches(alien.db, row.id, alien.identity, bind=True)
    assert not alien.db.get_kv("order_acct:" + row.id)
    assert alien.db.get_kv(key) == account_digest(original.identity)
    # Upgrade without an old pin. Neither SDK selection is adequate proof of ownership.
    original.db.delete_kv(key)
    legacy = reopen("other")
    assert not legacy.broker.is_healthy()
    assert not order_evidence.account_matches(legacy.db, row.id, None, bind=True)
    assert not order_evidence.account_matches(legacy.db, row.id, ("", "", ""))
    assert not order_evidence.account_matches(legacy.db, row.id, legacy.identity, bind=True)
    legacy.eng.broker = NS(broker_type=mode, place_order=lambda *a: pytest.fail("anonymous dispatch"))
    assert legacy.eng._submit_order(req, order_id=row.id).status == "rejected"
    assert legacy.eng._submit_order(req).status == "rejected"
    assert not legacy.db.get_kv(key) and not legacy.db.get_kv("order_acct:" + row.id)
    assert current(legacy, row).status == "submitted"


def test_01_foreign_working_report_never_expires_the_order_at_close(rig, monkeypatch):
    row = order(rig)
    rig.db.set_kv("order_acct:" + row.id, "foreign")
    upd = replace(submitted(row), trade_date_ymd=DAY)
    monkeypatch.setattr(rig.eng, "_is_paper_broker", lambda: False)
    monkeypatch.setattr(rig.eng, "_order_session_closed", lambda *a: True)
    monkeypatch.setattr(rig.eng.broker, "sync_open_orders", lambda *a, **k: {row.broker_order_id: upd})
    assert not rig.eng._run_session_closeout()
    assert current(rig, row).status == "submitted" and not rig.db.list_compensation_orders()


@pytest.mark.parametrize("source", ["parent", "intent", "child"])
def test_02_day_roll_inherits_account_and_conflicting_lineage_blocks_dispatch(rig, monkeypatch, source):
    row = order(rig, status="expired")
    row.tif, row.submitted_et_date = "DAY", DAY
    rig.db.save_order(row)
    monkeypatch.setattr(rig.eng, "get_market_session", lambda: _frozen_session("rth", DAY))
    rig.db.set_kv("order_acct:" + row.id, "original-digest")
    rig.eng._on_order_session_expired(row)
    comp, = rig.db.list_compensation_orders(status="queued")
    for name in (comp.id, comp.intent_id):
        assert rig.db.get_kv("comp_acct:" + name) == "original-digest"
    for name, key in (("child", "comp_acct:" + comp.id), ("intent", "comp_acct:" + comp.intent_id),
                      ("parent", "order_acct:" + row.id)):
        if name != source:
            rig.db.delete_kv(key)
    monkeypatch.setattr(rig.eng.broker, "place_order", lambda *a, **kw: pytest.fail("foreign dispatch"))
    events = rig.eng.process_compensation_queue(force_simulate_open=True)
    assert any(ev["event"] == "compensation_failed" for ev in events)
    assert rig.db.get_compensation_order(comp.id).wait_code == "account_mismatch"


@pytest.mark.parametrize("tif", ["IOC", "FOK"])
@pytest.mark.parametrize("fields,valid", [
    ({}, False), (dict(order_quantity=0), False), (dict(deal_quantity=0), False),
    (dict(order_quantity=0, deal_quantity=0), True), (dict(order_quantity=0, deals=[]), True),
    (dict(order_quantity=0, deal_quantity=0, cancel_quantity=1), False),
    (dict(order_quantity=0, deal_quantity=0, deals=[dict(quantity=1, price=10)]), False),
])
def test_03_immediate_cancel_requires_explicit_zero_evidence(rig, tif, fields, valid):
    broker = ShioajiTWBroker(AppSettings(shioaji_simulation=True), rig.md)
    trade = sdk_trade(ShioajiTWBroker, oid="wire", deals=())
    del trade.order.quantity
    trade.order.time_in_force = tif
    trade.status = NS(status="Cancelled", trade_date=DAY, **fields)
    u = broker._parse_trade_to_update(trade)
    assert u.tw_auto_cancel is valid
    assert u.cancel_conserved() is valid
    assert u.status == ("cancelled" if valid else "unknown")
    assert u.unverified_cancel != valid


@pytest.mark.parametrize("second,session,ready", [(-1, None, False), (0, None, True), (0, "unknown", False),
                                                   (23400, "", False)])
def test_04_regular_session_uses_exchange_time_for_missing_session_only(rig, monkeypatch, second, session, ready):
    now = datetime(2026, 12, 1, 14, 30, tzinfo=timezone.utc) + timedelta(seconds=second)
    monkeypatch.setattr(time, "time", lambda: now.timestamp())
    b = ShioajiUSBroker(AppSettings(), rig.md)
    raw = NS(code="SMH", ts=now.timestamp(), open=100, reference=100, close=100, session=session)
    assert b._parse_snapshot_quote("SMH", raw).rth_session_ready is ready
    b._on_us_tick(raw)
    assert b._snap_cache["SMH"][1].rth_session_ready is ready
    if not ready:
        raw.close, raw.ts = 75, now.timestamp() + 0.5
        b._on_us_tick(raw)
        assert not b._spike_candidates


@pytest.mark.parametrize("ask,bid,close,locked", [
    (89.9999995, 0, 90, False), (0, 110.0000005, 110, False), (90, 89, 90, False),
    (0, 0, 90, False), (90, 0, 100, True), (0, 110, 100, True),
])
def test_05_lock_requires_an_exact_one_sided_book_and_stays_private(tw, monkeypatch, ask, bid, close, locked):
    b = ShioajiTWBroker(AppSettings(), tw.md)
    b._contract_cache["2330"] = NS(code="2330", limit_down=90, limit_up=110, update_date=b._today_tw_date_str())
    monkeypatch.setattr(b, "quote_liveness", lambda s: QuoteLiveness(stream_alive=True, symbol_session_today=True))
    monkeypatch.setattr(b, "get_price_limits", lambda s: (90, 110))
    monkeypatch.setattr(tw.eng, "broker", b)
    q = b._parse_snapshot_quote("2330", NS(code="2330", open=0, close=close, sell_price=ask, buy_price=bid,
                                           datetime=datetime.now(timezone.utc)))
    assert (q.tw_limit_down_locked or q.tw_limit_up_locked) is locked
    assert tw.eng._is_quote_exit_tradable(q) is locked
    assert "tw_limit_" not in q.model_dump_json()


@pytest.mark.parametrize("stream", [True, False])
@pytest.mark.parametrize("stale", [True, False])
def test_06_price_less_or_stale_us_halt_blocks_yahoo_until_a_newer_explicit_resume(
        rig, monkeypatch, stream, stale):
    now = datetime(2026, 12, 1, 15, tzinfo=timezone.utc).timestamp()
    monkeypatch.setattr(time, "time", lambda: now)
    b = ShioajiUSBroker(AppSettings(), rig.md)
    shared = rig.eng.broker.get_quote("SMH")
    monkeypatch.setattr(rig.md, "get_raw_quote_no_override", lambda s: shared)
    raw = NS(code="SMH", tradable_status=3.0 if stream else 2, ts=now - (90 if stale else 0),
             close=100 if stale else 0, open=100, reference=100, updates_last=False)
    if stream:
        b._on_us_tick(raw)
    else:
        b._parse_snapshot_quote("SMH", raw)
    assert "SMH" in b._halted_symbols
    q = b.get_quote("SMH")
    assert q.is_halted and not q.rth_session_ready and not shared.is_halted
    raw.tradable_status, raw.ts = 1, raw.ts - 1
    b._on_us_tick(raw)
    assert b._fallback_quote("SMH").is_halted
    raw.ts = now + 1
    b._on_us_tick(raw)
    assert not b._fallback_quote("SMH").is_halted


def test_06_tw_contract_and_snapshot_halts_cover_both_quote_sources(rig, monkeypatch):
    b = ShioajiTWBroker(AppSettings(), rig.md)
    shared = rig.eng.broker.get_quote("SMH")
    monkeypatch.setattr(rig.md, "get_raw_quote_no_override", lambda s: shared)
    b._contract_cache["2330"] = NS(code="2330", trading_suspended=True, update_date=b._today_tw_date_str())
    assert b._fallback_quote("2330").is_halted and not shared.is_halted
    q = b._store_tw_quote("2330", time.monotonic(), shared)
    assert q.is_halted and not q.rth_session_ready
    b._contract_cache["2330"].update_date = "2000-01-01"
    assert not b._fallback_quote("2330").is_halted
    b._parse_snapshot_quote("2330", NS(code="2330", close=0, suspend=True))
    assert b._fallback_quote("2330").is_halted


def test_07_tw_older_tick_cannot_replace_halted_cache_or_undo_suspension(rig):
    b = ShioajiTWBroker(AppSettings(), rig.md)
    stamp = datetime.now(timezone.utc)
    raw = NS(code="2330", open=100, close=100, suspend=True, datetime=stamp)
    q = b._parse_snapshot_quote("2330", raw)
    b._store_tw_quote("2330", 1, q)
    raw.suspend, raw.close, raw.datetime = False, 98, stamp - timedelta(seconds=5)
    b._on_tw_tick(raw)
    assert b._snap_cache["2330"] == (1, q)
    assert b._tick_halt_tw_date["2330"][1] and b._with_halt("2330", q).is_halted
    raw.datetime = stamp + timedelta(seconds=1)
    b._on_tw_tick(raw)
    assert not b._snap_cache["2330"][1].is_halted


def test_08_us_snapshot_delayed_after_confirmation_keeps_newer_stream(rig, monkeypatch):
    b = ShioajiUSBroker(AppSettings(), rig.md)
    now = datetime(2026, 12, 1, 15, tzinfo=timezone.utc)
    monkeypatch.setattr(time, "time", lambda: now.timestamp())
    raw = NS(code="SMH", open=100, reference=100, close=100, ts=now.timestamp() - 1)
    stale = b._parse_snapshot_quote("SMH", raw)
    raw.close, raw.ts = 102, now.timestamp()
    b._on_us_tick(raw)
    prior = b._snap_cache["SMH"]
    assert b._store_us_quote("SMH", time.monotonic(), stale) == prior[1]
    assert b._snap_cache["SMH"] == prior and prior[1].price == 102


@pytest.mark.parametrize("stamp", [date(2026, 12, 17), "20261217", "2026-12-17"])
def test_09_us_date_only_is_an_exchange_day(stamp):
    u = parse_execution(NS(status="Submitted", order_datetime=stamp), order_id="date", symbol="SMH",
                        action="BUY", quantity=2, limit=10, us=True)
    assert u.trade_date_ymd == "2026-12-17" and not u.identity_conflict


@pytest.mark.parametrize("qty", [0, 1])
def test_10_11_cancel_alert_and_clean_same_day_working_recovery(rig, qty):
    row = order(rig)
    clean = replace(submitted(row), trade_date_ymd=DAY)
    ev = send(rig, replace(clean, status="cancelled"))
    assert "委託撤單結果待自動核對" in format_event_telegram_html(ev)
    assert "成交價待" not in format_event_telegram_html(ev)
    key = "unverified_cancel:" + row.id
    assert rig.db.get_kv(key)
    send(rig, replace(clean, trade_date_ymd="2026-11-30"))
    assert current(rig, row).status == "needs_review"
    if qty:
        clean = replace(clean, filled_qty=qty, avg_fill_price=10, status="partially_filled")
    send(rig, clean)
    assert current(rig, row).status == clean.status and not rig.db.get_kv(key)


@pytest.mark.parametrize("hold", ["kill", "user", "conflict"])
def test_11_ambiguous_cancel_never_overrides_a_stop_or_contradiction(rig, monkeypatch, hold):
    row = order(rig)
    clean = replace(submitted(row), trade_date_ymd=DAY)
    send(rig, replace(clean, status="cancelled"))
    if hold == "kill":
        monkeypatch.setattr(rig.eng, "is_kill_switch_active", lambda *a: True)
    elif hold == "user":
        rig.db.save_order(current(rig, row).model_copy(update={"user_cancel_requested": True}))
    else:
        clean = replace(clean, cancel_quantity=1)
    send(rig, clean)
    assert current(rig, row).status == "needs_review" and rig.db.get_kv("unverified_cancel:" + row.id)


@pytest.mark.parametrize("status", ["queued", "processing", "resting_limit"])
def test_12_cancel_nested_remainder_prevents_late_first_leg_retry(basket, status):
    root = enqueue(basket, 1100)
    root.status, root.intent_id = "executed", "basket|leg:01"
    basket.db.save_compensation_order(root)
    item = root.model_copy(update=dict(id=root.id + "-rem-retry", status=status, quantity=100))
    basket.db.save_compensation_order(item)
    basket.db.cancel_compensation_orders_for_bot("wave", "取消餘量", leg_type="custom_etf")
    assert basket.db.get_compensation_order(item.id).status == "cancelled_user"
    for cid in (item.id, root.id, root.id + "-rem", root.intent_id):
        assert basket.db.get_kv("comp_rem_cancelled:" + cid)
    row = order(basket, qty=1000, status="rejected")
    row.comp_id, row.symbol, row.bot_id, row.reject_category = root.id, root.symbol, root.bot_id, "rate_limited"
    assert basket.eng._reconcile_executed_rejection(row) is None
    assert not basket.db.get_compensation_order(root.id + "-retry")


def seed_basket(rig):
    seed(rig, "basket", 10, 1000)
    bot = rig.db.get_bot("basket")
    bot.auto_reset_cycle = True
    bot.etf_constituents.append(BotETFConstituent(symbol="QQQ", target_weight_pct=0))
    rig.db.save_bot(bot)


def test_13_historical_flat_cannot_migrate_a_later_sale(rig):
    seed_basket(rig)
    buy = order(rig, qty=10, limit=110, owner="basket", name="buy")
    settle(rig, buy, 2, 110)
    later = order(rig, "SELL", qty=2, limit=115, owner="basket", name="later")
    settle(rig, later, 3, 115)
    sale = order(rig, "SELL", qty=10, limit=105, owner="basket", name="flat")
    cash = total_cash(rig)
    settle(rig, sale, 1, 105)
    assert current(rig, sale).status == "needs_review" and not rig.db.list_order_fills(sale.id)
    assert total_cash(rig) == cash and rig.db.get_bot("basket").cycle_count == 1


def test_13_reassigned_partial_buy_is_cancelled_after_commit_and_restart(rig, tmp_path, monkeypatch):
    seed_basket(rig)
    buy = order(rig, qty=15, limit=110, owner="basket", name="buy")
    send(rig, observe(buy, deal(2, qty=10, price=110)))
    sale = order(rig, "SELL", qty=10, limit=105, owner="basket", name="flat")
    key, calls = "cycle_cancel_pending:basket", []

    def interrupted(row, reason):
        assert json.loads(rig.db.get_kv(key)) == [buy.id]
        calls.append(row.id)
        return False, True, False, []

    monkeypatch.setattr(rig.eng, "_request_cancel_order", interrupted)
    settle(rig, sale, 1, 105)
    assert current(rig, buy).cycle_count == 2 and calls == [buy.id]
    db = Database(tmp_path / "test.db")
    eng = type(rig.eng)(db, rig.md, auto_connect=False)
    monkeypatch.setattr(eng, "sync_broker_orders", lambda **kw: [])

    def cancel(row, reason):
        calls.append(row.id)
        assert row.quantity - row.filled_quantity == 5
        db.save_order(row.model_copy(update={"status": "cancelled"}))
        return True, False, False, []

    monkeypatch.setattr(eng, "_request_cancel_order", cancel)
    eng.recover_on_startup()
    eng.recover_on_startup()
    assert calls == [buy.id, buy.id] and not db.get_kv(key)


@pytest.mark.parametrize("cause", ["reversed", "missing", "protected", "unattributed"])
def test_14_unapplied_fee_change_is_durable_and_alerted_once(rig, cause):
    row = order(rig)
    row.fill_price = None if cause == "missing" else 10
    row.manual_fill_reversed = cause == "reversed"
    row.fee_manually_verified = cause == "protected"
    row.filled_quantity = 1
    rig.db.save_order(row)
    events = []
    rig.eng.on_event = events.append
    for _ in range(2):
        rig.eng._cascade_us_fees("late", {row.id: (1, {})}, {row.id: (2, {})})
    marker = json.loads(rig.db.get_kv("us_fee_review:" + row.id))
    assert (marker["old_fee"], marker["new_fee"]) == (1, 2)
    assert [e["type"] for e in events] == ["us_fee_needs_review"]


@pytest.mark.parametrize("descendant", ["split-retry-retry", "split-rem-retry", "split-rem-retry-retry"])
def test_15_multiple_retry_generations_keep_only_the_original_working_sibling(tw, monkeypatch, descendant):
    seed(tw, "bot", 0, 0)
    tw.md.set_override("SMH", 100)
    bot = tw.db.get_bot("bot")
    bot.tranches = [TrancheState(index=1, weight_pct=100, drop_pct=0, trigger_price=100,
                                 allocated_usd=120000, planned_shares=1100, status="submitted")]
    tw.db.save_bot(bot)
    sibling = order(tw, qty=1000, limit=100, owner="bot")
    sibling.leg_type, sibling.leg_index, sibling.comp_id = "tranche", 1, "split"
    tw.db.save_order(sibling)
    child = QueuedCompensationOrder(id=descendant, source="bot", bot_id="bot", leg_type="tranche", leg_index=1,
                                    symbol="SMH", action="BUY", quantity=100, tif="ROD",
                                    reason="retry", original_trigger_price=100)
    tw.db.save_compensation_order(child)
    calls = []

    def place(req, **kw):
        calls.append(req.quantity)
        return BrokerOrderResult("odd", "submitted", None, 0, 0)

    monkeypatch.setattr(tw.eng.broker, "place_order", place)
    tw.eng.process_compensation_queue(force_simulate_open=True)
    assert calls == [100] and tw.db.get_compensation_order(child.id).status == "executed"
    assert current(tw, sibling).status == "submitted"


def test_16_timeout_moves_only_unsaved_shares_to_unknown(rig):
    row = order(rig, qty=1000)
    row.idempotency_key = "partial|twleg|0"
    rig.db.save_order(row)
    receipt = spot_receipt.saved_receipt(rig.db, "partial", 1100)
    summary = receipt["execution_summary"]
    assert summary["unknown_shares"] == 100 and summary["unsent_shares"] == 0
    assert receipt["sent_quantity"] + summary["unknown_shares"] + receipt["failed_quantity"] == 1100
    assert not receipt["partial_failure"]


@pytest.mark.parametrize("seq,valid", [("2", True), ("11", False)])
def test_17_same_timestamp_cycle_boundary_uses_numeric_sequence(rig, monkeypatch, seq, valid):
    seed(rig, "bot", 10, 1000)
    rig.db.save_bot(rig.db.get_bot("bot").model_copy(update={"auto_reset_cycle": True}))
    sale = order(rig, "SELL", qty=10, limit=105, owner="bot", name="exit")
    monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: DAY + "T15:00:02+00:00")
    report(rig, sale, 10, 105, tentative=True)
    buy = order(rig, qty=10, limit=110, owner="bot", name="next")
    buy.cycle_count = 2
    rig.db.save_order(buy)
    stamp = DAY + "T15:00:03.123Z"
    send(rig, observe(buy, deal("10", time=stamp, qty=10, price=110)))
    cash = total_cash(rig)
    send(rig, observe(sale, deal(seq, time=stamp, qty=10, price=106)))
    assert current(rig, sale).status == ("filled" if valid else "needs_review")
    assert total_cash(rig) == cash + (10 if valid else 0)


def test_18_manual_gap_cancellation_survives_next_day_without_another_buy(tmp_path):
    r = Rig(tmp_path)
    bot = r.eng.create_bot(r.req())
    r.script["AVGO"] = "rejected"
    receipt = r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="cancel-gap")
    gap, = r.gaps()
    assert receipt["queued"] and gap.intent_id == "cancel-gap|gap:AVGO"
    r.eng.cancel_compensation_order(gap.id)
    assert int(r.db.get_kv(f"etf_gap_cancelled:{bot.id}:{gap.etf_basket_id}:AVGO")) == gap.quantity
    r.script.clear()
    r.at("rth", (date.fromisoformat(MON) + timedelta(days=1)).isoformat())
    r.sent.clear()
    r.eng._queue_etf_gaps(bot.id)
    r.tick()
    assert not r.gaps() and not any(req.symbol == "AVGO" for req in r.sent)


@pytest.mark.parametrize("closed", [True, False])
def test_19_manual_presubmit_block_has_either_a_visible_receipt_or_no_fired_basket(tmp_path, monkeypatch, closed):
    r = Rig(tmp_path)
    bot = r.eng.create_bot(r.req())
    before = len(r.sent)
    target = next(t for t in r.bot(bot.id).tranches if t.status == "waiting")

    def blocked(*args, **kwargs):
        if closed:
            r.at("post_market", MON)
        return True

    monkeypatch.setattr(r.eng, "_disposition_blocks_buy", blocked)
    if closed:
        with pytest.raises(ValueError):
            r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="zero")
        after = next(t for t in r.bot(bot.id).tranches if t.index == target.index)
        assert after.status == "waiting" and not after.etf_fired_date and not after.etf_basket_id
        r.at("rth", (date.fromisoformat(MON) + timedelta(days=1)).isoformat())
        assert not r.eng._queue_etf_gaps(bot.id) and not r.gaps()
    else:
        receipt = r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="zero")
        assert receipt["queued"] and receipt["message"] and receipt["sent_quantity"] == 0
        assert receipt["queued_shares"] == sum(c.quantity for c in r.gaps()) > 0
        assert set(receipt["queued_comp_ids"]) == {c.id for c in r.gaps()}
        assert all(c.intent_id == "zero|gap:" + c.symbol for c in r.gaps())
    assert before == len(r.sent)


@pytest.mark.parametrize("status", ["submitted", "partially_filled", "filled", "cancelled", "rejected", "user", "kill"])
def test_20_unknown_first_lot_preserves_both_remainders_and_22_replays_live_t1(
        tw, tmp_path, monkeypatch, status):
    seed(tw, "bot", 2100, 210000)
    tw.md.set_override("SMH", 100)
    monkeypatch.setattr(tw.eng, "_t0_locked", lambda **k: 1000)
    calls = []

    def place(req, **kw):
        calls.append(req.quantity)
        pending, = tw.db.list_reserved_orders()
        plan = json.loads(tw.db.get_kv("deferred_t1_plan:" + pending.id))
        assert (plan["today_rem_qty"], plan["t1_rem_qty"], plan["bot_id"]) == (100, 1000, "bot")
        assert plan["idempotency_key"] == "exit" and plan["limit_price"] > 0
        return BrokerOrderResult("first", "unknown", None, 0, 0)

    monkeypatch.setattr(tw.eng.broker, "place_order", place)
    tw.eng.place_manual_bot_order("bot", "SELL", 2100, "exit")
    assert calls == [1000] and not tw.db.list_compensation_orders()
    db = Database(tmp_path / "test.db")
    eng = type(tw.eng)(db, tw.md, auto_connect=False)
    monkeypatch.setattr(eng, "get_market_session", tw.eng.get_market_session)
    row = db.get_order_by_broker_id("first")
    if status == "user":
        row.user_cancel_requested = True
        db.save_order(row)
    if status == "kill":
        monkeypatch.setattr(eng, "is_kill_switch_active", lambda *a: True)
    qty = {"filled": 1000, "partially_filled": 100}.get(status, 0)
    update = replace(submitted(row), status="submitted" if status in ("user", "kill") else status,
                     trade_date_ymd=DAY, filled_qty=qty, avg_fill_price=100 if qty else None,
                     cancel_quantity=1000 if status == "cancelled" else None)
    for _ in range(2):
        eng._process_single_order_update(update, manual_fee_override=0)
    assert not db.get_kv("deferred_t1_plan:" + row.id)
    if status not in ("submitted", "partially_filled", "filled"):
        assert not db.list_compensation_orders()
        return
    items = db.list_compensation_orders(status="queued")
    assert len(items) == 2
    assert {(c.intent_id, c.quantity, c.target_et_date) for c in items} == {
        ("exit|today_rem", 100, DAY), ("exit|t1", 1000, "2026-12-02")}
    t1 = next(c for c in items if c.intent_id == "exit|t1")
    assert eng.place_manual_bot_order("bot", "SELL", 2100, "exit")["t1_queued_quantity"] == 1000
    if status == "filled":
        t1.status = "executed"
        db.save_compensation_order(t1)
        expected = "executed"
    else:
        eng.cancel_compensation_order(t1.id)
        expected = "cancelled_user"
    replay = eng.place_manual_bot_order("bot", "SELL", 2100, "exit")
    assert replay["t1_queued_quantity"] == 0 and replay["t1_compensation"]["status"] == expected


def test_21_custom_etf_reservations_carry_the_original_key_and_padded_leg_number(basket):
    req = TradeCustomETFRequest(action="BUY", budget_usd=201200, queue_for_open=True, tif="ROD")
    basket.eng.trade_custom_etf("wave", req, "basket-key")
    comps = sorted(basket.db.list_compensation_orders(), key=lambda c: c.id)
    assert [c.intent_id for c in comps] == ["basket-key|leg:01", "basket-key|leg:02"]


@pytest.mark.parametrize("action", ["BUY", "REBALANCE"])
def test_23_required_zero_quote_blocks_paper_preview_and_dispatch(basket, monkeypatch, action):
    if action == "REBALANCE":
        inventory(basket, 100)
    get = basket.eng.broker.get_quote
    monkeypatch.setattr(basket.eng.broker, "get_quote", lambda s: get(s).model_copy(update={"price": 0})
                        if s == "2330" else get(s))
    req = TradeCustomETFRequest(action=action, tif="ROD", budget_usd=50000 if action == "BUY" else None)
    assert basket.eng.preview_custom_etf_trade("wave", req)["has_untradable_quotes"]
    with pytest.raises(ValueError, match="報價"):
        basket.eng.trade_custom_etf("wave", req, "zero-price")
    assert not basket.calls and not basket.db.list_compensation_orders()


def test_24_queued_split_receipt_names_only_the_retried_shares(tmp_path, monkeypatch):
    r = Rig(tmp_path)
    r.script["AVGO"] = "rejected"
    r.eng.create_bot(r.req())
    item, = r.gaps()
    r.due_now()
    item = r.gaps()[0]
    assert item.quantity > 1
    monkeypatch.setattr(r.eng, "_split_etf_order", lambda *a, **kw: [item.quantity - 1, 1])
    outcomes = iter(["submitted", "rejected"])

    def place(req, **kw):
        return BrokerOrderResult("split" + str(req.quantity), next(outcomes), None, 0, 0, message="rate limit")

    monkeypatch.setattr(r.eng.broker, "place_order", place)
    ev = r.eng._run_etf_comp(item, set(), r.db.get_settings())
    assert r.gaps()[0].quantity == 1 and ev["queued_shares"] == 1
    assert not ev["legs"][0].get("retry_queued") and ev["legs"][1]["retry_queued"]
    assert "拒單待補" in format_event_telegram_html(ev)


def test_20_synchronous_first_fill_does_not_also_schedule_the_next_odd_lot(tw, monkeypatch):
    seed(tw, "bot", 3100, 310000)
    tw.md.set_override("SMH", 100)
    calls = []

    def place(req, **kw):
        calls.append(req.quantity)
        oid = "sync-" + str(len(calls))
        initial = BrokerOrderUpdate(oid, req.symbol, "SELL", "filled", req.quantity,
                                    filled_qty=req.quantity, avg_fill_price=100, trade_date_ymd=DAY)
        return BrokerOrderResult(oid, "filled", 100, req.quantity * 100, 0, initial_update=initial)

    monkeypatch.setattr(tw.eng.broker, "place_order", place)
    tw.eng.place_manual_bot_order("bot", "SELL", 1100, "sync-sale")
    assert calls == [1000, 100] and not tw.db.list_compensation_orders()
    assert tw.db.get_bot("bot").total_shares == 2000


def test_12_conditional_cancel_is_atomic_with_lineage_markers(basket):
    root = enqueue(basket, 100)
    item = root.model_copy(update={"id": root.id + "-rem", "intent_id": "group"})
    basket.db.save_compensation_order(item)
    item.status = "cancelled_user"
    assert not basket.db.update_compensation_order_if_status(item, "processing")
    assert not basket.db.comp_cancelled(root)
    assert basket.db.update_compensation_order_if_status(item, "queued")
    assert basket.db.comp_cancelled(root) and basket.db.get_kv("comp_rem_cancelled:group")


@pytest.mark.parametrize("cls,kind,attr,sdk", ADAPTERS)
def test_02_live_reservation_keeps_its_owner_and_wait_condition_across_reconnect(
        tmp_path, rig, cls, kind, attr, sdk, monkeypatch):
    mode = "shioaji_tw_live" if kind == "S" else "shioaji_live"
    db = Database(tmp_path / "pending.db", fixed_mode=mode)
    eng = type(rig.eng)(db, rig.md, auto_connect=False)
    initial, identity = session_broker(eng, cls, kind, attr, sdk, "original")
    assert initial.is_healthy()
    comp = QueuedCompensationOrder(
        id="reservation", source="spot", leg_type="spot", symbol="2317" if kind == "S" else "SMH",
        action="SELL", quantity=100, reason="pending", original_trigger_price=100, intent_id="exit|t1",
        wait_code="t1_locked", target_et_date="2026-12-02")
    db.save_compensation_order(comp)
    assert db.get_kv("comp_acct:" + comp.id) == db.get_kv("comp_acct:" + comp.intent_id) == account_digest(identity)
    monkeypatch.setattr(eng, "get_market_session", lambda: _frozen_session("rth", DAY))
    other, _ = session_broker(eng, cls, kind, attr, sdk, "other")
    monkeypatch.setattr(other, "place_order", lambda *a, **kw: pytest.fail("foreign dispatch"))
    events = eng.process_compensation_queue(force_simulate_open=True)
    assert [e["event"] for e in events] == ["compensation_failed"]
    assert db.get_compensation_order(comp.id).wait_code == "account_mismatch"
    restored, _ = session_broker(eng, cls, kind, attr, sdk, "original")
    monkeypatch.setattr(restored, "place_order", lambda *a, **kw: pytest.fail("premature dispatch"))
    assert not eng.process_compensation_queue(force_simulate_open=True)
    saved = db.get_compensation_order(comp.id)
    assert (saved.wait_code, saved.status, saved.target_et_date) == ("t1_locked", "queued", "2026-12-02")
