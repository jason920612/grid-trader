"""Shared spot sell plan and live split receipts."""
from datetime import date

from .calculator import allocate, cents
from .market_hours import target_trading_date_for_session
from .price_correction import next_fill_fee
from .tw_settlement import remaining_buy_reserve

INTERRUPTED = "拆單處理中斷，已保存的委託請見明細。請先核對，切勿重複送單。"
WORKING = {"submitted", "partially_filled", "cancel_pending"}
UNCERTAIN = {"unknown", "needs_review", "pending_submit"}


def uncertain_leg(leg):
    return (leg.get("unknown") or leg.get("event") in ("order_unknown", "order_needs_review")
            or leg.get("status") in UNCERTAIN or (leg.get("order") or {}).get("status") in UNCERTAIN)


def accepted_leg(leg):
    return (not uncertain_leg(leg)
            and leg.get("event") in ("order_submitted", "order_filled", "order_partial_filled"))


def dispatched_quantity(order):
    """A broker cancellation consumes the dispatch. Only a rejected remainder can be sent again."""
    data = order if isinstance(order, dict) else order.model_dump()
    status = data.get("status")
    if data.get("broker_order_id") and (status in WORKING or (
            status in ("cancelled", "expired") and not data.get("reject_category"))):
        return int(data["quantity"])
    return int(data.get("filled_quantity") or 0)


def uncertain_quantity(leg):
    if not uncertain_leg(leg):
        return 0
    order = leg.get("order") or leg
    return max(0, int(order.get("quantity") or 0) - dispatched_quantity(order))


def dispatched_total(result):
    return sum(dispatched_quantity(r["order"]) for r in (result.get("split_results") or [result])
               if r.get("order"))


class SplitSessionClosed(ValueError):
    block_code = "session_changed"


def require_split_session(session, day, kind, tif, *, orig_order_type=None):
    requested = orig_order_type or kind
    if (session.et_date_str != day or not session.can_execute_rth_now
            or ((session.is_closing_auction or session.is_preopen_auction)
                and (requested != "LMT" or kind != "LMT" or tif != "ROD"))):
        raise SplitSessionClosed("市場時段已變更，本日委託未送出。")


class BrokerUnavailable(ValueError):
    block_code = "broker_unhealthy"


class OrderConflict(ValueError):
    """A confirmed order plan no longer matches the current ledger or session."""


def tw_open_time(kind, tif, user_limit=False):
    return "08:30" if (kind == "LMT" or user_limit) and tif in ("ROD", "DAY") else "09:00"


def tw_comp_open_time(item):
    limit = item.max_buy_limit_price if item.action == "BUY" else item.min_sell_floor_price
    if item.leg_type == "manual_bot" and item.action == "SELL" and not limit:
        return "09:00"
    return tw_open_time(item.order_type, item.tif, (limit or 0) > 0)


def tw_scheduled_open(today, target, clock):
    try:
        day = date.fromisoformat(target or "")
    except ValueError:
        return clock
    distance = (day - date.fromisoformat(today)).days
    label = {0: "今日", 1: "明日"}.get(distance, day.strftime("%m/%d"))
    return f"{label} {clock}"


def schedule_tw_comp(item, session):
    item.scheduled_open_tw = tw_scheduled_open(session.et_date_str, item.target_et_date, tw_comp_open_time(item))


def check_confirmed_split(req, plan):
    expected = (req.expected_immediate_shares, req.expected_deferred_shares)
    if req.action != "SELL" or (expected == (None, None) and req.expected_deferred_trade_date is None):
        return
    deferred = plan["t1_deferred_quantity"]
    if (not plan["sufficient_shares"] or expected != (plan["immediate_quantity"], deferred)
            or (deferred and req.expected_deferred_trade_date != plan["target_et_date"])):
        raise OrderConflict("可賣股數或預約交易日已變更，尚未建立委託。請重新整理並確認最新的本日賣出與次一交易日預約股數。")


def sell_plan(engine, req, sym, tif, session, will_queue, exclude):
    pos = engine.db.get_manual_position(sym)
    held = pos.shares if pos else 0
    today, future = engine._manual_sell_reservations(sym, exclude)
    tw = engine.market == "TW"
    locked = engine._t0_locked(manual=True, symbol=sym) if tw else 0
    free = engine._t1_cap(max(held - today - max(future, locked), 0), sym)
    qty = req.quantity
    plan = dict(held_shares=free, total_held_shares=held, reserved_sell_shares=today + future,
                t0_locked_shares=locked, held_avg_cost=pos.avg_cost if pos else 0.0,
                sufficient_shares=True, sufficient_shares_now=req.action == "BUY" or free >= qty,
                t1_deferred_quantity=0)
    if tw and will_queue:
        target = target_trading_date_for_session(session, "TW")
        plan.update(target_et_date=target, scheduled_open_tw=f"{target} {tw_open_time(req.order_type, tif)}")
    if req.action == "BUY":
        return plan
    plan["immediate_quantity"] = 0
    immediate_tif = tif in ("IOC", "FOK")
    if tw and will_queue and immediate_tif:
        reason = "IOC／FOK 不可排隊，請改用 ROD。"
    elif free >= qty:
        if not will_queue:
            plan["immediate_quantity"] = qty
        return plan
    elif tw and locked and (will_queue or tif != "ROD"):
        reason = ("今日買進股數不可排入 IOC／FOK，請改用 ROD。" if immediate_tif else
                  "預約單不可再拆排今日買進股數，請於可交易時段使用 ROD。")
    else:
        capacity = max(min(locked - future, held - today - future - free), 0)
        if tw and not will_queue and tif == "ROD" and qty - free <= capacity:
            target = engine._next_real_trading_date(date.fromisoformat(session.et_date_str))
            plan.update(immediate_quantity=free, t1_deferred_quantity=qty - free,
                        target_et_date=target.isoformat(),
                        scheduled_open_tw=f"{target.isoformat()} {tw_open_time(req.order_type, tif)}")
            return plan
        reason = f"手動可賣股數不足（欲賣 {qty:,} 股，扣除在途委託後僅可賣 {free:,} 股）"
    plan.pop("scheduled_open_tw", None)
    plan.pop("target_et_date", None)
    plan.update(sufficient_shares=False, insufficient_shares_reason=reason)
    return plan


def split_fees(engine, fees, plan, req, sym, price, tif):
    now, later = plan.get("immediate_quantity", 0), plan["t1_deferred_quantity"]
    if not now or not later:
        return fees
    a, b = (engine._calc_fees(req.action, qty, price, symbol=sym, order_type=req.order_type, tif=tif)
            for qty in (now, later))
    for field in ("gross_order_value_usd", "commission_usd", "tax_usd", "total_fees_usd",
                  "net_settlement_usd", "cash_delta_usd"):
        setattr(fees, field, cents(getattr(a, field), getattr(b, field)))
    fees.tw_legs = a.tw_legs + b.tw_legs
    fees.tw_lot_strategy = None
    fees.tw_lot_summary_zh = f"本日 {now:,} 股，次一交易日 {later:,} 股"
    return fees


def estimated_remaining(engine, o):
    price = o.limit_price or o.fill_price or 0
    if engine.market == "TW" and o.action == "BUY":
        return remaining_buy_reserve(engine, o, price)
    left = o.quantity - o.filled_quantity
    pending = cents(allocate(price, left))
    fee = next_fill_fee(engine, o, left, price, pending)
    return cents(pending, fee if o.action == "BUY" else -fee)


def unpriced_market_sell(order):
    return (order.action == "SELL" and order.order_type == "MKT"
            and order.status in WORKING | UNCERTAIN and order.quantity > order.filled_quantity
            and (order.limit_price or 0) <= 0 and (order.fill_price or 0) <= 0)


def single_leg_pricing(engine, order, fees):
    """Never present a reference quote as a committed market-sale estimate."""
    if unpriced_market_sell(order):
        return {"execution_summary": summarize(engine, [order], order.quantity)["execution_summary"]}
    return {"fees": fees.model_dump()}


def summarize(engine, legs, requested, blocked=(), *, replay=False, force_summary=False):
    orders = [o.model_dump() for o in legs]
    sent = filled = attempted = canceled = rejected = remaining = 0
    gross = fee = estimated = uncertain = 0
    estimate_unavailable = False
    for o in legs:
        attempted += o.quantity
        filled += o.filled_quantity
        left = max(o.quantity - o.filled_quantity, 0)
        if unpriced_market_sell(o):
            estimate_unavailable = True
        sent += o.quantity if o.status in WORKING or o.status == "filled" else min(o.quantity, o.filled_quantity)
        if o.filled_quantity:
            gross = cents(gross, o.notional_usd)
            fee = cents(fee, o.booked_fee_usd)
        if o.status == "rejected" or (o.status == "cancelled" and o.reject_category):
            rejected += left
        elif o.status in ("cancelled", "expired"):
            canceled += left
        elif o.status in WORKING and left:
            remaining += left
            try:
                if engine is None or estimate_unavailable:
                    estimate_unavailable = True
                else:
                    estimated = cents(estimated, estimated_remaining(engine, o))
            except Exception:
                estimate_unavailable = True
        elif o.status in UNCERTAIN:
            uncertain += left
    unknown = any(o.status in UNCERTAIN for o in legs)
    all_filled = bool(legs) and all(o.status == "filled" for o in legs)
    failed = max(requested - sent - uncertain, 0)
    partial = failed > 0 and (sent > 0 or unknown)
    blocked_qty = sum(b["quantity"] for b in blocked)
    unsent = max(requested - attempted - blocked_qty, 0)
    result = dict(queued=False, order=orders[0] if orders else None, split_orders=orders,
                  split_legs_count=len(legs), requested_quantity=requested, sent_quantity=sent,
                  filled_quantity=filled, failed_quantity=failed, partial_failure=partial,
                  partially_sent=partial, filled=all_filled and not failed and not unknown,
                  submitted=any(o.status in WORKING for o in legs) and not unknown, unknown=unknown)
    if (force_summary or estimate_unavailable or len(legs) > 1 or blocked_qty or unsent
            or (not all_filled and filled) or (partial and sent)):
        result["execution_summary"] = dict(
            executed_quantity=filled, booked_notional_usd=gross, booked_fee_usd=fee,
            remaining_quantity=remaining, estimated_remaining_settlement_usd=0 if estimate_unavailable else estimated,
            canceled_shares=canceled, rejected_shares=rejected, blocked_shares=blocked_qty, unsent_shares=unsent,
        )
        if estimate_unavailable:
            result["execution_summary"]["estimate_unavailable"] = True
        if uncertain:
            result["execution_summary"]["unknown_shares"] = uncertain
    if blocked:
        result.update(blocked=list(blocked), message=blocked[0]["reason"])
    if replay:
        result["idempotent_replay"] = True
    else:
        result.setdefault("blocked", [])
        result["events"] = [{"event": "order_" + o.status, "order": row} for o, row in zip(legs, orders)]
        result["rejected_categories"] = [o.reject_category for o in legs if o.reject_category]
    return result


def include_deferred(result, scheduled):
    for field in ("immediate_quantity", "requested_quantity", "t1_deferred_quantity", "compensation"):
        result[field] = scheduled[field]
    result.update(wait_code="t1_locked", queued=not result.get("order"), filled=False)
    return result


def replay_order(engine, key, quantity):
    return saved_receipt(engine.db, key, quantity, engine)


def saved_receipt(db, key, quantity, engine=None):
    """Without the engine, take a durable snapshot while the submitting worker may still be running."""
    cached = db.get_idempotency_result(key)
    if cached and cached.get("kind") != "spot":
        raise ValueError("此下單請求識別碼已被其他操作或自組 ETF 使用，請重新發起下單")
    previous = (cached or {}).get("result") or {}
    deferred = "t1_deferred_quantity" in previous
    one = db.find_order_by_idempotency_key(key)
    legs = [one] if one else db.find_orders_by_idempotency_prefix(key + "|twleg|")
    if legs and not one:
        legs.sort(key=lambda o: int(o.idempotency_key.rsplit("|", 1)[1]))
    immediate = previous.get("immediate_quantity", quantity)
    blocked = previous.get("blocked", [])
    if legs:
        live = summarize(engine, legs, immediate, blocked, replay=True,
                         force_summary=deferred or engine is None or "execution_summary" in previous)
        if deferred:
            include_deferred(live, previous)
        if engine is not None:
            if "execution_summary" not in live:
                return engine._build_spot_idempotent_replay(legs[0])
            if not live["sent_quantity"] and all(o.status == "rejected" for o in legs):
                live["detail"] = "先前同識別碼委託已遭券商拒單：" + (legs[0].note or "請調整條件後重新下單")
            elif not deferred and len(legs) == 1:
                try:
                    live["broker_cash_usd"] = db.get_pools().broker_cash_usd
                except Exception:
                    pass  # Cash is supplementary. The committed receipt takes priority.
        if previous.get("message") and (blocked or live["unknown"]):
            live["message"] = previous["message"]
    elif previous:
        live = {**previous, "idempotent_replay": True}
        if deferred and "execution_summary" not in live:
            live["execution_summary"] = summarize(engine, [], immediate, blocked, force_summary=True)["execution_summary"]
    else:
        if engine is not None and db.find_orders_by_idempotency_prefix(key + "|etf|"):
            raise ValueError("此 X-Idempotency-Key 已被自組 ETF 籃子委託使用，請重新產生識別碼")
        return None
    if deferred:
        comp = db.get_compensation_order(previous["compensation"]["id"])
        if comp:
            live["compensation"] = comp.model_dump()
            confirmed = previous["compensation"]
            if confirmed.get("target_et_date") == comp.target_et_date and confirmed.get("scheduled_open_tw"):
                live["compensation"]["scheduled_open_tw"] = confirmed["scheduled_open_tw"]
    if engine is None and "execution_summary" in live:
        summary = live["execution_summary"]
        if summary["unsent_shares"]:
            summary["unknown_shares"] = summary.get("unknown_shares", 0) + summary["unsent_shares"]
            summary["unsent_shares"] = 0
            sent = int(live.get("sent_quantity", 0) or 0)
            live["sent_quantity"] = sent
            live["failed_quantity"] = max(immediate - sent - summary["unknown_shares"], 0)
            live["partial_failure"] = live["failed_quantity"] > 0
            live["partially_sent"] = live["partial_failure"] and sent > 0
        live.pop("idempotent_replay", None)
    return live
