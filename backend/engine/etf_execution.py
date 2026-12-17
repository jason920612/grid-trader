"""Budget, rejection and receipt rules shared by ETF submissions and recovery."""
from __future__ import annotations

from datetime import datetime, timezone, timedelta
import hashlib
import json

from .calculator import allocate, cents, decimal_amount
from .reject_classifier import non_counting_retry_delay_sec
from . import order_evidence, tw_settlement


def needs_quote(row, action=None):
    action = action or row["action"]
    if row["planned_shares"] > 0:
        return True
    if action == "REBALANCE":
        return row["held_shares"] > 0 or row["current_price"] <= 0
    return action == "BUY" and row["current_price"] <= 0


def missing_quotes(rows, *, paper, action=None):
    return [r["symbol"] for r in rows if needs_quote(r, action)
            and (r["current_price"] <= 0 or (not paper and not r.get("tradable")))]


def quantities(legs):
    working = filled = count = partial = 0
    for leg in legs:
        order = leg.get("order") or {}
        qty = order.get("filled_quantity", 0)
        status = order.get("status")
        active = status in ("submitted", "partially_filled", "cancel_pending")
        left = max(0, order.get("quantity", 0) - qty) if active else 0
        leg.update(filled_shares=qty, working_shares=left)
        count += left > 0
        working += left
        filled += qty
        partial += status == "partially_filled"
    result = dict(working_count=count, working_shares=working, filled_shares=filled)
    if partial:
        result["partially_filled_count"] = partial
    return result


def replay_legs(db, etf_id, basket, original):
    """Follow durable retry and remainder links once, including links created after a restart."""
    legs = list(original)
    seen = {leg.get("compensation_id") for leg in legs}
    for child in db.list_compensation_orders_by_basket(basket):
        if (child.source == "custom_etf" and child.bot_id == etf_id and child.id not in seen
                and child.id.endswith(("-rem", "-retry"))):
            seen.add(child.id)
            legs.append(dict(symbol=child.symbol, action=child.action, compensation_id=child.id))
    return legs


def retry_delay(item, category):
    if item.retry_count >= 3 or (item.intent_max_days and item.intent_days_used >= item.intent_max_days):
        return None
    if category not in ("system_maintenance", "rate_limited", "market_closed", "out_of_price_band"):
        return None
    return min(max(non_counting_retry_delay_sec(category, item.action), 60), 300)


def retry_code(category):
    return "band_wait" if category == "out_of_price_band" else "reject_wait"


def retry_at(now, seconds):
    return (now + timedelta(seconds=seconds)).astimezone(timezone.utc).isoformat()


def cooling_down(item, now):
    if item.wait_code not in ("reject_wait", "band_wait") or not item.next_retry_at:
        return False
    try:
        due = datetime.fromisoformat(item.next_retry_at)
        return (due if due.tzinfo else due.replace(tzinfo=timezone.utc)) > now
    except ValueError:
        return False


def rejected(o):
    return o.status == "rejected" or (o.status == "cancelled" and bool(o.reject_category))


def failed_sell(o):
    return o.action == "SELL" and not o.filled_quantity and o.status in ("rejected", "cancelled", "expired")


def initial_sell_failure(engine, order, result):
    """A submitted acknowledgment can already contain a terminal exchange report."""
    if order.action != "SELL":
        return None
    update = getattr(result, "initial_update", None)
    if update is None:
        return result.status if result.status in ("cancelled", "rejected") else None
    if (update.status not in ("cancelled", "rejected") or update.filled_qty or update.exact_filled_qty
            or update.unverified_cancel or update.has_fractional_fill or update.unproven_working):
        return None
    order.broker_order_id = result.broker_order_id
    _, problem = order_evidence.check_update(
        engine.db, order, update, paper=engine._is_paper_broker(), fallback_day=engine._order_et_date(order))
    return None if problem else update.status


def working_proof(broker_order_id, filled_quantity):
    return json.dumps([broker_order_id, filled_quantity], ensure_ascii=False, separators=(",", ":"))


def record_placement(engine, order, result):
    """Return whether the acknowledgment still needs a poll before the next basket leg."""
    db = engine.db
    order_evidence.record_placement(db, order, result)
    if result.status != "submitted" or not result.broker_order_id:
        return False
    u = getattr(result, "initial_update", None)
    paper = engine._is_paper_broker()
    if u is not None:
        order.broker_order_id = result.broker_order_id
        if (not order_evidence.working(u) or u.filled_qty or u.price_is_tentative
                or not order_evidence.owns(order, u, require_day=not paper)):
            return True
    elif not paper:
        # Legacy adapters report an acknowledgment only. Require a poll for any later resume.
        return False
    db.set_kv("etf_working:" + order.id, working_proof(result.broker_order_id, 0))
    return False


def confirmed(db, item, o):
    if o.bot_id != item.bot_id or o.symbol != item.symbol or o.action != item.action:
        return False
    return confirmed_leg(db, o)


def cancel_receipt(unknown, queued):
    return dict(cancelled=not (unknown or queued), resumable=False, queued=bool(queued), queued_count=queued,
                event="custom_etf_traded" if unknown else "custom_etf_queued" if queued else "custom_etf_cancelled")


def confirmed_comp(db, item):
    orders = db.find_orders_by_comp_id(item.id)
    return bool(orders) and all(confirmed(db, item, o) for o in orders)


def verified_zero(db, o):
    return bool(o.status == "cancelled" and not o.filled_quantity and o.broker_order_id
                and db.get_kv("broker_verified_unfilled_cancel:" + o.id) == o.broker_order_id)


def confirmed_leg(db, o, *, for_exit=False):
    # An already booked, fully filled order can await an average-price correction
    # without reserving any more shares. Resuming a basket still needs final prices.
    price_only = for_exit and o.status == "filled" and o.tentative_fill_price
    if (not price_only and (o.tentative_fill_price or db.get_kv("deals_gross_pending:" + o.id))):
        return False
    if (o.pricing_requires_deals or o.manually_filled or o.manual_fill_reversed
            or ((o.user_cancel_requested or o.cancel_attempts or db.get_kv("review_closed:" + o.id))
                and not verified_zero(db, o))
            or not o.broker_order_id or o.broker_order_id.startswith("MANUAL-") or o.last_fractional_qty
            or order_evidence.quantity_floor(db, o) > o.filled_quantity or not db.booked_fills_match(o)
            or any(db.get_kv(k + o.id) for k in (
                "identity_conflict:", "price_conflict:", "unverified_cancel:", "evidence_pending:"
            ))):
        return False
    if o.status in ("submitted", "partially_filled"):
        return db.get_kv("etf_working:" + o.id) == working_proof(o.broker_order_id, o.filled_quantity)
    return o.status in ("rejected", "cancelled") or (o.status == "filled" and o.quantity == o.filled_quantity)


def part_cost(engine, item, qty, limit, other):
    lot = ("IntradayOdd" if qty < 1000 else "Common") if engine.market == "TW" else None
    return engine._calc_fees("BUY", qty, limit, symbol=item.symbol, actual_order_lot=lot,
                             tif=item.tif, extra_monthly_vol_usd=other).buy_cash_reserve_net


def available_budget(engine, item, other, reported_sent=0):
    """Subtract committed orders from the leg, original allocation and whole basket."""
    linked = False
    leg_used = root_used = basket_used = legacy_cap = root_cap = 0
    basket_id = item.etf_basket_id
    siblings = engine.db.list_compensation_orders_by_basket(basket_id) if basket_id else [item]
    for c in siblings:
        if c.source != item.source or c.action != "BUY" or c.bot_id != item.bot_id:
            continue
        if (c.etf_basket_id != item.etf_basket_id if item.etf_basket_id else c.id != item.id):
            continue
        if not c.id.endswith(("-rem", "-retry")):
            legacy_cap = cents(legacy_cap, c.budget_cap_usd)
            if c.symbol == item.symbol:
                root_cap = cents(root_cap, c.budget_cap_usd)
        for o in engine.db.find_orders_by_comp_id(c.id):
            active = o.status not in ("filled", "cancelled", "rejected", "expired")
            spent = cents(o.notional_usd, o.booked_fee_usd) if o.filled_quantity else 0
            used = spent
            if engine.market == "TW":
                used = tw_settlement.committed_buy(engine, o)
            elif active:
                used = max(part_cost(engine, c, o.quantity, o.limit_price, other),
                           cents(spent, allocate(o.limit_price, o.quantity - o.filled_quantity)))
            basket_used = cents(basket_used, used)
            if c.symbol == item.symbol:
                root_used = cents(root_used, used)
            if c.id == item.id:
                linked = True
                leg_used = cents(leg_used, used)
    if not linked and reported_sent:
        price = item.max_buy_limit_price or item.original_trigger_price
        if not price or price <= 0:
            return 0
        used = engine._calc_fees("BUY", reported_sent, price, symbol=item.symbol, tif=item.tif).buy_cash_reserve_net
        basket_used = cents(basket_used, used)
        root_used = cents(root_used, used)
        leg_used = cents(leg_used, used)
    left = cents(item.budget_cap_usd, -leg_used)
    basket = item.basket_budget_usd if item.basket_budget_usd is not None else legacy_cap
    if item.basket_budget_usd is not None or (basket_id and legacy_cap):
        left = min(left, cents(basket, -basket_used))
    return max(min(left, cents(root_cap, -root_used)) if root_cap else left, 0)


def quantity_step(market, tif):
    return 1000 if market == "TW" and tif in ("IOC", "FOK") else 1


def affordable(engine, item, limit, other):
    if limit <= 0:
        return 0
    cap = available_budget(engine, item, other)
    step = quantity_step(engine.market, item.tif)
    max_qty = min(item.quantity, int(decimal_amount(cap) // decimal_amount(limit)))
    low, high = 0, max_qty // step
    while low < high:
        mid = (low + high + 1) // 2
        plan = engine._optimize_tw_legs("BUY", mid * step, limit, item.symbol, tif=item.tif)
        cost = cents(*(part_cost(engine, item, leg["quantity"], limit, other) for leg in plan["legs"]))
        if cost <= cap:
            low = mid
        else:
            high = mid - 1
    return low * step

# Only immutable request/plan inputs belong in these signatures. Share changes are checked against fills.
_BASKET_SETTINGS = (
    "open_buffer_minutes", "buy_cash_buffer_pct", "protect_active_bot_reserve", "strict_live_balance_check",
    "cash_reconcile_tolerance_usd", "block_buy_on_cash_mismatch", "protect_sell_avg_cost", "max_buy_gap_chase_pct",
    "max_sell_gap_drop_pct", "fee_rate_pct", "monthly_fee_cap_usd", "overflow_fee_rate_pct", "overflow_min_fee_usd",
    "taf_fee_per_share_usd", "taf_max_fee_usd", "sec_fee_rate_per_million", "tw_fee_discount",
    "tw_odd_lot_min_fee_twd", "tw_common_lot_min_fee_twd", "tw_stock_tax_rate_pct", "tw_etf_tax_rate_pct",
)


def _digest(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(",", ":")).encode()).hexdigest()


def request_digest(req):
    return _digest(req.model_dump(exclude={"idempotency_key"}))


def fingerprint(engine, etf, legs, session, tif):
    settings = engine.db.get_settings()
    members = [(c.symbol, c.target_weight_pct) for c in etf.constituents]
    phase = "rth" if engine.market == "TW" and session.is_preopen_auction else session.session
    return _digest([etf.id, etf.ticker, etf.created_at, etf.slippage_limit_pct, members, legs,
                    session.et_date_str, phase, max(engine._kill_epoch, engine.db.kill_switch_generation()), tif,
                    [getattr(settings, k) for k in _BASKET_SETTINGS]])


def leg_key(key, leg):
    suffix = f'|{leg["sub_leg_idx"]}' if leg["split"] else ""
    return f'{key}|etf|{leg["symbol"]}|{leg["action"]}{suffix}'


def resume_index(engine, etf, key, plan, session):
    """Return the first missing leg of a contiguous, verified prefix. Never infer absence from a stale cursor."""
    db = engine.db
    marker = "etf_resume:" + etf.id

    def stop(reason="cancelled"):
        engine._retire_pending_resume(etf.id, reason)
        return None

    legs = plan["planned_legs"]
    tif = plan["tif"]
    first = plan["resume_from"]
    if (engine.is_kill_switch_active() or not session.can_execute_rth_now
            or session.et_date_str != plan["session_date"] or not 0 < first < len(legs)
            or engine._normalize_tif_for_market(tif) != tif
            or fingerprint(engine, etf, legs, session, tif) != plan["fingerprint"]):
        return stop()
    if (engine._must_queue_for_rth(session) or not engine.broker.is_healthy()
            or engine._get_etf_active_compensations(etf.id)
            or any(not (o.idempotency_key or "").startswith(key + "|etf|")
                   for o in engine._get_etf_reserved_orders(etf.id))):
        return None
    existing = db.find_orders_by_idempotency_prefix(key + "|etf|")
    by_key = {o.idempotency_key: o for o in existing}
    if len(by_key) != len(existing) or set(by_key) - {leg_key(key, leg) for leg in legs}:
        return stop()
    expected = {}
    next_leg = len(legs)
    waiting = plan.get("waiting")
    for i, leg in enumerate(legs):
        sym = leg["symbol"]
        expected.setdefault(sym, leg["held_before"])
        o = by_key.get(leg_key(key, leg))
        if o is None:
            if i < first:
                return stop()
            next_leg = min(i, next_leg)
            continue
        if (next_leg < len(legs) or o.bot_id != etf.id or o.leg_type != "custom_etf" or o.symbol != sym
                or o.action != leg["action"] or o.quantity != leg["quantity"] or o.limit_price != leg["limit_price"]
                or o.order_type != "LMT" or o.tif != tif or o.manually_filled or o.manual_fill_reversed
                or ((o.user_cancel_requested or o.cancel_attempts) and not verified_zero(db, o)) or o.status == "expired"
                or engine._order_et_date(o) != plan["session_date"]):
            return stop()
        if plan["action"] == "REBALANCE" and failed_sell(o):
            return stop("rebalance_sell_failed")
        if not confirmed_leg(db, o):
            return None
        if waiting == o.id:
            waiting = None
        expected[sym] += o.filled_quantity if o.action == "BUY" else -o.filled_quantity
    holdings = {c.symbol: c.shares for c in etf.constituents}
    if next_leg == len(legs):
        db.delete_kv(marker)
        return None
    if waiting or any(holdings.get(sym) != qty for sym, qty in expected.items()):
        return stop()
    return next_leg
