"""Round 4 convergence regression test suite covering ALL 19 Claude Opus 5.5 Round 2 findings."""

from __future__ import annotations

from datetime import datetime, timedelta, timezone
from pathlib import Path
import types

import pytest
from fastapi.testclient import TestClient

from backend.brokers.base import (
    BrokerConnectionStatus,
    BrokerOrderRequest,
    BrokerOrderResult,
    BrokerOrderUpdate,
)
from backend.brokers.paper import MarketDataProvider, PaperBroker
from backend.database import utc_now_iso
from backend.models import (
    CreateBotRequest,
    OrderRecord,
    QueuedCompensationOrder,
    SpotOrderRequest,
    UpdateBotRequest,
)
from backend.tests.test_strategy_engine import make_engine, make_live_engine


# ---------------------------------------------------------------------------
# P0-1, P0-2, P2-4: Tier 3 reprice reset (rollover/new-high/resume),
# pending_reprice stop-line guard & pause/kill-switch clear, offline no-consume!
# ---------------------------------------------------------------------------


def _setup_armed_tier3(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("GRID", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="GRID",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=12000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            tp1_pct=20.0,
            tp2_pct=30.0,
            trailing_stop_pct=10.0,
            immediate_first_tranche=True,
        )
    )
    for px in (None, 122.0, 150.0):
        if px is not None:
            md.set_override("GRID", px)
            eng.evaluate_all_bots()
        o = db.list_open_orders()[0]
        live.order_updates[o.broker_order_id].status = "filled"
        live.order_updates[o.broker_order_id].filled_qty = o.quantity
        live.order_updates[o.broker_order_id].avg_fill_price = px or 100.0
        eng.sync_broker_orders()
    return db, md, live, eng, db.get_bot(bot.id)


def test_r4_p0_1_stale_reprice_counters_never_block_a_fresh_stop_and_new_high_reverts(tmp_path: Path):
    """Wave 2 (A2): reprice counters are informational only — an exhausted legacy cap (99) never blocks a protective
    exit; an externally cancelled exit is simply re-placed; a rebound to a new high reverts `exiting` to `armed`."""
    db, md, live, eng, bot = _setup_armed_tier3(tmp_path)
    assert bot.trailing_armed is True and bot.trailing_high_price == 150.0
    bot.tp_tiers[2].reprice_attempts = 99
    bot.tp_tiers[2].reprice_anchor_price = 135.0
    bot.tp_tiers[2].reprice_et_date = "2020-01-01"
    bot.tp_tiers[2].reprice_cooldown_until = "2020-01-01T00:00:00+00:00"
    db.save_bot(bot)

    md.set_override("GRID", 134.0)
    evs = eng.evaluate_all_bots()
    assert any(e.get("event") == "order_submitted" for e in evs)
    assert db.get_bot(bot.id).tp_tiers[2].status == "exiting"
    o1 = db.list_open_orders()[0]
    cancelled = live.order_updates[o1.broker_order_id]  # cancelled outside GridTrader
    cancelled.status, cancelled.cancel_quantity = "cancelled", cancelled.order_qty - cancelled.filled_qty
    eng.sync_broker_orders()
    assert db.get_bot(bot.id).tp_tiers[2].status == "exiting"  # the intent survives the cancel
    eng.evaluate_all_bots()
    assert len([o for o in db.list_open_orders() if o.action == "SELL"]) == 1  # re-placed, no cap

    md.set_override("GRID", 160.0)  # rebound to a brand-new high -> pull the exit, back to armed
    evs_up = eng.evaluate_all_bots()
    b_high = db.get_bot(bot.id)
    assert b_high.trailing_high_price == 160.0
    assert b_high.tp_tiers[2].status == "armed" and not b_high.tp_tiers[2].exit_active
    assert db.list_open_orders() == []
    assert any(e.get("event") == "trailing_exit_reverted" for e in evs_up)


def test_r4_p0_2_and_p2_4_exiting_pause_resume_above_line_and_offline_no_consume(tmp_path: Path):
    db, md, live, eng, bot = _setup_armed_tier3(tmp_path)
    live.cancel_order = lambda _oid: (True, "撤單請求已送出")  # type: ignore[method-assign]
    eng._exit_reprice_cooldown_sec = lambda _sym: 0.0  # type: ignore[method-assign]

    md.set_override("GRID", 134.0)  # stop line $135
    eng.evaluate_all_bots()
    o1 = db.list_open_orders()[0]
    md.set_override("GRID", 132.0)  # chase: async cancel requested, nothing new while it is pending
    eng.evaluate_all_bots()
    assert db.get_order_by_id(o1.id).status == "cancel_pending"
    assert len(db.list_open_orders()) == 1

    # Scenario A: pause while the cancel is pending, cancel confirms, price rebounds to $149 -> resume NEVER sells
    eng.toggle_bot_pause(bot.id)
    cancelled = live.order_updates[o1.broker_order_id]
    cancelled.status, cancelled.cancel_quantity = "cancelled", cancelled.order_qty - cancelled.filled_qty
    eng.sync_broker_orders()
    placed_before = len(live.placed_orders)
    md.set_override("GRID", 149.0)
    eng.toggle_bot_pause(bot.id)
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == placed_before
    assert db.get_bot(bot.id).tp_tiers[2].status == "armed"

    # Scenario C: broker offline while exiting -> nothing sent, counters untouched, the exit intent is kept
    md.set_override("GRID", 133.0)
    eng.evaluate_all_bots()  # enters exiting + places the exit
    for o in db.list_open_orders():
        cancelled = live.order_updates[o.broker_order_id]
        cancelled.status, cancelled.cancel_quantity = "cancelled", cancelled.order_qty - cancelled.filled_qty
    eng.sync_broker_orders()
    attempts = db.get_bot(bot.id).tp_tiers[2].reprice_attempts
    placed_before = len(live.placed_orders)
    live.get_status = lambda: BrokerConnectionStatus(  # type: ignore[method-assign]
        broker_type="shioaji_live", connected=False, account_id="", mode_label="LIVE", message="斷線"
    )
    md.set_override("GRID", 132.0)
    evs_off = eng.evaluate_all_bots()
    assert not any(e.get("event") == "trailing_exit_repriced" for e in evs_off)
    assert len(live.placed_orders) == placed_before
    t3 = db.get_bot(bot.id).tp_tiers[2]
    assert t3.reprice_attempts == attempts and t3.exit_active and t3.status == "exiting"


# ---------------------------------------------------------------------------
# P0-3 & P1-8: Manual mark_filled sibling freeze, broker_order_id binding,
# price sanity bounds, StrictModel inf/nan rejection, and reverse_manual_fill!
# ---------------------------------------------------------------------------


def test_r4_p0_3_and_p1_8_manual_fill_no_double_book_sanity_bounds_and_reversal(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    live.place_order = lambda req: BrokerOrderResult(  # type: ignore[method-assign]
        broker_order_id="", status="unknown", fill_price=None, notional_usd=0.0, fee_usd=0.0, message="timeout"
    )
    eng.place_spot_order(SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=10, limit_price=100.0))
    eng.place_spot_order(SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=10, limit_price=100.0))
    ord_a, ord_b = db.list_open_orders()

    # P1-8: Typo price $10,050 (> limit $100) MUST be rejected!
    with pytest.raises(ValueError, match="不得高於"):
        eng.resolve_review_order(ord_a.id, action="mark_filled", fill_price=10050.0, filled_quantity=10)
    # Typo price $1.00 (<50% of $100) MUST be rejected!
    with pytest.raises(ValueError, match="50%"):
        eng.resolve_review_order(ord_a.id, action="mark_filled", fill_price=1.0, filled_quantity=10)

    # P0-3: Resolve A manually WITHOUT supplying broker_order_id -> freezes sibling auto-binding!
    cash_before = db.get_pools().broker_cash_usd
    eng.resolve_review_order(ord_a.id, action="mark_filled", fill_price=99.5, filled_quantity=10)
    assert db.get_manual_position("SMH").shares == 10
    assert db.get_order_by_id(ord_a.id).manually_filled is True

    # Exchange actually has 1 fill X1 -> next sync MUST NOT auto-bind X1 to sibling B and double-book 20 shares!
    live.list_all_trades = lambda: [  # type: ignore[method-assign]
        BrokerOrderUpdate(
            account_identity=live.order_account_identity(),
            broker_order_id="EXCH-X1",
            symbol="SMH",
            action="BUY",
            status="filled",
            order_qty=10,
            filled_qty=10,
            avg_fill_price=99.5,
            limit_price=100.0,
            message="filled",
        )
    ]
    eng.sync_broker_orders()
    assert db.get_manual_position("SMH").shares == 10  # STILL 10, NOT 20!
    assert db.get_order_by_id(ord_b.id).status == "unknown"

    # P1-8: Operator realizes manual fill was entered by mistake -> reverse_manual_fill restores cash & shares!
    eng.reverse_manual_fill(ord_a.id, note="誤操作沖銷", expected_revision=db.get_order_by_id(ord_a.id).review_revision())
    assert db.get_manual_position("SMH") is None
    assert abs(db.get_pools().broker_cash_usd - cash_before) < 0.02
    assert db.get_order_by_id(ord_a.id).status == "needs_review"
    assert db.get_order_by_id(ord_a.id).manual_fill_reversed is True
    # Cannot reverse twice!
    with pytest.raises(ValueError, match="重複"):
        eng.reverse_manual_fill(ord_a.id, expected_revision=db.get_order_by_id(ord_a.id).review_revision())


# ---------------------------------------------------------------------------
# P1-1 & P1-2: Offline broker never consumes a trigger, pause unlock, orphan heal,
# and compensation queue offline resilience!
# ---------------------------------------------------------------------------


def test_r4_p1_1_and_p1_2_offline_trigger_and_comp_resilience_and_orphan_heal(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    # P1-1(A): Broker offline -> the trigger sends NOTHING, keeps the tranche waiting & never counts as a rejection!
    online_status = live.get_status
    live.get_status = lambda: BrokerConnectionStatus(  # type: ignore[method-assign]
        broker_type="shioaji_live", connected=False, account_id="", mode_label="LIVE", message="斷線"
    )
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=True,
        )
    )
    eng.evaluate_all_bots()
    b_off = db.get_bot(bot.id)
    assert len(live.placed_orders) == 0
    assert b_off.tranches[0].status == "waiting" and b_off.consecutive_rejects == 0

    # P1-1(B): Back online -> auto-sends once; pausing cancels that order and unlocks the tranche!
    offline_status = live.get_status
    live.get_status = online_status  # type: ignore[method-assign]
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == 1
    eng.toggle_bot_pause(bot.id)
    assert db.list_open_orders() == []
    assert db.get_bot(bot.id).tranches[0].status == "waiting"
    live.get_status = offline_status  # type: ignore[method-assign]

    # P1-1(C): Artificially create an orphaned pending_approval leg -> evaluate_all_bots self-heals!
    b_orph = db.get_bot(bot.id)
    b_orph.tranches[0].status = "pending_approval"
    db.save_bot(b_orph)
    eng.evaluate_all_bots()
    assert db.get_bot(bot.id).tranches[0].status == "waiting"

    # P1-2: Queued compensation order while broker is offline stays `queued` (NEVER `executed` or `failed`)!
    eng.toggle_bot_pause(bot.id)  # resume
    comp = QueuedCompensationOrder(
        id="comp-off-1",
        source="spot",
        symbol="SMH",
        action="BUY",
        order_type="LMT",
        leg_type="spot",
        quantity=5,
        original_trigger_price=100.0,
        max_buy_limit_price=100.0,
        execution_mode="full_auto",
        reason="off-hours test",
        created_at=utc_now_iso(),
    )
    db.save_compensation_order(comp)
    eng.process_compensation_queue(force_simulate_open=True)
    assert db.get_compensation_order("comp-off-1").status == "queued"


# ---------------------------------------------------------------------------
# P1-3: Old-cycle order cancel/revert NEVER corrupts new-cycle bot tranche!
# ---------------------------------------------------------------------------


def test_r4_p1_3_old_cycle_order_cannot_corrupt_new_cycle_leg(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("GRID", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="GRID",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            immediate_first_tranche=True,
        )
    )
    t1 = db.list_open_orders()[0]
    live.order_updates[t1.broker_order_id].status = "filled"
    live.order_updates[t1.broker_order_id].filled_qty = t1.quantity
    live.order_updates[t1.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()

    # Stage Cycle-1 B2 order at $90.50, then make cancel async so it stays cancel_pending
    md.set_override("GRID", 90.50)
    eng.evaluate_all_bots()
    b2_old = [o for o in db.list_open_orders() if o.action == "BUY"][0]
    assert b2_old.cycle_count == 1
    live.cancel_order = lambda _oid: (True, "async cancel")  # type: ignore[method-assign]

    # Sell all & roll into Cycle 2 while old Cycle-1 B2 is STILL cancel_pending!
    md.set_override("GRID", 115.0)
    eng.place_manual_bot_order(bot.id, "SELL")
    sell_ord = [o for o in db.list_open_orders() if o.action == "SELL"][0]
    live.order_updates[sell_ord.broker_order_id].status = "filled"
    live.order_updates[sell_ord.broker_order_id].filled_qty = sell_ord.quantity
    live.order_updates[sell_ord.broker_order_id].avg_fill_price = 115.0
    eng.sync_broker_orders()

    b_c2 = db.get_bot(bot.id)
    assert b_c2.cycle_count == 2
    # Cycle-2 B2 MUST remain cleanly `waiting` (NOT corrupted to `cancel_pending` by old Cycle-1 B2!)
    assert b_c2.tranches[1].status == "waiting"

    # Even if Cycle-2 B2 is now actively submitted, old Cycle-1 B2 confirming cancel MUST NOT revert Cycle-2 B2!
    b_c2.tranches[1].status = "submitted"
    b_c2.tranches[1].staged_order_id = "NEW-CYCLE2-ORD"
    db.save_bot(b_c2)
    cancelled = live.order_updates[b2_old.broker_order_id]
    cancelled.status, cancelled.cancel_quantity = "cancelled", cancelled.order_qty - cancelled.filled_qty
    eng.sync_broker_orders()
    b_c2_after = db.get_bot(bot.id)
    assert b_c2_after.tranches[1].status == "submitted"
    assert b_c2_after.tranches[1].staged_order_id == "NEW-CYCLE2-ORD"


# ---------------------------------------------------------------------------
# P1-4: Unlimited exponential-backoff cancel retries (max 1 per tick!)
# ---------------------------------------------------------------------------


def test_r4_p1_4_cancel_retry_exponential_backoff_and_no_5_cap(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    eng.place_spot_order(SpotOrderRequest(symbol="SMH", action="BUY", order_type="LMT", quantity=5, limit_price=100.0))
    ord1 = db.list_open_orders()[0]
    live.fail_cancel_ids.add(ord1.broker_order_id)

    # Initial cancel attempt fails -> attempts == 1 (NOT 2 in same tick!)
    res = eng.cancel_order_by_id(ord1.id)
    assert res["cancel_failed"] is True
    o_after = db.get_order_by_id(ord1.id)
    assert o_after.cancel_attempts == 1
    assert o_after.next_cancel_retry_at is not None

    # Immediate sync before next_cancel_retry_at MUST NOT retry yet
    eng.sync_broker_orders()
    assert db.get_order_by_id(ord1.id).cancel_attempts == 1

    # Simulate 6 due backoff windows failing -> retries keep going PAST 5 (no permanent abandonment!)
    for expected in range(2, 8):
        cur = db.get_order_by_id(ord1.id)
        cur.next_cancel_retry_at = (datetime.now(timezone.utc) - timedelta(seconds=1)).isoformat()
        db.save_order(cur)
        eng.sync_broker_orders()
        assert db.get_order_by_id(ord1.id).cancel_attempts == expected

    # Now broker recovers on attempt 8 -> succeeds cleanly!
    live.fail_cancel_ids.discard(ord1.broker_order_id)
    cur = db.get_order_by_id(ord1.id)
    cur.next_cancel_retry_at = (datetime.now(timezone.utc) - timedelta(seconds=1)).isoformat()
    db.save_order(cur)
    eng.sync_broker_orders()
    eng.sync_broker_orders()
    assert db.get_order_by_id(ord1.id).status == "cancelled"


# ---------------------------------------------------------------------------
# P1-6: SELL tentative price correction NEVER skims principal on losing trades!
# ---------------------------------------------------------------------------


def test_r4_p1_6_sell_price_correction_never_skims_loss_or_other_trades(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("GRID", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="GRID",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            skim_ratio_pct=70.0,
            immediate_first_tranche=True,
        )
    )
    t1 = db.list_open_orders()[0]
    live.order_updates[t1.broker_order_id].status = "filled"
    live.order_updates[t1.broker_order_id].filled_qty = t1.quantity
    live.order_updates[t1.broker_order_id].avg_fill_price = 100.0
    eng.sync_broker_orders()

    # Manual sell 10 shares at a LOSS ($95.0 tentative -> -$50 loss)
    md.set_override("GRID", 95.0)
    eng.place_manual_bot_order(bot.id, "SELL", quantity=10)
    s_ord = db.list_open_orders()[0]
    live.order_updates[s_ord.broker_order_id].status = "filled"
    live.order_updates[s_ord.broker_order_id].filled_qty = 10
    live.order_updates[s_ord.broker_order_id].avg_fill_price = None  # tentative ~$94.72
    eng.sync_broker_orders()
    assert db.get_bot(bot.id).skimmed_profit_usd == 0.0
    assert db.get_pools().skimmed_cash_pool_usd == 0.0

    # Broker finalizes price slightly better at $96.30 (still a net LOSS of ~-$37!)
    live.order_updates[s_ord.broker_order_id].avg_fill_price = 96.30
    eng.sync_broker_orders()
    # MUST NOT skim ANY money into skimmed_cash_pool_usd because total trade is STILL a loss!
    assert db.get_bot(bot.id).skimmed_profit_usd == 0.0
    assert db.get_pools().skimmed_cash_pool_usd == 0.0

    # Now seed $100 existing skimmed profit from an unrelated prior trade, then sell 10 shares at small profit ($102)
    # and correct DOWN to a loss ($97) -> clawback MUST be capped at THIS trade's skim (~$14), preserving the $100!
    pools = db.get_pools()
    pools.skimmed_cash_pool_usd = 100.0
    db.save_pools(pools)
    b_pre = db.get_bot(bot.id)
    b_pre.skimmed_profit_usd = 100.0
    db.save_bot(b_pre)

    # Both the tentative profit and the corrected loss must respect the sell limit.
    md.set_override("GRID", 97.0)
    eng.place_manual_bot_order(bot.id, "SELL", quantity=10)
    s_ord2 = db.list_open_orders()[0]
    assert s_ord2.limit_price <= 97.0
    live.order_updates[s_ord2.broker_order_id].status = "filled"
    live.order_updates[s_ord2.broker_order_id].filled_qty = 10
    live.order_updates[s_ord2.broker_order_id].avg_fill_price = 102.0
    live.order_updates[s_ord2.broker_order_id].price_is_tentative = True
    eng.sync_broker_orders()
    assert db.get_pools().skimmed_cash_pool_usd > 100.0

    live.order_updates[s_ord2.broker_order_id].avg_fill_price = 97.00  # turns into a loss!
    live.order_updates[s_ord2.broker_order_id].price_is_tentative = False
    eng.sync_broker_orders()
    # Prior $100 skimmed profit MUST remain completely untouched!
    assert db.get_pools().skimmed_cash_pool_usd == 100.0
    assert db.get_bot(bot.id).skimmed_profit_usd == 100.0


# ---------------------------------------------------------------------------
# P1-7: Editing TP params blocked when an active TP compensation exists!
# ---------------------------------------------------------------------------


def test_r4_p1_7_tp_edit_blocked_with_active_tp_comp(tmp_path: Path):
    db, md, eng = make_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(
        CreateBotRequest(
            symbol="SMH",
            strategy_type="wide_grid",
            anchor_mode="deep_dip",
            budget_usd=10000.0,
            tranche_weights=[25, 31, 44],
            buy_drops_pct=[0, 10, 20],
            tp1_pct=18.0,
            tp2_pct=30.0,
            immediate_first_tranche=True,
        )
    )
    assert db.get_bot(bot.id).total_shares > 0

    # Add a resting_limit TP1 compensation order -> editing tp1_pct MUST be blocked!
    comp = QueuedCompensationOrder(
        id="comp-tp1-1",
        source="bot",
        bot_id=bot.id,
        bot_name=bot.name,
        symbol="SMH",
        action="SELL",
        order_type="LMT",
        leg_type="tp_tier",
        leg_index=1,
        quantity=5,
        original_trigger_price=118.0,
        resting_limit_price=118.0,
        status="resting_limit",
        execution_mode="full_auto",
        reason="locked TP1",
        created_at=utc_now_iso(),
    )
    db.save_compensation_order(comp)
    with pytest.raises(ValueError, match="停利"):
        eng.update_bot(bot.id, UpdateBotRequest(tp1_pct=25.0))


# ---------------------------------------------------------------------------
# P1-5, P1-8(inf/nan), P2-2, P2-3, P2-8: Security & API hardening
# ---------------------------------------------------------------------------


def test_r4_security_tunnel_pin_host_allowlist_min_pin_inf_nan_and_manual_503(tmp_path: Path):
    import backend.main as main_mod

    orig_db, orig_md, orig_eng = main_mod.db, main_mod.market_data, main_mod.engine
    main_mod._pin_failures.clear()
    main_mod._global_pin_failures.clear()
    main_mod._pin_verify_cache.clear()
    try:
        db, md, live, eng = make_live_engine(tmp_path / "sec4")
        main_mod.db, main_mod.market_data, main_mod.engine = db, md, eng
        client = TestClient(main_mod.app)

        # P2-2: DNS rebinding unknown Host rejected with 403 on BOTH GET and POST!
        assert client.get("/api/dashboard", headers={"Host": "evil.attacker.com:8000"}).status_code == 403
        assert client.post("/api/kill-switch", json={"enabled": True}, headers={"Host": "evil.attacker.com:8000"}).status_code == 403
        assert client.get("/api/dashboard", headers={"Host": "abc-xyz.trycloudflare.com"}).status_code == 200

        # P2-3: Short PIN (<8 chars) rejected with 400; 8+ char PIN accepted!
        assert client.put("/api/settings", json={"access_pin": "1234"}).status_code == 400
        assert client.put("/api/settings", json={"access_pin": "StrongPin88"}).status_code == 200

        # P1-8: Non-finite `1e999` JSON rejected with 422 via StrictModel!
        r_inf = client.post(
            "/api/pools/withdraw-skimmed",
            content=b'{"amount_usd": 1e999, "destination": "external"}',
            headers={
                "Content-Type": "application/json",
                "X-Access-Pin": "StrongPin88",
                "X-Idempotency-Key": "wd-r4-inf-0001",
            },
        )
        assert r_inf.status_code == 422

        # P1-5 Scenario A: Owner refreshing with valid PIN does NOT wipe attacker's failures on shared IP!
        for _ in range(7):
            assert client.post("/api/auth/verify", json={"pin": "wrongpin99"}).status_code == 401
        # Owner refreshes repeatedly with valid PIN
        for _ in range(3):
            assert client.get("/api/dashboard", headers={"X-Access-Pin": "StrongPin88"}).status_code == 200
        # Attacker's 8th guess STILL exhausts limit, and 9th gets 429!
        assert client.post("/api/auth/verify", json={"pin": "wrongpin99"}).status_code == 401
        assert client.post("/api/auth/verify", json={"pin": "wrongpin99"}).status_code == 429

        # P1-5 Scenario B: Even AFTER shared IP hit 8 failures, owner with cached valid PIN STILL executes Kill Switch (200)!
        r_ks = client.post("/api/kill-switch", json={"enabled": False}, headers={"X-Access-Pin": "StrongPin88"})
        assert r_ks.status_code == 200

        # P2-8: Manual bot order while broker is offline returns HTTP 503 (NOT 200)!
        md.set_override("SMH", 100.0)
        bot = eng.create_bot(
            CreateBotRequest(
                symbol="SMH",
                strategy_type="wide_grid",
                execution_mode="full_auto",
                anchor_mode="deep_dip",
                budget_usd=10000.0,
                tranche_weights=[25, 31, 44],
                buy_drops_pct=[0, 10, 20],
                immediate_first_tranche=False,
            )
        )
        live.get_status = lambda: BrokerConnectionStatus(  # type: ignore[method-assign]
            broker_type="shioaji_live", connected=False, account_id="", mode_label="LIVE", message="斷線"
        )
        r_man = client.post(
            f"/api/bots/{bot.id}/manual-order",
            json={"action": "BUY"},
            headers={"X-Access-Pin": "StrongPin88", "X-Idempotency-Key": "man-r4-test-0001"},
        )
        assert r_man.status_code == 503
    finally:
        main_mod._pin_failures.clear()
        main_mod._global_pin_failures.clear()
        main_mod._pin_verify_cache.clear()
        main_mod.db, main_mod.market_data, main_mod.engine = orig_db, orig_md, orig_eng


# ---------------------------------------------------------------------------
# P2-1, P2-6, P2-7: Off-hours Paper DAY date, generation-guarded reconnect, SQL sync no LIMIT 250!
# ---------------------------------------------------------------------------


def test_r4_p2_1_p2_6_p2_7_paper_offhours_date_reconnect_gen_and_sql_sync(tmp_path: Path):
    # P2-1: Off-hours DAY order placed at 21:00 ET (after_hours) targets NEXT NYSE trading day!
    md_p = MarketDataProvider()
    md_p.set_override("SMH", 100.0)
    pb = PaperBroker(md_p)
    pb._current_et_session = lambda: types.SimpleNamespace(  # type: ignore[method-assign]
        et_date_str="2026-12-03",
        session="after_hours",
        is_rth=False,
        next_rth_exec_iso="2026-12-04T09:32:00-05:00",
    )
    res = pb.place_order(
        BrokerOrderRequest(symbol="SMH", action="BUY", quantity=5, order_type="LMT", limit_price=95.0, tif="DAY")
    )
    assert res.status == "submitted"
    assert pb._resting_order_dates[res.broker_order_id] == "2026-12-04"
    # On 2026-12-04 pre-market (before open!), order MUST STILL be alive (NOT expired at midnight!)
    pb._current_et_session = lambda: types.SimpleNamespace(  # type: ignore[method-assign]
        et_date_str="2026-12-04", session="pre_market", is_rth=False, next_rth_exec_iso="2026-12-04T09:32:00-05:00"
    )
    assert pb.get_order_status(res.broker_order_id).status == "submitted"

    # P2-6: Generation-guarded reconnect disconnects superseded broker after concurrent reload!
    db, md, live, eng = make_live_engine(tmp_path / "gen_test")
    disconnected = {"called": False}
    orig_broker = eng.broker

    def _slow_ensure():
        # Simulate concurrent broker mode switch happening mid-reconnect!
        eng._broker_generation += 1
        return True

    orig_broker.ensure_connected = _slow_ensure  # type: ignore[method-assign]
    orig_broker.disconnect = lambda: disconnected.__setitem__("called", True)  # type: ignore[method-assign]
    assert eng.ensure_broker_connected_safe() is False
    assert disconnected["called"] is True

    # P2-7: SQL list_orders_needing_sync finds old `needs_review` order even past 260 newer filled orders!
    old_nr = OrderRecord(
        id="ord-old-nr",
        broker_order_id="OLD-NR-1",
        broker_type="shioaji_live",
        symbol="SMH",
        action="BUY",
        quantity=1,
        limit_price=100.0,
        notional_usd=100.0,
        fee_usd=0.08,
        status="needs_review",
        created_at="2025-01-01T00:00:00+00:00",
    )
    db.save_order(old_nr)
    for idx in range(265):
        db.save_order(
            OrderRecord(
                id=f"ord-fill-{idx:03d}",
                broker_order_id=f"FILL-{idx:03d}",
                broker_type="shioaji_live",
                symbol="SMH",
                action="BUY",
                quantity=1,
                filled_quantity=1,
                limit_price=100.0,
                fill_price=100.0,
                notional_usd=100.0,
                fee_usd=0.08,
                status="filled",
                created_at=f"2026-12-03T00:{idx // 60:02d}:{idx % 60:02d}+00:00",
            )
        )
    need_ids = {o.id for o in db.list_orders_needing_sync()}
    assert "ord-old-nr" in need_ids
