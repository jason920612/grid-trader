"""R31 recovery and parity checks with synthetic brokers and isolated SQLite ledgers."""
import json
import time
from dataclasses import replace
from datetime import datetime, timezone
from types import SimpleNamespace as NS

import pytest

from backend.brokers.base import BrokerOrderResult
from backend.brokers.shioaji_common import account_digest
from backend.brokers.shioaji_tw import ShioajiTWBroker
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.database import Database, utc_now_iso
from backend.models import AppSettings
from backend.tests.test_custom_etf_bots import MON, TUE, Rig
from backend.tests.test_wave18_parity import order, rig, seed
from backend.tests.test_wave19_parity import current, send, submitted, tw
from backend.tests.test_wave20_parity import DAY
from backend.tests.test_wave30_parity import DIGEST, LIVE, rejected_basket, reservation


@pytest.mark.parametrize("legacy", ["shares", "corrupt", "empty"])
def test_first_pin_checks_constituents_and_fails_closed(tmp_path, legacy):
    db = Database(tmp_path / "live.db", fixed_mode=LIVE)
    seed(NS(db=db), "etf", 0, 0)
    if legacy == "shares":
        etf = db.get_custom_etf("etf")
        etf.constituents.append(etf.constituents[0].model_copy(update={"symbol": "QQQ", "shares": 1}))
        db.save_custom_etf(etf)
    elif legacy == "corrupt":
        with db.atomic() as conn:
            conn.execute("UPDATE custom_etfs SET data = '{'")
    assert db.verify_live_account(LIVE, DIGEST, allow_pin=True) is (legacy == "empty")
    assert db.get_kv("broker_pinned_acct:" + LIVE) == (DIGEST if legacy == "empty" else None)


def test_orderless_gap_requires_basket_proof_even_with_pinned_session(tmp_path):
    db = Database(tmp_path / "live.db", fixed_mode=LIVE)
    assert db.verify_live_account(LIVE, DIGEST)
    gap = reservation(is_gap_fill=True, etf_basket_id="lost", intent_id="buy|gap:SMH")
    db.save_compensation_order(gap)
    assert not db.comp_accounts(gap)
    assert all(not db.get_kv("comp_acct:" + k) for k in (gap.id, gap.intent_id))
    db.set_kv("basket_acct:lost", "original")
    db.save_compensation_order(gap)
    assert db.comp_accounts(gap) == {"original"}
    assert not db.verify_live_account(LIVE, DIGEST, allow_pin=False, check_conflicts=True)
    assert db.comp_accounts(reservation(id="other", etf_basket_id="lost")) == {"original"}


def test_live_fire_crash_before_leg_zero_and_after_hours_replay(tmp_path, monkeypatch):
    r = Rig(tmp_path, LIVE)
    bot = r.eng.create_bot(r.req(immediate_first_tranche=False))

    def crash(*args, **kwargs):
        raise RuntimeError("before leg zero")

    monkeypatch.setattr(r.eng, "_send_etf_basket", crash)
    with pytest.raises(RuntimeError, match="before leg zero"):
        r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="fire")
    basket = json.loads(r.db.get_kv("etf_manual_trigger:fire"))["basket_id"]
    assert r.db.get_kv("basket_acct:" + basket) == DIGEST
    assert not r.db.list_orders_by_etf_basket(basket)
    r.at("after_hours", MON)
    replay = r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="fire")
    assert replay["idempotent_replay"] and replay["has_pending_gap_intent"] is True
    assert replay["queued"] is False and replay["queued_comp_ids"] == [] and not r.gaps()
    assert "已觸發" in replay["message"] and "下一個可交易時段" in replay["message"]
    assert "目前沒有待送出的補買預約" not in replay["message"]
    r.at("rth", TUE)
    resumed = r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="fire")
    assert resumed["queued"] and not resumed.get("has_pending_gap_intent")
    assert len(r.gaps()) == len(r.basket) and not r.sent
    for comp in r.gaps():
        assert comp.etf_basket_id == basket and r.eng._comp_account_matches(comp)
        assert all(r.db.get_kv("comp_acct:" + k) == DIGEST for k in (comp.id, comp.intent_id))


def test_live_trigger_failure_rolls_back_basket_binding(tmp_path, monkeypatch):
    r = Rig(tmp_path, LIVE)
    bot = r.eng.create_bot(r.req(immediate_first_tranche=False))
    write = r.db.set_kv
    bindings = []

    def fail(key, value):
        if key.startswith("basket_acct:"):
            bindings.append(key)
        if key == "etf_manual_trigger:abort":
            raise RuntimeError("trigger write")
        return write(key, value)

    monkeypatch.setattr(r.db, "set_kv", fail)
    with pytest.raises(RuntimeError, match="trigger write"):
        r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="abort")
    assert len(bindings) == 1 and r.db.get_kv(bindings[0]) is None
    assert not r.bot(bot.id).tranches[0].etf_fired_date and not r.sent


@pytest.mark.parametrize("opening,ready", [(True, False), (False, False), (100, True)])
def test_tw_stream_open_is_a_price(rig, opening, ready):
    broker = ShioajiTWBroker(AppSettings(), rig.md)
    broker._on_tw_tick(NS(code="2330", open=opening, close=100, datetime=datetime.now(timezone.utc)))
    quote = broker._snap_cache["2330"][1]
    assert quote.price == 100 and quote.rth_session_ready is ready


@pytest.mark.parametrize("via", ["tick", "snapshot"])
def test_first_us_resume_print_is_eligible_and_older_prints_are_fenced(rig, monkeypatch, via):
    broker = ShioajiUSBroker(AppSettings(), rig.md)
    stamp = datetime(2026, 12, 1, 15, tzinfo=timezone.utc).timestamp()
    monkeypatch.setattr(time, "time", lambda: stamp)
    broker._on_us_halt(NS(scope="symbol", code="SMH", is_halted=True, ts=stamp - 2))
    raw = NS(code="SMH", close=101, open=100, reference=100, ts=stamp, tradable_status=1)
    if via == "tick":
        broker._on_us_tick(raw)
    else:
        quote = broker._parse_snapshot_quote("SMH", raw)
        assert quote is not None
        broker._store_us_quote("SMH", time.monotonic(), quote)
    assert broker._resume_after_ts["SMH"] == stamp - 1
    first = broker._snap_cache["SMH"][1]
    assert first.price == 101 and first.rth_session_ready and not first.is_halted
    for prior in (stamp - 1, stamp - .5):
        raw.ts, raw.close = prior, 102
        assert broker._parse_snapshot_quote("SMH", raw) is None
        broker._on_us_tick(raw)
        assert broker._snap_cache["SMH"][1] == first
    broker._on_us_halt(NS(scope="symbol", code="SMH", is_halted=True, ts=stamp + 1))
    broker._on_us_halt(NS(scope="symbol", code="SMH", is_halted=False, ts=stamp + 2))
    assert broker._before_us_resume("SMH", stamp + 2)


def interrupted_sale(r, monkeypatch, shares=3100):
    """The first whole-lot order reached the broker. No other lot was sent."""
    seed(r, "bot", shares, shares * 100)
    if r.db.active_mode == "shioaji_tw_live":
        r.at("rth", DAY)
        r.price("SMH", 100)
        monkeypatch.setattr(r.eng, "_tw_today", lambda: DAY)
    else:
        r.md.set_override("SMH", 100)
    monkeypatch.setattr(r.eng, "_t0_locked", lambda **kw: 1000)
    calls = []

    def place(req, **kw):
        calls.append(req.quantity)
        return BrokerOrderResult("first", "unknown", None, 0, 0)

    monkeypatch.setattr(r.eng.broker, "place_order", place)
    r.eng.place_manual_bot_order("bot", "SELL", shares, "exit")
    assert calls == [shares - 1100] and not r.db.list_compensation_orders()
    row = r.db.get_order_by_broker_id("first")
    assert r.db.get_kv("deferred_t1_plan:" + row.id)
    return row


@pytest.mark.parametrize("source", ["order", "plan", "neither", "conflict"])
def test_independent_split_lots_keep_verified_account_and_native_terms(tmp_path, monkeypatch, source):
    r = Rig(tmp_path, "shioaji_tw_live")
    row = interrupted_sale(r, monkeypatch, 2100)
    marker = "deferred_t1_plan:" + row.id
    plan = json.loads(r.db.get_kv(marker))
    digest = account_digest(r.live.order_account_identity())
    assert plan["account_digest"] == r.db.get_kv("order_acct:" + row.id) == digest
    if source in ("plan", "neither"):
        r.db.delete_kv("order_acct:" + row.id)
    if source in ("order", "neither"):
        plan.pop("account_digest")
    if source == "conflict":
        plan["account_digest"] = "another"
    plan.update(limit_price=88, target_et_date="2026-12-03", reason="fallback", min_sell_floor_price=None)
    today = plan["today_receipt"]["compensation"]
    tomorrow = plan["receipt"]["compensation"]
    assert today["rolled_order_ids"] == tomorrow["rolled_order_ids"] == []
    today.update(min_sell_floor_price=98, original_trigger_price=99, reason="today")
    tomorrow.update(limit_price=97, reason="tomorrow")
    r.db.set_kv(marker, json.dumps(plan))
    row.status = "submitted"
    r.db.save_order(row)
    for _ in range(2):
        r.eng._recover_deferred_sales()
    if source in ("neither", "conflict"):
        assert r.db.get_kv(marker) and not r.db.list_compensation_orders()
        return
    lots = {c.intent_id: c for c in r.db.list_compensation_orders()}
    assert not r.db.get_kv(marker) and set(lots) == {"exit|today_rem", "exit|t1"}
    for child in lots.values():
        assert child.rolled_order_ids == [] and r.eng._comp_account_matches(child)
        for cid in (child.id, child.intent_id):
            assert r.db.get_kv("comp_acct:" + cid) == digest
    odd, later = lots["exit|today_rem"], lots["exit|t1"]
    assert (odd.quantity, odd.target_et_date, odd.reason, odd.original_trigger_price) == (100, DAY, "today", 99)
    assert odd.min_sell_floor_price == 98 and odd.scheduled_open_tw.endswith("08:30")
    assert (later.quantity, later.target_et_date, later.reason, later.original_trigger_price) == (
        1000, "2026-12-02", "tomorrow", 97)
    assert later.min_sell_floor_price is None and later.scheduled_open_tw.endswith("09:00")


def partial_sale(tw, monkeypatch):
    row = interrupted_sale(tw, monkeypatch)
    # Placement owns the split loop until it returns. Simulate a crash at this boundary.
    update = replace(submitted(row), status="partially_filled", trade_date_ymd=DAY,
                     filled_qty=1000, avg_fill_price=100)
    tw.eng._process_single_order_update(update, manual_fee_override=0, placement=True)
    row = current(tw, row)
    assert row.status == "partially_filled" and row.filled_quantity == 1000
    assert tw.db.get_kv("deferred_t1_plan:" + row.id) and not tw.db.list_compensation_orders()
    return row


def closing_report(row):
    return replace(submitted(row), status="cancelled", trade_date_ymd=DAY, filled_qty=1000,
                   avg_fill_price=100, cancel_quantity=1000)


@pytest.mark.parametrize("path", ["cancelled", "expired", "last_fill_at_close", "restart"])
def test_natural_expiry_preserves_all_2100_shares_once(tw, monkeypatch, path):
    monkeypatch.setattr(tw.eng, "_order_session_closed", lambda *a: True)
    row = interrupted_sale(tw, monkeypatch) if path == "last_fill_at_close" else partial_sale(tw, monkeypatch)
    if path == "expired":
        tw.eng._expire_order_after_close(row)
    elif path == "restart":
        row.status = "expired"
        tw.db.save_order(row)
        tw.eng._recover_deferred_sales()
    else:
        send(tw, closing_report(row))
    assert not tw.db.deferred_sale_ids()
    send(tw, closing_report(row))
    tw.eng._recover_deferred_sales()
    lots = tw.db.list_compensation_orders(status="queued")
    assert sum(c.quantity for c in lots) == tw.db.get_bot("bot").total_shares == 2100
    assert {c.intent_id: (c.quantity, c.rolled_order_ids) for c in lots} == {
        "exit|today_rem": (100, []), "exit|t1": (1000, []), "intent-" + row.id: (1000, [row.id]),
    }
    assert tw.eng._get_free_bot_sell_shares(tw.db.get_bot("bot"), t1=False) == 0


@pytest.mark.parametrize("why", ["user", "rejected", "intraday"])
def test_non_expiry_never_requeues_the_exit(tw, monkeypatch, why):
    row = interrupted_sale(tw, monkeypatch) if why == "rejected" else partial_sale(tw, monkeypatch)
    row.user_cancel_requested = why == "user"
    tw.db.save_order(row)
    monkeypatch.setattr(tw.eng, "_order_session_closed", lambda *a: why != "intraday")
    update = replace(submitted(row), status="rejected", trade_date_ymd=DAY) if why == "rejected" else closing_report(row)
    send(tw, update)
    assert current(tw, row).status == update.status
    assert not tw.db.list_compensation_orders() and not tw.db.deferred_sale_ids()


def test_conflicting_rejection_with_partial_fill_does_not_release_exit(tw, monkeypatch):
    row = partial_sale(tw, monkeypatch)
    monkeypatch.setattr(tw.eng, "_order_session_closed", lambda *a: True)
    send(tw, replace(closing_report(row), status="rejected", cancel_quantity=None))
    assert current(tw, row).status == "needs_review"
    assert not tw.db.list_compensation_orders() and tw.db.deferred_sale_ids() == [row.id]


def test_roll_and_independent_children_commit_together(tw, monkeypatch):
    row = partial_sale(tw, monkeypatch)
    monkeypatch.setattr(tw.eng, "_order_session_closed", lambda *a: True)
    save = tw.db.save_compensation_order

    def fail_last(item):
        if item.intent_id == "exit|t1":
            raise RuntimeError("last lot")
        return save(item)

    monkeypatch.setattr(tw.db, "save_compensation_order", fail_last)
    with pytest.raises(RuntimeError, match="last lot"):
        send(tw, closing_report(row))
    assert current(tw, row).status == "partially_filled" and not tw.db.list_compensation_orders()
    assert tw.db.get_kv("deferred_t1_plan:" + row.id)
    assert not tw.db.get_idempotency_result("exit|today_rem")


def permanent_reject(req):
    return BrokerOrderResult("", "rejected", None, 0, 0, message="憑證過期", error_code="ca_expired")


@pytest.mark.parametrize("legacy", [False, True])
def test_mid_basket_crash_never_refills_permanently_rejected_leg(tmp_path, monkeypatch, legacy):
    r = Rig(tmp_path)
    bot = r.eng.create_bot(r.req(immediate_first_tranche=False))
    monkeypatch.setattr(r.eng.broker, "place_order", permanent_reject)
    execute = r.eng._execute_etf_bot_leg

    def crash(*args, **kwargs):
        assert execute(*args, **kwargs)["outcome"] == "rejected"
        raise RuntimeError("mid basket")

    monkeypatch.setattr(r.eng, "_execute_etf_bot_leg", crash)
    with pytest.raises(RuntimeError, match="mid basket"):
        r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="buy")
    rejected, = r.db.list_orders()
    assert rejected.status == "rejected" and rejected.reject_category == "ca_expired"
    fresh = r.bot(bot.id)
    leg = next(l for l in fresh.tranches[0].etf_legs if l.symbol == rejected.symbol)
    assert "憑證過期" in leg.halt_reason and leg.attempts == 1
    if legacy:
        # Older writers committed the order but lost the per-leg outcome.
        leg.halt_reason, leg.last_error, leg.attempts = "", "", 0
        r.db.save_bot(fresh)
    for _ in range(2):
        replay = r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="buy")
        assert replay["rejected_count"] == 1
        assert {c.symbol for c in r.gaps()} == set(r.basket) - {rejected.symbol}
        leg = next(l for l in r.bot(bot.id).tranches[0].etf_legs if l.symbol == rejected.symbol)
        assert "憑證過期" in leg.halt_reason and leg.attempts == 1


def test_rejection_and_halt_roll_back_together(tmp_path, monkeypatch):
    r = Rig(tmp_path)
    bot = r.eng.create_bot(r.req(immediate_first_tranche=False))
    save = r.db.save_bot

    def fail_halt(record):
        if any(l.halt_reason for l in record.tranches[0].etf_legs):
            raise RuntimeError("halt write")
        return save(record)

    monkeypatch.setattr(r.db, "save_bot", fail_halt)
    monkeypatch.setattr(r.eng.broker, "place_order", permanent_reject)
    with pytest.raises(RuntimeError, match="halt write"):
        r.eng.place_manual_bot_order(bot.id, "BUY", idempotency_key="rollback")
    draft, = r.db.list_orders()
    assert draft.status == "pending_submit" and not draft.reject_category
    assert not r.eng._queue_etf_gaps(bot.id)


def test_late_fill_recovers_skipped_first_tranche_and_unlocks_second(tmp_path):
    r, bid, _ = rejected_basket(tmp_path, first=True)
    for gap in r.gaps():
        r.eng.cancel_compensation_order(gap.id)
    assert r.bot(bid).tranches[0].status == "skipped"
    late = r.db.list_orders()[0]
    late.status, late.reject_category = "cancelled", None
    r.db.save_order(late)
    send(r, replace(submitted(late), status="filled", filled_qty=late.quantity,
                    avg_fill_price=r.basket[late.symbol][0], trade_date_ymd=MON))
    bot = r.bot(bid)
    first = bot.tranches[0]
    assert first.status == "filled" and first.filled_shares == late.quantity
    assert r.eng._etf_first_tranche_filled(bot)
    r.script.clear()
    r.scale(.8)
    r.tick()
    assert r.bot(bid).tranches[1].etf_fired_date == MON


@pytest.mark.parametrize("leg_only", [False, True])
def test_skipped_recovery_uses_tranche_or_leg_fill_and_strict_anchor(tmp_path, leg_only):
    r, bid, _ = rejected_basket(tmp_path, first=True)
    for gap in r.gaps():
        r.eng.cancel_compensation_order(gap.id)
    bot = r.bot(bid)
    first = bot.tranches[0]
    assert first.status == "skipped"
    (first.etf_legs[0] if leg_only else first).filled_shares = 1
    r.eng._refresh_etf_basket_status(bot)
    assert first.filled_shares == 1 and first.status == "filled"
    for anchor in (None, -1, 0, 100):
        bot.t1_anchor_price = anchor
        assert r.eng._etf_first_tranche_filled(bot) is (anchor == 100)


@pytest.mark.parametrize("recover", [False, True])
def test_trimmed_execution_retains_plan_but_new_attempts_clear_it(tw, recover):
    item = tw.db.save_compensation_order(reservation(status="processing", quantity=200, planned_exec_qty=150))
    now = utc_now_iso()
    if recover:
        sent = order(tw, qty=100)
        sent.comp_id = item.id
        tw.db.save_order(sent)
        item.planned_exec_qty = None  # a stale in-memory copy must recover the durable plan
        assert tw.eng._restore_or_finalize_comp_item(item, "queued", "", now) == "finalized"
    else:
        tw.eng._finalize_executed_comp_with_shortfall(item, 150, 100, "partial", now)
    saved = tw.db.get_compensation_order(item.id)
    assert saved.status == item.status == "executed" and saved.planned_exec_qty == item.planned_exec_qty == 150
    rem = tw.db.get_compensation_order(item.id + "-rem")
    assert rem.status == "queued" and rem.quantity == 50 and rem.planned_exec_qty is None
    rem.status, rem.planned_exec_qty = "processing", 20
    tw.db.save_compensation_order(rem)
    assert tw.eng._restore_or_finalize_comp_item(rem, "queued", "retry", now) == "restored"
    assert tw.db.get_compensation_order(rem.id).planned_exec_qty is None


def test_etf_bot_refill_orders_link_to_their_own_compensation(tmp_path):
    r, bid, _ = rejected_basket(tmp_path)
    gaps = r.gaps()
    assert len(gaps) == len(r.basket)
    assert all(l.attempts == 1 for l in r.bot(bid).tranches[1].etf_legs)
    r.script.clear()
    r.due_now()
    r.eng.process_compensation_queue()
    for gap in gaps:
        placed, = r.db.find_orders_by_comp_id(gap.id)
        assert placed.comp_id == gap.id and placed.symbol == gap.symbol and placed.bot_id == bid
        assert placed.etf_basket_id == gap.etf_basket_id and placed.status == "filled"
        assert r.db.get_compensation_order(gap.id).status == "executed"


@pytest.mark.parametrize("qty", [1000, 200])
def test_manual_bot_limit_sell_comp_preserves_floor_and_band_wait(tw, monkeypatch, qty):
    seed(tw, "bot", qty, qty * 100)
    bot = tw.db.get_bot("bot")
    tw.md.set_override(bot.symbol, 98.0)
    monkeypatch.setattr(tw.eng, "_get_tw_price_limits", lambda sym: (88.0, 108.0))
    monkeypatch.setattr(tw.eng, "_tw_odd_lot_adjusted_limit", lambda side, q, sym, lim, ref: 97.0)
    item = tw.db.save_compensation_order(
        reservation(
            id=f"comp-mb-{qty}",
            source="bot",
            bot_id=bot.id,
            bot_name=bot.name,
            symbol=bot.symbol,
            action="SELL",
            order_type="LMT",
            leg_type="manual_bot",
            cycle_count=bot.cycle_count,
            quantity=qty,
            original_trigger_price=100.0,
            min_sell_floor_price=100.0,
            tif="ROD",
            target_et_date=tw.eng.get_market_session().et_date_str,
        )
    )
    tw.eng.process_compensation_queue(force_simulate_open=True)
    orders = tw.db.find_orders_by_comp_id(item.id)
    assert len(orders) == 1 and orders[0].limit_price >= 100.0
    bot = tw.db.get_bot("bot")
    bot.total_shares = qty * 2
    tw.db.save_bot(bot)
    bw = tw.db.save_compensation_order(
        reservation(
            id=f"comp-mb-bw-{qty}",
            source="bot",
            bot_id=bot.id,
            bot_name=bot.name,
            symbol=bot.symbol,
            action="SELL",
            order_type="LMT",
            leg_type="manual_bot",
            cycle_count=bot.cycle_count,
            quantity=qty,
            original_trigger_price=100.0,
            min_sell_floor_price=100.0,
            tif="ROD",
            target_et_date=tw.eng.get_market_session().et_date_str,
        )
    )
    tw.md.set_override(bot.symbol, 90.0)
    monkeypatch.setattr(tw.eng, "_get_tw_price_limits", lambda sym: (81.0, 99.0))
    tw.eng.process_compensation_queue(force_simulate_open=True)
    assert tw.db.get_compensation_order(bw.id).wait_code == "band_wait"
    assert not tw.db.find_orders_by_comp_id(bw.id)
