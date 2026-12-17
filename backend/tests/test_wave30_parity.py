"""Wave R30. All executions and account identities are synthetic, on temporary SQLite ledgers."""
import json
import time
from dataclasses import replace
from datetime import date, datetime, timedelta, timezone
from types import SimpleNamespace as NS

import pytest

from backend.brokers.base import BrokerOrderResult, BrokerOrderUpdate
from backend.brokers.shioaji_common import account_digest, parse_execution
from backend.brokers.shioaji_tw import ShioajiTWBroker
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.database import Database
from backend.engine import order_evidence, spot_receipt, strategy_engine
from backend.models import AppSettings, QueuedCompensationOrder
from backend.tests.test_custom_etf_bots import MON, Rig
from backend.tests.test_wave18_parity import order, report, rig, seed, total_cash
from backend.tests.test_wave19_parity import basket, current, enqueue, send, submitted, tw
from backend.tests.test_wave20_parity import DAY
from backend.tests.test_wave22_parity import deal, observe
from backend.tests.test_wave24_parity import settle
from backend.tests.test_wave27_parity import bot_basket
from backend.tests.test_wave29_parity import seed_basket


LIVE = "shioaji_live"
IDENTITY = ("H", "synthetic", "fixture")
DIGEST = account_digest(IDENTITY)


def reservation(**changes):
    return QueuedCompensationOrder(**{
        "id": "root", "source": "spot", "leg_type": "spot", "action": "BUY", "symbol": "SMH",
        "quantity": 1, "original_trigger_price": 10, "reason": "test", **changes,
    })


@pytest.mark.parametrize("kind", [
    "cancelled", "expired", "filled", "rejected", "submitted", "bot", "position", "fill", "finished_comp",
])
def test_first_live_pin_rejects_all_unowned_history(tmp_path, kind):
    db = Database(tmp_path / "live.db", fixed_mode=LIVE)
    ctx = NS(db=db)
    if kind == "bot":
        seed(ctx, "bot", 0, 0)
    elif kind == "position":
        seed(ctx, "spot")
    elif kind == "fill":
        db.require_new_order_fill("old", "old", "SMH", "BUY", 1, 1, 10, 10, 0)
    elif kind == "finished_comp":
        db.save_compensation_order(reservation(status="executed"))
    else:
        order(ctx, status=kind)
    assert not db.verify_live_account(LIVE, DIGEST)
    assert db.get_kv("broker_pinned_acct:" + LIVE) is None


def test_first_pin_allows_empty_and_proven_lineage(tmp_path):
    db = Database(tmp_path / "live.db", fixed_mode=LIVE)
    assert db.verify_live_account(LIVE, DIGEST)
    row = order(NS(db=db), status="cancelled")
    db.set_kv("order_acct:" + row.id, DIGEST)
    db.save_compensation_order(reservation())
    assert db.get_kv("comp_acct:root") == DIGEST
    db.delete_kv("broker_pinned_acct:" + LIVE)
    assert db.verify_live_account(LIVE, DIGEST)


@pytest.mark.parametrize("status", ["cancelled", "expired", "rejected", "filled"])
def test_terminal_late_fill_cannot_adopt_live_pin(tmp_path, rig, monkeypatch, status):
    db = Database(tmp_path / "live.db", fixed_mode=LIVE)
    eng = type(rig.eng)(db, rig.md, auto_connect=False)
    assert db.verify_live_account(LIVE, DIGEST)
    ctx = NS(db=db, eng=eng)
    row = order(ctx, status=status)
    row.broker_type, row.submitted_et_date = LIVE, DAY
    db.save_order(row)
    eng.broker = NS(broker_type=LIVE)
    monkeypatch.setattr(eng, "_session_order_identity", lambda: IDENTITY)
    assert not order_evidence.account_matches(db, row.id, IDENTITY, bind=True)
    send(ctx, replace(submitted(row), status="filled", filled_qty=2, avg_fill_price=10,
                      account_identity=IDENTITY, trade_date_ymd=DAY))
    assert not db.get_kv("order_acct:" + row.id) and not db.list_order_fills(row.id)
    assert current(ctx, row).status == status


@pytest.mark.parametrize("lineage", [
    dict(id="a-rem"), dict(id="a-retry"), dict(id="a-rem-retry"), dict(rolled_order_ids=["order-a"]),
    dict(intent_id="intent-order-a"), dict(intent_id="order-a"),
    dict(is_gap_fill=True, etf_basket_id="batch"), dict(is_gap_fill=True, etf_basket_id="batch", symbol="QQQ"),
])
def test_derivatives_do_not_invent_missing_parent_binding(tmp_path, lineage):
    db = Database(tmp_path / "live.db", fixed_mode=LIVE)
    assert db.verify_live_account(LIVE, DIGEST)
    row = order(NS(db=db), status="expired")
    row.etf_basket_id = "batch"
    db.save_order(row)
    child = db.save_compensation_order(reservation(**lineage))
    assert not db.comp_accounts(child)
    assert not db.get_kv("comp_acct:" + child.id)
    db.set_kv("order_acct:" + row.id, DIGEST)
    db.save_compensation_order(reservation(id="proven", rolled_order_ids=[row.id]))
    assert db.get_kv("comp_acct:proven") == DIGEST


def test_existing_order_link_is_not_a_new_top_level_intent(tmp_path):
    db = Database(tmp_path / "live.db", fixed_mode=LIVE)
    assert db.verify_live_account(LIVE, DIGEST)
    row = order(NS(db=db), status="cancelled")
    row.comp_id = "root"
    db.save_order(row)
    db.save_compensation_order(reservation())
    assert not db.get_kv("comp_acct:root")


@pytest.mark.parametrize("opening,ready", [
    (None, False), ("bad", False), (0, False), (-1, False), ("NaN", False), ("inf", False),
    (True, False), ("100", True),
])
def test_tw_explicit_positive_open_only(rig, opening, ready):
    b = ShioajiTWBroker(AppSettings(), rig.md)
    snap = NS(code="2330", close=100, datetime=datetime.now(timezone.utc))
    if opening is not None:
        snap.open = opening
    assert b._parse_snapshot_quote("2330", snap).rth_session_ready is ready


@pytest.mark.parametrize("scope", ["symbol", "market"])
def test_us_resume_fences_delayed_snapshots_ticks_and_publication(rig, monkeypatch, scope):
    b = ShioajiUSBroker(AppSettings(), rig.md)
    now = datetime(2026, 12, 1, 15, tzinfo=timezone.utc).timestamp()
    monkeypatch.setattr(time, "time", lambda: now)
    raw = NS(code="SMH", ts=now - 3, close=100, open=100, reference=100)
    prior = b._parse_snapshot_quote("SMH", raw)
    raw.ts, raw.close = now - 2, 101
    b._on_us_tick(raw)
    received, newer = b._snap_cache["SMH"]
    b._snap_cache["SMH"] = (received, newer.model_copy(update={"is_stale": True}))
    assert b._store_us_quote("SMH", 2, prior).price == 101
    b._on_us_halt(NS(scope=scope, code="SMH", is_halted=True, ts=now - 1))
    b._on_us_halt(NS(scope=scope, code="SMH", is_halted=False, ts=now))
    assert b._resume_after_ts["SMH"] == now
    saved = b._snap_cache["SMH"]
    assert saved[1].is_stale and not saved[1].rth_session_ready
    for stamp in (now - 0.5, now):
        raw.ts, raw.close = stamp, 102
        b._on_us_tick(raw)
        assert b._parse_snapshot_quote("SMH", raw) is None
        assert not b._confirm_us_price("SMH", 102, stamp, 100)
        delayed = prior.model_copy(update={"timestamp": datetime.fromtimestamp(stamp, timezone.utc).isoformat()})
        assert b._store_us_quote("SMH", 3, delayed).is_stale
        assert b._snap_cache["SMH"] == saved
    raw.ts = now + 1
    b._on_us_tick(raw)
    assert b._snap_cache["SMH"][1].price == 102 and b._snap_cache["SMH"][1].rth_session_ready


@pytest.mark.parametrize("scope", ["symbol", "market"])
def test_us_delayed_resume_cannot_clear_a_newer_halt(rig, scope):
    b = ShioajiUSBroker(AppSettings(), rig.md)
    stamp = time.time() - 3
    b._on_us_halt(NS(scope=scope, code="SMH", is_halted=True, ts=stamp))
    for delta in (-1, 0, 1):
        b._on_us_halt(NS(scope=scope, code="SMH", is_halted=False, ts=stamp + delta))
        halted = b._market_wide_halted if scope == "market" else "SMH" in b._halted_symbols
        assert halted == (delta <= 0)


def test_us_uncached_resume_rejects_in_flight_snapshot(rig, monkeypatch):
    b = ShioajiUSBroker(AppSettings(), rig.md)
    stamp = datetime(2026, 12, 1, 15, tzinfo=timezone.utc).timestamp()
    monkeypatch.setattr(time, "time", lambda: stamp)
    parsed = b._parse_snapshot_quote("SMH", NS(code="SMH", ts=stamp, close=100, reference=100, open=100))
    b._on_us_halt(NS(scope="symbol", code="SMH", is_halted=False))
    assert b._store_us_quote("SMH", 1, parsed) is None and "SMH" not in b._snap_cache


@pytest.mark.parametrize("path", ["subscribe", "prefetch", "single"])
@pytest.mark.parametrize("resume", [False, 0])
def test_tw_only_strictly_newer_explicit_snapshot_resumes(rig, monkeypatch, path, resume):
    b = ShioajiTWBroker(AppSettings(), rig.md)
    stamp = datetime(2026, 12, 1, 2, tzinfo=timezone.utc)
    monkeypatch.setattr(time, "time", lambda: stamp.timestamp() + 2)
    monkeypatch.setattr(b, "_today_tw_date_str", lambda: DAY)
    monkeypatch.setattr(b, "_get_tw_contract", lambda sym, **kw: NS(code=sym))
    monkeypatch.setattr(b, "is_healthy", lambda: True)
    monkeypatch.setattr(b, "_maybe_refresh_daily_contracts", lambda: None)
    monkeypatch.setattr(b, "_import_shioaji", lambda: None)
    b._observe_tw_halt("2330", True, stamp.timestamp())
    snap = NS(code="2330", close=100, open=100)
    for value, dt in ((None, stamp + timedelta(seconds=1)), (False, None),
                      (False, stamp - timedelta(seconds=1)), (0, stamp)):
        snap.suspend, snap.datetime = value, dt
        assert b._parse_snapshot_quote("2330", snap).is_halted
    snap.suspend, snap.datetime = resume, stamp + timedelta(seconds=1)
    b._connected = True
    b._api = NS(snapshots=lambda contracts: [snap], subscribe=lambda *a, **k: None)
    if path == "subscribe":
        b.sync_subscriptions(["2330"])
    elif path == "prefetch":
        b.prefetch_quotes(["2330"])
    else:
        b._get_quote_snapshot_locked("2330", time.monotonic())
    assert not b._tw_halted("2330") and not b._snap_cache["2330"][1].is_halted


@pytest.mark.parametrize("phase", ["processing", "reject", "queued", "claim", "dispatch", "last_gate"])
def test_cancelled_lineage_never_restores_or_dispatches(basket, monkeypatch, phase):
    b = basket
    item = enqueue(b, 100)
    item.intent_id = "cancel-group"
    item.status = "queued" if phase in ("queued", "claim", "last_gate") else "processing"
    b.db.save_compensation_order(item)
    if phase != "last_gate":
        b.db.set_kv("comp_rem_cancelled:cancel-group", "1")
    if phase == "processing":
        b.eng._recover_stuck_processing_compensations()
    elif phase == "reject":
        row = order(b, status="rejected")
        row.comp_id = item.id
        b.db.save_order(row)
        b.eng._requeue_after_broker_reject(item, DAY, "維護", "BUY", "system_maintenance")
        assert current(b, row).comp_id == item.id
    elif phase == "claim":
        assert not b.db.claim_compensation_order(item.id, "queued")
    elif phase == "dispatch":
        b.eng._execute_custom_etf_comp_leg(item, 100, 100, "test")
    else:
        if phase == "last_gate":
            submit = b.eng._submit_order

            def cancel_before_submit(*a, **kw):
                b.db.mark_comp_cancelled(item)
                return submit(*a, **kw)

            monkeypatch.setattr(b.eng, "_submit_order", cancel_before_submit)
        b.flush()
    assert not b.calls and b.db.get_compensation_order(item.id).status == "cancelled_user"


def test_recovery_rolls_back_remainder_if_parent_write_fails(basket, monkeypatch):
    item = enqueue(basket, 1100)
    item.status = "processing"
    basket.db.save_compensation_order(item)
    row = order(basket, qty=1000, limit=100, owner="etf")
    row.comp_id, row.bot_id, row.symbol = item.id, item.bot_id, item.symbol
    basket.db.save_order(row)
    save = basket.db.save_compensation_order
    attempted = []

    def fail_parent(child):
        attempted.append(child.id)
        if child.id == item.id and child.status == "executed":
            raise RuntimeError("parent write failed")
        return save(child)

    rem = item.id + "-rem"
    monkeypatch.setattr(basket.db, "save_compensation_order", fail_parent)
    assert not basket.eng._recover_stuck_processing_compensations()
    assert attempted == [rem, item.id]
    assert not basket.db.get_compensation_order(rem)
    assert basket.db.get_compensation_order(item.id).status == "processing"
    monkeypatch.setattr(basket.db, "save_compensation_order", save)
    basket.eng._recover_stuck_processing_compensations()
    assert basket.db.get_compensation_order(rem).quantity == 100
    assert basket.db.get_compensation_order(item.id).status == "executed" and not basket.calls


def test_same_total_different_fill_fees_require_durable_review(rig):
    row = order(rig)
    report(rig, row, 1, 10, fee=1)
    report(rig, row, 2, 10, fee=1)
    rig.db.save_order(current(rig, row).model_copy(update={"fee_manually_verified": True}))
    first, second = rig.db.list_order_fills(row.id)
    booked = {first["id"]: 1, second["id"]: 0}
    expected = {first["id"]: 0, second["id"]: 1}
    events = []
    rig.eng.on_event = events.append
    for _ in range(2):
        rig.eng._cascade_us_fees("late", {row.id: (1, booked)}, {row.id: (1, expected)})
    marker = json.loads(rig.db.get_kv("us_fee_review:" + row.id))
    assert marker["booked_per_fill"] == booked and marker["expected_per_fill"] == expected
    assert [e["type"] for e in events] == ["us_fee_needs_review"]
    assert rig.db.list_order_fills(row.id) == [first, second]


def test_historical_flat_retains_needs_review_cancel_after_restart(rig, monkeypatch):
    seed_basket(rig)
    buy = order(rig, qty=15, limit=110, owner="basket", name="late-buy")
    send(rig, observe(buy, deal(2, qty=10, price=110)))
    rig.db.save_order(current(rig, buy).model_copy(update={"status": "needs_review"}))
    sale = order(rig, "SELL", qty=10, limit=105, owner="basket", name="close")
    monkeypatch.setattr(rig.eng, "_request_cancel_order", lambda *a: (False, True, False, []))
    settle(rig, sale, 1, 105)
    assert current(rig, buy).cycle_count == 2
    assert rig.db.pending_cycle_cancels() == {"basket": {buy.id}}


@pytest.mark.parametrize("missing", ["buy", "sell"])
def test_local_clock_cannot_prove_historical_basket_rotation(rig, monkeypatch, missing):
    seed_basket(rig)
    buy = order(rig, qty=10, limit=110, owner="basket", name="next")
    sale = order(rig, "SELL", qty=10, limit=105, owner="basket", name="exit")
    if missing == "buy":
        monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: DAY + "T15:00:02+00:00")
        report(rig, buy, 10, 110)
        assert not current(rig, buy).tentative_fill_price
        assert rig.db.get_kv("unverified_fill_time:" + buy.id) == "1"
    else:
        settle(rig, buy, 2, 110)
    cash = total_cash(rig)
    if missing == "buy":
        settle(rig, sale, 1, 105)
    else:
        monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: DAY + "T15:00:01+00:00")
        report(rig, sale, 10, 105)
    assert current(rig, sale).status == "needs_review" and not rig.db.list_order_fills(sale.id)
    assert total_cash(rig) == cash and rig.db.get_bot("basket").cycle_count == 1


@pytest.mark.parametrize("tentative", [True, False])
def test_unverified_time_survives_price_only_until_formal_slices(rig, monkeypatch, tentative):
    row = order(rig, qty=10, limit=100)
    marker = "unverified_fill_time:" + row.id
    monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: DAY + "T15:00:09+00:00")
    report(rig, row, 10, 100, tentative=tentative)
    assert rig.db.get_kv(marker) == "1"
    report(rig, row, 10, 100)
    assert rig.db.get_kv(marker) == "1"
    send(rig, observe(row, deal(1), deal(2)))
    assert not rig.db.get_kv(marker)
    assert [f["deal_seq"] for f in rig.db.list_order_fills(row.id)] == ["1", "2"]


@pytest.mark.parametrize("owner", ["bot", "basket"])
@pytest.mark.parametrize("correction,valid", [("earlier", False), ("seq_before", False), ("seq_after", True)])
def test_reverse_boundary_formal_buy_uses_previous_close_and_rolls_back(rig, monkeypatch, owner, correction, valid):
    seed(rig, owner, 10, 1000)
    rig.db.save_bot(rig.db.get_bot(owner).model_copy(update={"auto_reset_cycle": True}))
    close = order(rig, "SELL", qty=10, limit=105, owner=owner, name="close")
    settle(rig, close, 2, 105)
    buy = order(rig, qty=10, limit=110, owner=owner, name="next")
    buy.cycle_count = 2
    rig.db.save_order(buy)
    monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: DAY + "T15:00:04+00:00")
    report(rig, buy, 10, 110, tentative=True)
    before = (total_cash(rig), rig.db.list_order_fills(buy.id), rig.db.get_bot(owner).total_cost_basis)
    seq = "10" if valid else "1"
    stamp = DAY + ("T15:00:01.123Z" if correction == "earlier" else "T15:00:02.123Z")
    send(rig, observe(buy, deal(seq, time=stamp, qty=10, price=109)))
    assert current(rig, buy).status == ("filled" if valid else "needs_review")
    if valid:
        assert total_cash(rig) == before[0] + 10 and not rig.db.get_kv("unverified_fill_time:" + buy.id)
    else:
        assert before == (total_cash(rig), rig.db.list_order_fills(buy.id), rig.db.get_bot(owner).total_cost_basis)
        assert rig.db.get_kv("unverified_fill_time:" + buy.id) == "1"


@pytest.mark.parametrize("sale_first", [True, False])
def test_unsequenced_cross_cycle_ties_follow_insertion_order(rig, monkeypatch, sale_first):
    seed(rig, "bot", 10, 1000)
    rig.db.save_bot(rig.db.get_bot("bot").model_copy(update={"auto_reset_cycle": True}))
    sale = order(rig, "SELL", qty=10, limit=105, owner="bot", name="z")
    monkeypatch.setattr(strategy_engine, "utc_now_iso", lambda: DAY + "T15:00:01+00:00")
    report(rig, sale, 10, 105, tentative=True)
    buy = order(rig, qty=10, limit=110, owner="bot", name="a")
    buy.cycle_count = 2
    rig.db.save_order(buy)
    stamp = DAY + "T15:00:03.123Z"
    send(rig, observe(buy, deal(None, time=stamp, qty=10, price=110)))
    if not sale_first:
        # Simulate a late import of the old execution, after the new cycle's buy.
        with rig.db.atomic() as conn:
            conn.execute("UPDATE order_fills SET rowid=100 WHERE order_id=?", (sale.id,))
    cash = total_cash(rig)
    send(rig, observe(sale, deal(None, time=stamp, qty=10, price=106)))
    assert current(rig, sale).status == ("filled" if sale_first else "needs_review")
    assert total_cash(rig) == cash + (10 if sale_first else 0)


def rejected_basket(tmp_path, *, first=False):
    r = Rig(tmp_path)
    bot = r.eng.create_bot(r.req(immediate_first_tranche=not first))
    r.script.update({sym: "rejected" for sym in r.basket})
    receipt = r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="trigger")
    return r, bot.id, receipt


@pytest.mark.parametrize("unknown,processing", [
    (None, False), ("unknown", False), ("needs_review", False), ("unknown", True), ("needs_review", True),
])
def test_retired_zero_fill_buy_never_refills_or_unlocks_deep_dip(tmp_path, unknown, processing):
    r, bid, _ = rejected_basket(tmp_path, first=True)
    gaps = r.gaps()
    gap = gaps[0]
    if unknown:
        pending = next(o for o in r.db.list_orders_by_etf_basket(gap.etf_basket_id) if o.symbol == gap.symbol)
        pending.status, pending.comp_id = unknown, gap.id
        r.db.save_order(pending)
        if processing:
            gap.status = "processing"
            r.db.save_compensation_order(gap)
    for item in gaps:
        r.eng.cancel_compensation_order(item.id)
    if unknown:
        assert current(r, pending).status == unknown
        assert r.db.get_kv(f"etf_gap_cancelled:{bid}:{gap.etf_basket_id}:{gap.symbol}") == str(gap.quantity)
        pending.status = "cancelled"
        r.db.save_order(pending)
    r.script.clear()
    r.sent.clear()
    r.at("rth", (date.fromisoformat(MON) + timedelta(days=1)).isoformat())
    assert not r.eng._queue_etf_gaps(bid)
    first = r.bot(bid).tranches[0]
    assert first.status == "skipped" and first.planned_shares == first.filled_shares == 0
    r.scale(.6)
    r.tick()
    assert not r.gaps() and not r.sent
    assert r.bot(bid).tranches[0].status == "skipped"


@pytest.mark.parametrize("status,shares,anchor", [("filled", 0, 100), ("filled", 2, None), ("submitted", 2, 100)])
def test_deep_dip_requires_actual_completed_first_purchase(tmp_path, monkeypatch, status, shares, anchor):
    r = Rig(tmp_path)
    bot = r.eng.create_bot(r.req())
    bot.tranches[0].status, bot.tranches[0].filled_shares, bot.t1_anchor_price = status, shares, anchor
    monkeypatch.setattr(r.eng, "_fire_etf_tranche", lambda *a: pytest.fail("unexpected unlock"))
    assert not r.eng._evaluate_etf_buys(bot, NS(session=r.eng.get_market_session()), 1)


def test_zero_fill_sell_tier_remains_idle(tmp_path):
    r = Rig(tmp_path)
    bot = r.eng.create_bot(r.req())
    bot.trailing_armed = True
    for tier in bot.tp_tiers:
        tier.etf_basket_id, tier.etf_fired_date = f"sell-{tier.tier}", MON
        tier.etf_legs = [l.model_copy(update={"planned_shares": 0, "filled_shares": 0}) for l in bot.tranches[0].etf_legs]
    r.eng._refresh_etf_basket_status(bot)
    assert [t.status for t in bot.tp_tiers] == ["waiting", "waiting", "armed"]
    assert all(not t.etf_fired_date and not t.etf_basket_id for t in bot.tp_tiers)


def test_trigger_survives_crash_before_leg_zero_and_replays_original_batch(tmp_path, monkeypatch):
    r = Rig(tmp_path)
    bot = r.eng.create_bot(r.req())
    count = len(r.sent)

    def crash(*args, **kwargs):
        trigger = json.loads(r.db.get_kv("etf_manual_trigger:broken"))
        tr = r.bot(bot.id).tranches[1]
        assert trigger == dict(bot_id=bot.id, basket_id=tr.etf_basket_id, tranche_index=2)
        assert tr.etf_fired_date
        raise RuntimeError("crash")

    monkeypatch.setattr(r.eng, "_send_etf_basket", crash)
    with pytest.raises(RuntimeError, match="crash"):
        r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="broken")
    assert not r.db.get_idempotency_result("broken")
    # The retry itself must recover this basket without waiting for a monitor tick.
    assert not r.gaps()
    recovered = r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="broken")
    assert recovered["queued"] and recovered["queued_comp_ids"]
    r.at("post_market", MON)
    receipt = r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="broken")
    assert receipt["idempotent_replay"] and receipt["etf_basket"] and receipt["queued"]
    assert receipt["tranche_index"] == 2 and receipt["basket_id"] == r.bot(bot.id).tranches[1].etf_basket_id
    assert set(receipt["queued_comp_ids"]) == {g.id for g in r.gaps()}
    assert receipt["queued_shares"] == sum(g.quantity for g in r.gaps()) > 0
    assert len(r.sent) == count and not r.bot(bot.id).tranches[2].etf_fired_date


def test_trigger_write_failure_rolls_back_fired_state(tmp_path, monkeypatch):
    r = Rig(tmp_path)
    bot = r.eng.create_bot(r.req())
    setter = r.db.set_kv

    def fail(key, value):
        if key == "etf_manual_trigger:atomic":
            raise RuntimeError("write failed")
        return setter(key, value)

    monkeypatch.setattr(r.db, "set_kv", fail)
    with pytest.raises(RuntimeError, match="write failed"):
        r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="atomic")
    assert not r.bot(bot.id).tranches[1].etf_fired_date


def test_manual_replay_refreshes_active_gaps_and_orders(tmp_path):
    r, bid, receipt = rejected_basket(tmp_path)
    count = len(r.sent)
    gaps = r.gaps()
    for gap in gaps:
        r.eng.cancel_compensation_order(gap.id)
        replay = r.eng.place_manual_bot_order(bid, "BUY", idempotency_key="trigger")
        remaining = r.gaps()
        assert set(replay["queued_comp_ids"]) == {g.id for g in remaining}
        assert replay["queued_shares"] == sum(g.quantity for g in remaining)
        assert replay["queued"] == bool(remaining)
        assert replay["rejected_count"] == receipt["rejected_count"]
    assert len(r.sent) == count


@pytest.mark.parametrize("side,bound,odd,expected", [("BUY", 101.2, 103, 101), ("SELL", 99.21, 98, 99.3)])
def test_tw_odd_lot_stays_inside_tick_rounded_bound(basket, monkeypatch, side, bound, odd, expected):
    bot = bot_basket(basket, 200)
    monkeypatch.setattr(basket.eng, "_tw_odd_lot_adjusted_limit", lambda *a: odd)
    result = basket.eng._execute_etf_bot_leg(
        bot, leg_type="tranche" if side == "BUY" else "tp_tier", leg_index=1, basket_id="odd",
        symbol="2317", action=side, quantity=100, ref_price=100, note="bound", price_bound=bound)
    assert basket.calls[0].limit_price == result["limit_price"] == expected


def test_permanent_rejection_survives_zero_dispatch_rollback(tmp_path, monkeypatch):
    r = Rig(tmp_path)
    bot = r.eng.create_bot(r.req())
    calls = []

    def permanent(req):
        calls.append(req)
        return BrokerOrderResult("", "rejected", None, 0, 0, message="憑證過期", error_code="ca_expired")

    monkeypatch.setattr(r.eng.broker, "place_order", permanent)
    with pytest.raises(ValueError):
        r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="permanent")
    tr = r.bot(bot.id).tranches[1]
    assert tr.status == "waiting" and not tr.etf_fired_date and not r.gaps()
    assert all("憑證過期" in l.halt_reason for l in tr.etf_legs)
    assert not r.db.get_kv("etf_manual_trigger:permanent")
    before = len(calls)
    r.scale(.7)
    r.tick()
    assert len(calls) == before


def prepare_sale(tw, monkeypatch, status="unknown", *, synchronous=False):
    seed(tw, "bot", 2100, 210000)
    tw.md.set_override("SMH", 100)
    monkeypatch.setattr(tw.eng, "_t0_locked", lambda **k: 1000)
    calls = []

    def place(req, **kw):
        calls.append(req.quantity)
        anchor = next(o for o in tw.db.list_orders() if o.quantity == 1000)
        raw = tw.db.get_kv("deferred_t1_plan:" + anchor.id)
        assert raw
        plan = json.loads(raw)
        if len(calls) == 2:
            assert plan["today_rem_qty"] == 0 and not plan["today_receipt"]
            odd = next(o for o in tw.db.list_orders() if o.quantity == 100)
            assert not tw.db.get_kv("deferred_t1_plan:" + odd.id)
            return BrokerOrderResult("odd", "rejected", None, 0, 0, message="拒單")
        assert plan["key"] == plan["idempotency_key"] == "sale"
        assert plan["symbol"] == "SMH" and plan["bot_id"] == "bot"
        assert plan["today_intent_id"] == "sale|today_rem" and plan["intent_id"] == "sale|t1"
        assert plan["order_type"] == "LMT" and plan["tif"] == "ROD" and plan["limit_price"] > 0
        assert plan["min_sell_floor_price"] is None
        for field, intent, qty, target in (("receipt", "sale|t1", 1000, "2026-12-02"),
                                           ("today_receipt", "sale|today_rem", 100, DAY)):
            c = QueuedCompensationOrder.model_validate(plan[field]["compensation"])
            assert (c.intent_id, c.quantity, c.target_et_date) == (intent, qty, target)
            assert c.rolled_order_ids == [] and c.min_sell_floor_price is None
            assert plan.get("account_digest") == tw.db.get_kv("order_acct:" + anchor.id)
        initial = None
        if synchronous:
            initial = BrokerOrderUpdate("whole", req.symbol, req.action, status, req.quantity,
                                        filled_qty=1000 if status == "filled" else 100,
                                        avg_fill_price=100, trade_date_ymd=DAY)
        return BrokerOrderResult("whole", "submitted" if status == "partially_filled" else status,
                                 100 if status == "filled" else None, 0, 0, initial_update=initial)

    monkeypatch.setattr(tw.eng.broker, "place_order", place)
    return calls


def sale_children(db):
    return {c.intent_id: (c.quantity, c.target_et_date) for c in db.list_compensation_orders(status="queued")}


EXPECTED_SALE = {"sale|t1": (1000, "2026-12-02"), "sale|today_rem": (100, DAY)}


@pytest.mark.parametrize("status,initial", [
    ("submitted", False), ("filled", False), ("partially_filled", True), ("filled", True),
])
def test_rejected_second_lot_keeps_first_lot_tomorrow_and_0900(tw, monkeypatch, status, initial):
    calls = prepare_sale(tw, monkeypatch, status, synchronous=initial)
    res = tw.eng.place_manual_bot_order("bot", "SELL", 2100, "sale")
    assert calls == [1000, 100] and res["failed_quantity"] == 100
    assert res["t1_queued_quantity"] == 1000 and sale_children(tw.db) == {"sale|t1": EXPECTED_SALE["sale|t1"]}
    comp, = tw.db.list_compensation_orders()
    assert comp.min_sell_floor_price is None and spot_receipt.tw_comp_open_time(comp) == "09:00"
    assert comp.scheduled_open_tw.endswith("09:00")
    assert not tw.db.deferred_sale_ids()
    assert tw.eng.place_manual_bot_order("bot", "SELL", 2100, "sale")["t1_compensation"]["id"] == comp.id
    assert calls == [1000, 100]


def test_blocked_second_lot_keeps_tomorrow_without_replacing_odd_lot(tw, monkeypatch):
    calls = prepare_sale(tw, monkeypatch, "submitted")
    monkeypatch.setattr(tw.eng, "_ensure_disposition_sell_reserve", lambda sym, qty: (qty >= 1000, "預收失敗"))
    res = tw.eng.place_manual_bot_order("bot", "SELL", 2100, "sale")
    assert calls == [1000] and res["sent_quantity"] == 1000 and res["failed_quantity"] == 100
    assert res["t1_queued_quantity"] == 1000 and sale_children(tw.db) == {"sale|t1": EXPECTED_SALE["sale|t1"]}
    assert not tw.db.deferred_sale_ids()


@pytest.mark.parametrize("path", ["manual", "poll", "startup", "periodic"])
def test_nested_native_receipts_recover_both_children_once(tw, monkeypatch, tmp_path, path):
    calls = prepare_sale(tw, monkeypatch)
    tw.eng.place_manual_bot_order("bot", "SELL", 2100, "sale")
    row = tw.db.get_order_by_broker_id("whole")
    marker = "deferred_t1_plan:" + row.id
    plan = json.loads(tw.db.get_kv(marker))
    # Native writer stores scheduling attributes only in nested compensation records.
    native = {k: plan[k] for k in ("idempotency_key", "bot_id", "order_id", "today_rem_qty",
                                   "t1_rem_qty", "limit_price", "receipt", "today_receipt")}
    tw.db.set_kv(marker, json.dumps(native))
    if path == "manual":
        tw.eng.resolve_review_order(row.id, action="mark_filled", filled_quantity=1000,
                                    fill_price=100, fee_usd=0, idempotency_key="review")
        assert current(tw, row).manually_filled
    elif path == "poll":
        send(tw, replace(submitted(row), trade_date_ymd=DAY))
    else:
        # Synchronous fill committed, process exited before returning to the split loop.
        send_update = replace(submitted(row), status="filled", trade_date_ymd=DAY,
                              filled_qty=1000, avg_fill_price=100)
        tw.eng._process_single_order_update(send_update, manual_fee_override=0, placement=True)
        assert current(tw, row).status == "filled" and tw.db.get_kv(marker)
        tw.db.set_kv("order_acct:" + row.id, DIGEST)
        db = Database(tmp_path / "test.db")
        eng = type(tw.eng)(db, tw.md, auto_connect=False)
        monkeypatch.setattr(eng, "get_market_session", tw.eng.get_market_session)
        monkeypatch.setattr(db, "list_orders_needing_sync", lambda *a: [])
        if path == "startup":
            monkeypatch.setattr(eng, "sync_broker_orders", lambda **kw: [])
            eng.recover_on_startup()
        else:
            monkeypatch.setattr(eng.broker, "is_healthy", lambda: False)
            eng.sync_broker_orders(periodic=True)
            assert db.get_kv(marker) and not db.list_compensation_orders()
            monkeypatch.setattr(eng.broker, "is_healthy", lambda: True)
            eng.sync_broker_orders(periodic=True)
    tw.eng._recover_deferred_sales()
    assert not tw.db.get_kv(marker) and sale_children(tw.db) == EXPECTED_SALE
    assert len(tw.db.list_compensation_orders()) == 2 and calls == [1000]
    for child in tw.db.list_compensation_orders():
        assert child.rolled_order_ids == []
        for cid in (child.id, child.intent_id):
            assert tw.db.get_kv("comp_acct:" + cid) == tw.db.get_kv("order_acct:" + row.id)
    replay = tw.eng.place_manual_bot_order("bot", "SELL", 2100, "sale")
    assert (replay["today_queued_quantity"], replay["t1_queued_quantity"]) == (100, 1000)
    for name in ("today", "t1"):
        tw.eng.cancel_compensation_order(replay[name + "_compensation"]["id"])
    replay = tw.eng.place_manual_bot_order("bot", "SELL", 2100, "sale")
    for name in ("today", "t1"):
        assert replay[name + "_queued_quantity"] == 0
        assert replay[name + "_compensation"]["status"] == "cancelled_user"


@pytest.mark.parametrize("intent", ["sale|today", "sale|today_rem"])
def test_existing_child_without_cache_is_not_reserved_again(tw, monkeypatch, intent):
    prepare_sale(tw, monkeypatch)
    tw.eng.place_manual_bot_order("bot", "SELL", 2100, "sale")
    row = tw.db.get_order_by_broker_id("whole")
    plan = json.loads(tw.db.get_kv("deferred_t1_plan:" + row.id))
    saved = QueuedCompensationOrder.model_validate(plan["today_receipt"]["compensation"])
    saved.id, saved.intent_id = "legacy", intent
    tw.db.save_compensation_order(saved)
    send(tw, replace(submitted(row), trade_date_ymd=DAY))
    assert sale_children(tw.db) == {intent: (100, DAY), "sale|t1": (1000, "2026-12-02")}
    assert len(tw.db.list_compensation_orders()) == 2
    replay = tw.eng.place_manual_bot_order("bot", "SELL", 2100, "sale")
    assert replay["today_compensation"]["id"] == "legacy" and replay["failed_quantity"] == 0


@pytest.mark.parametrize("guard", ["cancel", "cycle", "holdings", "kill", "cancel_marker"])
def test_restart_revalidates_deferred_sale_before_reserving(tw, monkeypatch, guard):
    prepare_sale(tw, monkeypatch)
    tw.eng.place_manual_bot_order("bot", "SELL", 2100, "sale")
    row = tw.db.get_order_by_broker_id("whole")
    row.status = "submitted"
    row.user_cancel_requested = guard == "cancel"
    tw.db.save_order(row)
    if guard == "kill":
        monkeypatch.setattr(tw.eng, "is_kill_switch_active", lambda *a: True)
    if guard == "cancel_marker":
        tw.db.set_kv("comp_rem_cancelled:sale", "1")
    if guard in ("cycle", "holdings"):
        bot = tw.db.get_bot("bot")
        if guard == "cycle":
            bot.cycle_count += 1
        else:
            bot.total_shares -= 1
        tw.db.save_bot(bot)
    tw.eng._recover_deferred_sales()
    assert not tw.db.list_compensation_orders() and not tw.db.deferred_sale_ids()


def test_full_t1_replay_refreshes_compensation_and_schedule(tw, monkeypatch):
    seed(tw, "bot", 100, 10000)
    tw.md.set_override("SMH", 100)
    monkeypatch.setattr(tw.eng, "_t0_locked", lambda **kw: 100)
    receipt = tw.eng.place_manual_bot_order("bot", "SELL", 100, "all")
    assert receipt["compensation"]["scheduled_open_tw"].endswith("09:00")
    tw.eng.cancel_compensation_order(receipt["compensation"]["id"])
    replay = tw.eng.place_manual_bot_order("bot", "SELL", 100, "all")
    assert replay["compensation"]["status"] == replay["t1_compensation"]["status"] == "cancelled_user"
    assert not replay["queued"] and replay["t1_queued_quantity"] == 0


@pytest.mark.parametrize("first", [False, True])
def test_spot_timeout_only_counts_immediate_shares_even_before_leg_zero(tw, first):
    comp = reservation(id="next", quantity=1000, action="SELL")
    tw.db.save_compensation_order(comp)
    tw.db.save_idempotency_result("split", dict(kind="spot", result=dict(
        compensation=comp.model_dump(), immediate_quantity=1100, requested_quantity=2100, t1_deferred_quantity=1000)))
    if first:
        row = order(tw, "SELL", qty=1000)
        row.idempotency_key = "split|twleg|0"
        tw.db.save_order(row)
    receipt = spot_receipt.saved_receipt(tw.db, "split", 2100)
    assert receipt["sent_quantity"] == (1000 if first else 0)
    assert receipt["execution_summary"]["unknown_shares"] == (100 if first else 1100)
    assert receipt["failed_quantity"] == 0 and not receipt["partial_failure"]


@pytest.mark.parametrize("us", [False, True])
def test_slash_date_is_an_exchange_day_not_taipei_midnight(us):
    upd = parse_execution(NS(status="Submitted", order_datetime="2026/12/17"), order_id="date",
                          symbol="SMH", action="BUY", quantity=2, limit=10, us=us)
    assert upd.trade_date_ymd == "2026-12-17" and not upd.identity_conflict
